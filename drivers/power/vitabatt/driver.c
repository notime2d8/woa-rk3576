// SPDX-License-Identifier: BSD-2-Clause-Patent

#include <ntddk.h>
#include <wdf.h>
#include <batclass.h>
#include <wmistr.h>
#include <wmilib.h>

#include "../../include/VitaBatteryTelemetry.h"
#include "../../include/VitaDisplayGate.h"

#define POLL_INTERVAL_MS  2000
// DisplayGate (VitaDisplayGate.h): with the display off nothing shows the
// percentage, and a firmware-variable read every 2 s keeps a core awake.
// Battery class and the LEDs still follow, up to this much later.
#define POLL_INTERVAL_DISPLAY_OFF_MS  30000
#define MAX_FAILED_POLLS  3U
#define FULL_CHARGE       10000U  // telemetry Charge at 100%, in 0.01%
// Capacities go to Windows in mWh and rates in mW, as the battery WMI
// classes and the battery report expect. The telemetry has no energy
// figure, so the design capacity is the cell's 5000 mAh at the nominal
// voltage usual for a 4.35 V lithium cell. The nominal voltage is an
// assumption: the cell's label was not read.
#define NOMINAL_MILLIVOLTS  3850U
#define DESIGN_CAPACITY     (VITA_BATTERY_DESIGN_MAH * NOMINAL_MILLIVOLTS / 1000U)

//
// Status LEDs (Vita DTS gpio-leds): amber = charging (GPIO3_A4), green =
// power or charged (GPIO3_A5), red = battery low (GPIO3_A6). The firmware
// makes them outputs and lights green once it reaches DXE; nothing in Windows
// drove them before. Rockchip GPIO data registers take a write-enable mask
// in their upper half, so setting these three pins can't disturb any other
// pin rk3xgpio owns. With the firmware's "Board LEDs" option on, rkled owns
// these pins instead: set the StatusLeds parameter to 0 then.
//
#define LED_GPIO3_BASE       0x2AE30000ULL
#define LED_GPIO_DR_L        0x00
#define LED_GPIO_DDR_L       0x08
#define LED_AMBER            (1UL << 4)
#define LED_GREEN            (1UL << 5)
#define LED_RED              (1UL << 6)
#define LED_ALL              (LED_AMBER | LED_GREEN | LED_RED)
#define LED_LOW_PERCENT      15U

typedef enum {
    LedNone = 0,
    LedCharging,        // amber
    LedOn,              // green: on battery, or charged on the charger
    LedLow,             // red: on battery at or below the low threshold
    LedFirmware         // not driven: no battery reading
} LED_STATE;


typedef struct {
    WDFWAITLOCK ClassLock;
    WDFWAITLOCK StateLock;
    WDFTIMER PollTimer;
    PVOID ClassHandle;
    BATTERY_STATUS Status;
    ULONG Charge;           // 0.01%, as the firmware gave it
    // From version 2 telemetry. Unknown with the first firmware.
    ULONG Temperature;      // 0.1 K, or 0 when unknown
    ULONG CycleCount;
    ULONG HealthPercent;    // 1..100, or 0 when unknown
    BATTERY_NOTIFY Notify;
    ULONG Tag;
    ULONG FailedPolls;
    BOOLEAN Running;
    BOOLEAN Present;
    BOOLEAN NotifyArmed;
    BOOLEAN WmiRegistered;
    WMILIB_CONTEXT Wmi;
    volatile ULONG *LedGpio;    // GPIO3 DR_L/DDR_L, NULL if LEDs are off
    ULONG LedLowCharge;         // 0.01%, as Charge
    LED_STATE LedState;
    VITA_DISPLAY_GATE Display;
} BATTERY_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BATTERY_CONTEXT, BatteryContext)

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD AddBattery;
static EVT_WDF_DEVICE_PREPARE_HARDWARE RegisterBattery;
static EVT_WDF_DEVICE_RELEASE_HARDWARE UnregisterBattery;
static EVT_WDF_DEVICE_D0_ENTRY StartPolling;
static EVT_WDF_DEVICE_D0_EXIT StopPolling;
static EVT_WDF_TIMER PollBattery;
static VITA_DISPLAY_CHANGED BatteryDisplayChanged;

static ULONG BatteryPollInterval(BATTERY_CONTEXT *battery)
{
    return VitaDisplayIsOn(&battery->Display) ? POLL_INTERVAL_MS : POLL_INTERVAL_DISPLAY_OFF_MS;
}
static EVT_WDFDEVICE_WDM_IRP_PREPROCESS BatteryIoctl;
static EVT_WDFDEVICE_WDM_IRP_PREPROCESS BatterySystemControl;
static WMI_QUERY_REGINFO_CALLBACK QueryWmiRegInfo;
static WMI_QUERY_DATABLOCK_CALLBACK QueryWmiDataBlock;

// The driver's service key, which WMI asks for at registration.
static UNICODE_STRING ServiceKey;

static BCLASS_QUERY_TAG_CALLBACK QueryTag;
static BCLASS_QUERY_INFORMATION_CALLBACK QueryInformation;
static BCLASS_QUERY_STATUS_CALLBACK QueryStatus;
static BCLASS_SET_INFORMATION_CALLBACK SetInformation;
static BCLASS_SET_STATUS_NOTIFY_CALLBACK SetStatusNotify;
static BCLASS_DISABLE_STATUS_NOTIFY_CALLBACK DisableStatusNotify;

C_ASSERT(sizeof(VITA_BATTERY_TELEMETRY) == 16);
C_ASSERT(sizeof(VITA_BATTERY_TELEMETRY_V2) == 32);

typedef struct {
    BATTERY_STATUS Status;
    ULONG Charge;
    ULONG Temperature;
    ULONG CycleCount;
    ULONG HealthPercent;
} BATTERY_SAMPLE;

// mWh at 100% for a cell at this health.
static ULONG FullCapacity(ULONG healthPercent)
{
    return healthPercent != 0 ? DESIGN_CAPACITY * healthPercent / 100 : DESIGN_CAPACITY;
}

static NTSTATUS
ReadBatteryStatus(BATTERY_SAMPLE *sample)
{
    GUID guid = VITA_BATTERY_VARIABLE_GUID;
    UNICODE_STRING name;
    VITA_BATTERY_TELEMETRY_V2 data = {0};
    ULONG length = sizeof(data);
    BATTERY_STATUS *status = &sample->Status;
    BOOLEAN extended;
    NTSTATUS result;

    RtlInitUnicodeString(&name, VITA_BATTERY_VARIABLE_NAME);
    result = ExGetFirmwareEnvironmentVariable(&name, &guid, &data, &length, NULL);

    if (!NT_SUCCESS(result)) {
        return result;
    }

    // The first firmware returns the 16-byte version 1 layout, whose fields
    // version 2 starts with.
    extended = length == sizeof(data) && data.Version == VITA_BATTERY_ABI_VERSION_2;
    if ((!extended && (length != sizeof(VITA_BATTERY_TELEMETRY) || data.Version != VITA_BATTERY_ABI_VERSION)) ||
        data.Charge > FULL_CHARGE || data.Millivolts < 2000 || data.Millivolts > 4600) {
        return STATUS_DEVICE_DATA_ERROR;
    }

    sample->Charge = data.Charge;
    status->Voltage = data.Millivolts;
    status->Rate = (LONG)BATTERY_UNKNOWN_RATE;
    sample->Temperature = 0;
    sample->CycleCount = 0;
    sample->HealthPercent = 0;
    if (extended) {
        // Power at the cell in mW, negative while discharging. Within the
        // limits here the product stays below 92,000,000.
        if (data.Milliamps > -20000 && data.Milliamps < 20000) {
            status->Rate = data.Milliamps * (LONG)data.Millivolts / 1000;
        }
        // An unconnected sense pin reads as one end of the range.
        if (data.DeciCelsius > -200 && data.DeciCelsius < 800) {
            sample->Temperature = (ULONG)(2731 + data.DeciCelsius);
        }
        sample->CycleCount = data.CycleCount;
        if (data.HealthPercent >= 1 && data.HealthPercent <= 100) {
            sample->HealthPercent = data.HealthPercent;
        }
    }
    // The gauge's charge is a share of what the cell holds now.
    status->Capacity = (ULONG)((ULONGLONG)FullCapacity(sample->HealthPercent) * data.Charge / FULL_CHARGE);
    if ((data.Flags & VITA_BATTERY_ONLINE) != 0) {
        status->PowerState = BATTERY_POWER_ON_LINE;
        if ((data.Flags & VITA_BATTERY_CHARGING) != 0) {
            status->PowerState |= BATTERY_CHARGING;
        }
    } else {
        status->PowerState = BATTERY_DISCHARGING;
    }
    // Keep the sign of the rate in step with the state Windows is told.
    if (status->Rate != (LONG)BATTERY_UNKNOWN_RATE) {
        if ((status->PowerState & BATTERY_DISCHARGING) != 0 && status->Rate > 0) {
            status->Rate = 0;
        } else if ((status->PowerState & BATTERY_CHARGING) != 0 && status->Rate < 0) {
            status->Rate = 0;
        }
    }

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS QueryTag(PVOID context, PULONG tag)
{
    BATTERY_CONTEXT *battery = context;
    WdfWaitLockAcquire(battery->StateLock, NULL);
    *tag = battery->Present ? battery->Tag : 0;
    WdfWaitLockRelease(battery->StateLock);
    return *tag != 0 ? STATUS_SUCCESS : STATUS_NO_SUCH_DEVICE;
}

_Use_decl_annotations_
static NTSTATUS QueryStatus(PVOID context, ULONG tag, PBATTERY_STATUS status)
{
    BATTERY_CONTEXT *battery = context;
    NTSTATUS result = STATUS_NO_SUCH_DEVICE;
    WdfWaitLockAcquire(battery->StateLock, NULL);
    if (battery->Present && tag == battery->Tag) {
        *status = battery->Status;
        result = STATUS_SUCCESS;
    }
    WdfWaitLockRelease(battery->StateLock);
    return result;
}

_Use_decl_annotations_
static NTSTATUS QueryInformation(PVOID context, ULONG tag, BATTERY_QUERY_INFORMATION_LEVEL level,
                                 LONG atRate, PVOID buffer, ULONG length, PULONG returned)
{
    BATTERY_CONTEXT *battery = context;
    // Capacities are in mWh: without BATTERY_CAPACITY_RELATIVE Windows
    // takes Capacity as mWh and Rate as mW.
    BATTERY_INFORMATION info = {
        BATTERY_SYSTEM_BATTERY, 1, {0}, {'L', 'I', 'O', 'N'},
        DESIGN_CAPACITY, DESIGN_CAPACITY, 0, 0, 0, 0
    };
    ULONG estimatedTime = BATTERY_UNKNOWN_TIME;
    ULONG temperature;
    LONG rate;
    ULONG capacity;
    static const BATTERY_REPORTING_SCALE scale = {1, DESIGN_CAPACITY};
    static const WCHAR name[] = L"RG Vita Pro battery";
    static const WCHAR maker[] = L"Anbernic";
    static const WCHAR id[] = L"Anbernic RG Vita Pro internal battery";
    const void *value;
    ULONG size;
    ULONG currentTag;

    *returned = 0;
    if (!NT_SUCCESS(QueryTag(context, &currentTag)) || currentTag != tag) {
        return STATUS_NO_SUCH_DEVICE;
    }

    WdfWaitLockAcquire(battery->StateLock, NULL);
    rate = battery->Status.Rate;
    capacity = battery->Status.Capacity;
    temperature = battery->Temperature;
    info.CycleCount = battery->CycleCount;
    // A worn cell shows as a full charge below the design capacity, which
    // is how the battery report works out health.
    info.FullChargedCapacity = FullCapacity(battery->HealthPercent);
    WdfWaitLockRelease(battery->StateLock);

    switch (level) {
    case BatteryInformation:
        value = &info;
        size = sizeof(info);
        break;
    case BatteryTemperature:
        if (temperature == 0) {
            return STATUS_INVALID_DEVICE_REQUEST;
        }
        value = &temperature;
        size = sizeof(temperature);
        break;
    case BatteryGranularityInformation:
        value = &scale;
        size = sizeof(scale);
        break;
    case BatteryDeviceName:
        value = name;
        size = sizeof(name);
        break;
    case BatteryManufactureName:
        value = maker;
        size = sizeof(maker);
        break;
    case BatteryUniqueID:
        value = id;
        size = sizeof(id);
        break;
    case BatteryEstimatedTime:
        // Seconds left at the present discharge rate, or at the rate asked
        // (mWh over mW).
        if (atRate < 0) {
            rate = atRate;
        }
        if (rate != (LONG)BATTERY_UNKNOWN_RATE && rate < 0) {
            ULONGLONG seconds = (ULONGLONG)capacity * 3600 / (ULONG)(-rate);
            estimatedTime = seconds > 0x7FFFFFFF ? BATTERY_UNKNOWN_TIME : (ULONG)seconds;
        }
        value = &estimatedTime;
        size = sizeof(estimatedTime);
        break;
    default:
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    *returned = size;
    if (length < size) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    RtlCopyMemory(buffer, value, size);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS SetInformation(PVOID context, ULONG tag, BATTERY_SET_INFORMATION_LEVEL level,
                               PVOID buffer)
{
    UNREFERENCED_PARAMETER(context);
    UNREFERENCED_PARAMETER(tag);
    UNREFERENCED_PARAMETER(level);
    UNREFERENCED_PARAMETER(buffer);
    return STATUS_NOT_SUPPORTED;
}

_Use_decl_annotations_
static NTSTATUS SetStatusNotify(PVOID context, ULONG tag, PBATTERY_NOTIFY notify)
{
    BATTERY_CONTEXT *battery = context;
    NTSTATUS result = STATUS_NO_SUCH_DEVICE;
    WdfWaitLockAcquire(battery->StateLock, NULL);
    if (battery->Present && tag == battery->Tag) {
        battery->Notify = *notify;
        battery->NotifyArmed = TRUE;
        result = STATUS_SUCCESS;
    }
    WdfWaitLockRelease(battery->StateLock);
    return result;
}

_Use_decl_annotations_
static NTSTATUS DisableStatusNotify(PVOID context)
{
    BATTERY_CONTEXT *battery = context;
    WdfWaitLockAcquire(battery->StateLock, NULL);
    battery->NotifyArmed = FALSE;
    WdfWaitLockRelease(battery->StateLock);
    return STATUS_SUCCESS;
}

static ULONG ReadParameter(WDFDEVICE device, PCWSTR name, ULONG fallback)
{
    WDFKEY key;
    UNICODE_STRING value;
    ULONG data = fallback;

    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(WdfDeviceGetDriver(device), KEY_READ,
                                                       WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        RtlInitUnicodeString(&value, name);
        if (!NT_SUCCESS(WdfRegistryQueryULong(key, &value, &data))) {
            data = fallback;
        }
        WdfRegistryClose(key);
    }
    return data;
}

static void ReportLed(WDFDEVICE device, ULONG stage, LED_STATE state)
{
    WDFKEY key;
    UNICODE_STRING name;

    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(device, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE,
                                            WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        RtlInitUnicodeString(&name, L"StatusLedStage");
        (VOID)WdfRegistryAssignULong(key, &name, stage);
        RtlInitUnicodeString(&name, L"StatusLedState");
        (VOID)WdfRegistryAssignULong(key, &name, (ULONG)state);
        WdfRegistryClose(key);
    }
}

//
// StatusLedStage: 0 = off by parameter, 1 = driving, 2 = mapping failed,
// 3 = the firmware left a pin as an input, so they are left alone.
//
static void SetupLeds(WDFDEVICE device, BATTERY_CONTEXT *battery)
{
    PHYSICAL_ADDRESS base;
    volatile ULONG *gpio;
    ULONG percent;

    if (battery->LedGpio != NULL) {
        return;
    }
    if (ReadParameter(device, L"StatusLeds", 1) == 0) {
        ReportLed(device, 0, LedNone);
        return;
    }

    percent = ReadParameter(device, L"StatusLedLowPercent", LED_LOW_PERCENT);
    if (percent > 50) {
        percent = LED_LOW_PERCENT;
    }
    battery->LedLowCharge = percent * (FULL_CHARGE / 100);

    base.QuadPart = LED_GPIO3_BASE;
    gpio = (volatile ULONG *)MmMapIoSpaceEx(base, 0x10, PAGE_READWRITE | PAGE_NOCACHE);
    if (gpio == NULL) {
        ReportLed(device, 2, LedNone);
        return;
    }
    if ((READ_REGISTER_ULONG(gpio + LED_GPIO_DDR_L / sizeof(ULONG)) & LED_ALL) != LED_ALL) {
        MmUnmapIoSpace((PVOID)gpio, 0x10);
        ReportLed(device, 3, LedNone);
        return;
    }

    battery->LedGpio = gpio;
    battery->LedState = LedNone;
    ReportLed(device, 1, LedNone);
}

static void ReleaseLeds(BATTERY_CONTEXT *battery)
{
    if (battery->LedGpio != NULL) {
        MmUnmapIoSpace((PVOID)battery->LedGpio, 0x10);
        battery->LedGpio = NULL;
    }
}

static void ShowLed(WDFDEVICE device, BATTERY_CONTEXT *battery, LED_STATE state)
{
    ULONG on;

    if ((battery->LedGpio == NULL) || (state == battery->LedState) || (state == LedFirmware)) {
        return;
    }

    switch (state) {
    case LedCharging: on = LED_AMBER; break;
    case LedLow:      on = LED_RED;   break;
    default:          on = LED_GREEN; break;
    }

    WRITE_REGISTER_ULONG(battery->LedGpio + LED_GPIO_DR_L / sizeof(ULONG), (LED_ALL << 16) | on);
    battery->LedState = state;
    ReportLed(device, 1, state);
}

static LED_STATE LedFor(const BATTERY_STATUS *status, ULONG charge, ULONG lowCharge)
{
    if ((status->PowerState & BATTERY_CHARGING) != 0) {
        return LedCharging;
    }
    if (((status->PowerState & BATTERY_DISCHARGING) != 0) && (charge <= lowCharge)) {
        return LedLow;
    }
    return LedOn;
}

static void RefreshBattery(BATTERY_CONTEXT *battery)
{
    BATTERY_SAMPLE sample;
    BATTERY_STATUS status;
    BOOLEAN changed = FALSE;
    NTSTATUS result;

    RtlZeroMemory(&sample, sizeof(sample));
    result = ReadBatteryStatus(&sample);

    status = sample.Status;

    WdfWaitLockAcquire(battery->StateLock, NULL);
    if (NT_SUCCESS(result)) {
        battery->FailedPolls = 0;
        if (!battery->Present) {
            if (++battery->Tag == 0) {
                ++battery->Tag;
            }
            battery->Present = TRUE;
            changed = TRUE;
        } else {
            changed = status.PowerState != battery->Status.PowerState ||
                      sample.Charge / 100 != battery->Charge / 100;
            if (battery->NotifyArmed &&
                (status.PowerState != battery->Notify.PowerState ||
                 status.Capacity < battery->Notify.LowCapacity ||
                 status.Capacity > battery->Notify.HighCapacity)) {
                battery->NotifyArmed = FALSE;
                changed = TRUE;
            }
        }
        battery->Status = status;
        battery->Charge = sample.Charge;
        battery->Temperature = sample.Temperature;
        battery->CycleCount = sample.CycleCount;
        battery->HealthPercent = sample.HealthPercent;
    } else if (battery->Present && ++battery->FailedPolls >= MAX_FAILED_POLLS) {
        battery->Present = FALSE;
        battery->NotifyArmed = FALSE;
        changed = TRUE;
    }
    WdfWaitLockRelease(battery->StateLock);

    ShowLed(WdfObjectContextGetObject(battery), battery,
            NT_SUCCESS(result) ? LedFor(&status, sample.Charge, battery->LedLowCharge) : LedFirmware);

    if (changed) {
        WdfWaitLockAcquire(battery->ClassLock, NULL);
        if (battery->ClassHandle != NULL) {
            BatteryClassStatusNotify(battery->ClassHandle);
        }
        WdfWaitLockRelease(battery->ClassLock);
    }
}

_Use_decl_annotations_
static void PollBattery(WDFTIMER timer)
{
    BATTERY_CONTEXT *battery = BatteryContext(WdfTimerGetParentObject(timer));
    RefreshBattery(battery);

    WdfWaitLockAcquire(battery->StateLock, NULL);
    if (battery->Running) {
        WdfTimerStart(timer, WDF_REL_TIMEOUT_IN_MS(BatteryPollInterval(battery)));
    }
    WdfWaitLockRelease(battery->StateLock);
}

_Use_decl_annotations_
static NTSTATUS StartPolling(WDFDEVICE device, WDF_POWER_DEVICE_STATE previousState)
{
    BATTERY_CONTEXT *battery = BatteryContext(device);
    UNREFERENCED_PARAMETER(previousState);
    SetupLeds(device, battery);
    RefreshBattery(battery);
    WdfWaitLockAcquire(battery->StateLock, NULL);
    battery->Running = TRUE;
    WdfTimerStart(battery->PollTimer, WDF_REL_TIMEOUT_IN_MS(BatteryPollInterval(battery)));
    WdfWaitLockRelease(battery->StateLock);
    return STATUS_SUCCESS;
}

// DisplayGate (VitaDisplayGate.h). On: read now, then every 2 s again.
// Off: nothing here; PollBattery re-arms at the 30 s interval from the
// poll already queued. PASSIVE_LEVEL, no lock held.
_Use_decl_annotations_
static VOID BatteryDisplayChanged(PVOID context, BOOLEAN displayOn)
{
    BATTERY_CONTEXT *battery = context;

    WdfWaitLockAcquire(battery->StateLock, NULL);
    if (battery->Running && displayOn) {
        WdfTimerStart(battery->PollTimer, WDF_REL_TIMEOUT_IN_MS(1));
    }
    WdfWaitLockRelease(battery->StateLock);
}

_Use_decl_annotations_
static NTSTATUS StopPolling(WDFDEVICE device, WDF_POWER_DEVICE_STATE targetState)
{
    BATTERY_CONTEXT *battery = BatteryContext(device);
    UNREFERENCED_PARAMETER(targetState);
    WdfWaitLockAcquire(battery->StateLock, NULL);
    battery->Running = FALSE;
    WdfWaitLockRelease(battery->StateLock);
    WdfTimerStop(battery->PollTimer, TRUE);

    // Leaving D0 (sleep, shutdown, removal): back to the firmware's green.
    ShowLed(device, battery, LedOn);
    battery->LedState = LedNone;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS BatteryIoctl(WDFDEVICE device, PIRP irp)
{
    BATTERY_CONTEXT *battery = BatteryContext(device);
    NTSTATUS status = STATUS_NOT_SUPPORTED;

    WdfWaitLockAcquire(battery->ClassLock, NULL);
    if (battery->ClassHandle != NULL) {
        status = BatteryClassIoctl(battery->ClassHandle, irp);
    }
    WdfWaitLockRelease(battery->ClassLock);

    if (status == STATUS_NOT_SUPPORTED) {
        IoSkipCurrentIrpStackLocation(irp);
        status = WdfDeviceWdmDispatchPreprocessedIrp(device, irp);
    }
    return status;
}

// WMI. The battery class driver (battc) provides BatteryStatus,
// BatteryTemperature, BatteryCycleCount and the other battery classes in
// root\wmi, but only for a miniport that registers its device with WMI and
// hands IRP_MJ_SYSTEM_CONTROL to BatteryClassSystemControl. This driver
// has no data blocks of its own. WMI requests arrive at PASSIVE_LEVEL; the
// class driver answers them from QueryStatus and QueryInformation, which
// only copy the last poll.
_Use_decl_annotations_
static NTSTATUS QueryWmiRegInfo(PDEVICE_OBJECT deviceObject, PULONG regFlags, PUNICODE_STRING instanceName,
                                PUNICODE_STRING *registryPath, PUNICODE_STRING mofResourceName,
                                PDEVICE_OBJECT *pdo)
{
    UNREFERENCED_PARAMETER(instanceName);
    UNREFERENCED_PARAMETER(mofResourceName);
    *regFlags = WMIREG_FLAG_INSTANCE_PDO;
    *registryPath = &ServiceKey;
    *pdo = WdfDeviceWdmGetPhysicalDevice(WdfWdmDeviceGetWdfDeviceHandle(deviceObject));
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS QueryWmiDataBlock(PDEVICE_OBJECT deviceObject, PIRP irp, ULONG guidIndex, ULONG instanceIndex,
                                  ULONG instanceCount, PULONG instanceLengthArray, ULONG bufferAvail,
                                  PUCHAR buffer)
{
    BATTERY_CONTEXT *battery = BatteryContext(WdfWdmDeviceGetWdfDeviceHandle(deviceObject));
    NTSTATUS status;
    UNREFERENCED_PARAMETER(instanceIndex);
    UNREFERENCED_PARAMETER(instanceCount);

    if (instanceLengthArray == NULL) {
        return WmiCompleteRequest(deviceObject, irp, STATUS_BUFFER_TOO_SMALL, 0, IO_NO_INCREMENT);
    }
    // Called from inside BatteryClassSystemControl, so BatterySystemControl
    // holds ClassLock and the handle is valid.
    status = BatteryClassQueryWmiDataBlock(battery->ClassHandle, deviceObject, irp, guidIndex,
                                           instanceLengthArray, bufferAvail, buffer);
    if (status == STATUS_WMI_GUID_NOT_FOUND) {
        status = WmiCompleteRequest(deviceObject, irp, STATUS_WMI_GUID_NOT_FOUND, 0, IO_NO_INCREMENT);
    }
    return status;
}

_Use_decl_annotations_
static NTSTATUS BatterySystemControl(WDFDEVICE device, PIRP irp)
{
    BATTERY_CONTEXT *battery = BatteryContext(device);
    SYSCTL_IRP_DISPOSITION disposition = IrpForward;
    NTSTATUS status = STATUS_NOT_SUPPORTED;

    WdfWaitLockAcquire(battery->ClassLock, NULL);
    if (battery->ClassHandle != NULL) {
        status = BatteryClassSystemControl(battery->ClassHandle, &battery->Wmi,
                                           WdfDeviceWdmGetDeviceObject(device), irp, &disposition);
    }
    WdfWaitLockRelease(battery->ClassLock);

    switch (disposition) {
    case IrpProcessed:
        break;
    case IrpNotCompleted:
        IoCompleteRequest(irp, IO_NO_INCREMENT);
        break;
    case IrpForward:
    case IrpNotWmi:
    default:
        IoSkipCurrentIrpStackLocation(irp);
        status = WdfDeviceWdmDispatchPreprocessedIrp(device, irp);
        break;
    }
    return status;
}

// Test aid: the result of the WMI registration in the device's "Device
// Parameters" key (0 = registered).
static void RecordWmiStatus(WDFDEVICE device, NTSTATUS status)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"VitaBattWmiStatus");
    WDFKEY key;

    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(device, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE,
                                            WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        WdfRegistryAssignULong(key, &name, (ULONG)status);
        WdfRegistryClose(key);
    }
}

_Use_decl_annotations_
static NTSTATUS RegisterBattery(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST translated)
{
    BATTERY_CONTEXT *battery = BatteryContext(device);
    BATTERY_MINIPORT_INFO_V1_1 callbacks = {0};
    NTSTATUS status;
    UNREFERENCED_PARAMETER(raw);
    UNREFERENCED_PARAMETER(translated);

    callbacks.MajorVersion = BATTERY_CLASS_MAJOR_VERSION;
    callbacks.MinorVersion = BATTERY_CLASS_MINOR_VERSION_1;
    callbacks.Context = battery;
    callbacks.QueryTag = QueryTag;
    callbacks.QueryInformation = QueryInformation;
    callbacks.QueryStatus = QueryStatus;
    callbacks.SetInformation = SetInformation;
    callbacks.SetStatusNotify = SetStatusNotify;
    callbacks.DisableStatusNotify = DisableStatusNotify;
    callbacks.Pdo = WdfDeviceWdmGetPhysicalDevice(device);
    callbacks.Fdo = WdfDeviceWdmGetDeviceObject(device);

    WdfWaitLockAcquire(battery->ClassLock, NULL);
    status = BatteryClassInitializeDevice((PBATTERY_MINIPORT_INFO)&callbacks, &battery->ClassHandle);
    WdfWaitLockRelease(battery->ClassLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    // Outside ClassLock: WMI may send its registration query at once, and
    // BatterySystemControl takes the lock. A failure costs only the WMI
    // classes, so the battery still starts.
    RtlZeroMemory(&battery->Wmi, sizeof(battery->Wmi));
    battery->Wmi.GuidCount = 0;
    battery->Wmi.GuidList = NULL;
    battery->Wmi.QueryWmiRegInfo = QueryWmiRegInfo;
    battery->Wmi.QueryWmiDataBlock = QueryWmiDataBlock;
    status = IoWMIRegistrationControl(callbacks.Fdo, WMIREG_ACTION_REGISTER);
    battery->WmiRegistered = NT_SUCCESS(status);
    RecordWmiStatus(device, status);
    // DisplayGate (VitaDisplayGate.h), off unless set.
    (VOID)VitaDisplayGateRegister(&battery->Display, device, L"VitaBatt", BatteryDisplayChanged, battery);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS UnregisterBattery(WDFDEVICE device, WDFCMRESLIST translated)
{
    BATTERY_CONTEXT *battery = BatteryContext(device);
    PVOID handle;
    UNREFERENCED_PARAMETER(translated);

    VitaDisplayGateUnregister(&battery->Display);

    // Before the class handle goes, and outside ClassLock: this waits for
    // WMI requests in progress, and those hold the lock.
    if (battery->WmiRegistered) {
        battery->WmiRegistered = FALSE;
        IoWMIRegistrationControl(WdfDeviceWdmGetDeviceObject(device), WMIREG_ACTION_DEREGISTER);
    }

    WdfWaitLockAcquire(battery->ClassLock, NULL);
    handle = battery->ClassHandle;
    battery->ClassHandle = NULL;
    WdfWaitLockRelease(battery->ClassLock);
    if (handle != NULL) {
        BatteryClassUnload(handle);
    }
    ReleaseLeds(battery);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS AddBattery(WDFDRIVER driver, PWDFDEVICE_INIT init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS power;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_TIMER_CONFIG timer;
    WDFDEVICE device;
    BATTERY_CONTEXT *battery;
    NTSTATUS status;
    UNREFERENCED_PARAMETER(driver);

    WdfDeviceInitSetDeviceType(init, FILE_DEVICE_BATTERY);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&power);
    power.EvtDevicePrepareHardware = RegisterBattery;
    power.EvtDeviceReleaseHardware = UnregisterBattery;
    power.EvtDeviceD0Entry = StartPolling;
    power.EvtDeviceD0Exit = StopPolling;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &power);

    status = WdfDeviceInitAssignWdmIrpPreprocessCallback(init, BatteryIoctl, IRP_MJ_DEVICE_CONTROL, NULL, 0);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = WdfDeviceInitAssignWdmIrpPreprocessCallback(init, BatterySystemControl, IRP_MJ_SYSTEM_CONTROL, NULL, 0);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, BATTERY_CONTEXT);
    attributes.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfDeviceCreate(&init, &attributes, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    battery = BatteryContext(device);

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfWaitLockCreate(&attributes, &battery->ClassLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = WdfWaitLockCreate(&attributes, &battery->StateLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_TIMER_CONFIG_INIT(&timer, PollBattery);
    timer.AutomaticSerialization = FALSE;
    attributes.ExecutionLevel = WdfExecutionLevelPassive;
    return WdfTimerCreate(&timer, &attributes, &battery->PollTimer);
}

_Use_decl_annotations_
NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING registryPath)
{
    WDF_DRIVER_CONFIG config;
    WDFDRIVER handle;
    NTSTATUS status;

    WDF_DRIVER_CONFIG_INIT(&config, AddBattery);
    status = WdfDriverCreate(driver, registryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, &handle);
    if (NT_SUCCESS(status)) {
        // The framework keeps this string for as long as the driver is loaded.
        RtlInitUnicodeString(&ServiceKey, WdfDriverGetRegistryPath(handle));
    }
    return status;
}
