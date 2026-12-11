// SPDX-License-Identifier: GPL-2.0-only
#include <ntddk.h>
#include <wdf.h>
#define RESHUB_USE_HELPER_ROUTINES
#include <reshub.h>
#include <gpio.h>
#include <spb.h>
#include <vhf.h>

#include "gamepad.h"
#include "padctl.h"
#include "../../include/VitaDisplayGate.h"

// Reported to the control panel (struct vitapad_state.driver_version):
// 1.0.0.18, a.b.c.d with a in the top byte. Keep it equal to the package.
#define PAD_DRIVER_VERSION 0x01000012
// Pending IOCTL_VITAPAD_WAIT_EVENT requests kept at most.
#define PAD_EVENT_WAITERS 4

static const GUID PadControlInterface = VITAPAD_CONTROL_GUID_INIT;

#define PAD_POLL_MS 10
#define PAD_IO_TIMEOUT_MS 50
// A failed read repeats the last good state for this many polls (250 ms),
// then the sticks centre and the buttons release.
#define PAD_HOLD_POLLS 25
// Two starts in a row must agree this closely before a centre that differs
// from the stored one replaces it.
#define PAD_CENTER_AGREE 500
// After a mode switch the old virtual device is deleted in the background;
// the new one is created once VHF reports the old one gone, or after this.
#define PAD_DELETE_WAIT_MS 5000
#define PAD_CREATE_RETRY_MS 1000
#define PAD_CREATE_ATTEMPTS 3
// Diagnostics for rumble requests are written at most this often.
#define PAD_RUMBLE_RECORD_MS 1000

// The rumble motor's PWM channel (PWM2 channel 7, PWM v4), which Gamepad.asl
// gives as the device's memory resource. The firmware starts it in
// continuous mode at 0 duty; this driver only writes DUTY and commits it.
// Registers as in Silicon/Rockchip/RK3576/Library/Rk3576PwmLib.
#define PAD_PWM_BYTES 0x1000
#define PAD_PWM_VERSION 0x000
#define PAD_PWM_ENABLE 0x004
#define PAD_PWM_PERIOD 0x010
#define PAD_PWM_DUTY 0x014
#define PAD_PWM_VERSION_MAJOR(v) (((v) >> 24) & 0xff)
#define PAD_PWM_VERSION_CHANNEL(v) (((v) >> 4) & 0xf)
#define PAD_PWM_MAJOR 4
#define PAD_PWM_CHANNEL 7
#define PAD_PWM_ENABLE_RUNNING 0x3          // PWM_CLK_EN | PWM_EN
#define PAD_PWM_ENABLE_UPDATE 0x00040004    // CTRL_UPDATE_EN, with its write mask

// VitaPadRumblePwm: what became of the motor's PWM channel at the last start.
enum {
    PAD_PWM_NO_RESOURCE = 0,  // firmware without the motor in Gamepad.asl
    PAD_PWM_READY = 1,
    PAD_PWM_MAP_FAILED = 2,
    PAD_PWM_WRONG_BLOCK = 3,  // VERSION is not PWM v4 channel 7
    PAD_PWM_NOT_RUNNING = 4,  // the firmware did not start the channel
};

typedef struct {
    WDFIOTARGET Gpio;
    WDFIOTARGET Spi;
    LARGE_INTEGER SpiConnection;
    WDFTIMER Timer;
    WDFWAITLOCK Lock;
    VHFHANDLE Vhf;
    WDFSPINLOCK ReportLock;
    ULONG Mode;
    // Set while a virtual device from before a mode switch is being deleted.
    volatile LONG VhfDeleting;
    ULONGLONG DeleteSince;
    ULONGLONG NextCreate;
    ULONG CreateFailures;
    BOOLEAN Started;
    BOOLEAN Running;
    BOOLEAN HaveReport;
    BOOLEAN SpiFrameValid;
    BOOLEAN CenterChecked;
    ULONG PinFailures;
    ULONG AxisFailures;
    UCHAR LastPins[VITA_PAD_GPIO_BYTES];
    int16_t LastAxes[VITA_PAD_AXES];
    UCHAR LastReport[VITA_PAD_XBOX_REPORT_BYTES];
    ULONG LastReportLength;
    struct vita_pad_calibration Calibration;
    struct vita_pad_chord Chord;
    // The last input report, for GetInputReport, and rumble requests (Xbox
    // mode). VHF calls in at up to DISPATCH_LEVEL, so these are under
    // ReportLock, a spin lock, not Lock.
    UCHAR Snapshot[VITA_PAD_XBOX_REPORT_BYTES];
    ULONG RumbleWrites;
    ULONG RumbleRecorded;
    ULONG RumbleLength;
    UCHAR RumbleRaw[16];
    struct vita_pad_rumble Rumble;
    ULONGLONG RumbleRecordAt;
    // The motor. Pwm is mapped while the hardware is prepared; MotorAllowed
    // is set in D0 only. Both, and MotorDuty, are under ReportLock.
    volatile UCHAR *Pwm;
    ULONG PwmPeriod;
    ULONG RumbleFloor;
    ULONG MotorDuty;
    BOOLEAN MotorAllowed;
    // Control panel interface (vitapadctl.h). All under Lock, except
    // EventQueue, which WDF serializes itself.
    WDFQUEUE EventQueue;
    struct vitapad_leds Leds;
    UCHAR LedSequence;
    // The request sent to the MCU on every poll: the poll command plus the
    // LED fields (vita_pad_request until LEDs have been set).
    UCHAR Request[VITA_PAD_FRAME_BYTES];
    struct vita_pad_menu Menu;
    ULONG Flags;                 // VITAPAD_FLAG_*
    ULONGLONG StateReadAt;       // last GET_STATE, for VITAPAD_FLAG_SUPPRESS
    ULONG CalState;              // VITAPAD_CALST_*
    NTSTATUS CalResult;
    uint16_t RangeMin[VITA_PAD_AXES];
    uint16_t RangeMax[VITA_PAD_AXES];
    uint16_t LastRaw[VITA_PAD_AXES];
    uint32_t LastControls;
    int16_t LastOutAxes[VITA_PAD_AXES];
    ULONG SpiFrames;
    ULONG SpiErrors;
    VITA_DISPLAY_GATE Display;   // DisplayGate: no polling while the display is off
} PAD_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PAD_CONTEXT, PadGetContext)
DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD PadAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE PadPrepare;
EVT_WDF_DEVICE_RELEASE_HARDWARE PadRelease;
EVT_WDF_DEVICE_D0_ENTRY PadStart;
EVT_WDF_DEVICE_D0_EXIT PadStop;
EVT_WDF_OBJECT_CONTEXT_CLEANUP PadCleanup;
EVT_WDF_TIMER PadPoll;
EVT_VHF_ASYNC_OPERATION PadWriteReport;
EVT_VHF_ASYNC_OPERATION PadGetInputReport;
EVT_VHF_CLEANUP PadVhfCleanup;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL PadIoControl;
static VITA_DISPLAY_CHANGED PadDisplayChanged;
static VOID PadLoadSettings(WDFDEVICE Device, PAD_CONTEXT *Ctx);

static ULONGLONG PadNowMs(VOID)
{
    return KeQueryInterruptTime() / 10000;
}

static NTSTATUS PadStatus(WDFDEVICE Device, PCWSTR Name, NTSTATUS Status)
{
    UNICODE_STRING value;
    WDFKEY key;

    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE,
                                            KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        RtlInitUnicodeString(&value, Name);
        WdfRegistryAssignULong(key, &value, (ULONG)Status);
        WdfRegistryClose(key);
    }
    return Status;
}

static UCHAR PadDescriptor[] = {
    0x05, 0x01, 0x09, 0x05, 0xa1, 0x01, // Generic Desktop Game Pad
    0x85, VITA_PAD_REPORT_ID,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x0d, // Button 1 through Button 13
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x0d, 0x81, 0x02,
    0x75, 0x03, 0x95, 0x01, 0x81, 0x03,
    0x05, 0x01, 0x09, 0x39,             // Eight-way hat, null when centered
    0x15, 0x00, 0x25, 0x07, 0x35, 0x00, 0x46, 0x3b, 0x01,
    0x65, 0x14, 0x75, 0x04, 0x95, 0x01, 0x81, 0x42,
    0x81, 0x03,                        // Pad the hat to a byte
    0x65, 0x00, 0x35, 0x00, 0x45, 0x00, // Reset physical range and units
    0x09, 0x30, 0x09, 0x31, 0x09, 0x33, 0x09, 0x34, // X, Y, Rx, Ry
    0x16, 0x01, 0x80, 0x26, 0xff, 0x7f,
    0x75, 0x10, 0x95, 0x04, 0x81, 0x02, 0xc0
};

// Xbox mode. The report descriptor of the HID device Windows' GIP driver
// makes for a wired Xbox One pad (045E:02FF), with ten buttons, as
// DsHidMini's XInputHID mode presents it (docs/XINPUTHID.md and
// 05_XIH_Col1_XInputHID.h in nefarius/DsHidMini). No report IDs, one
// top-level collection. Microsoft's xinputhid reads it by usage.
static UCHAR PadXboxDescriptor[] = {
    0x05, 0x01, 0x09, 0x05, 0xa1, 0x01,             // Generic Desktop Game Pad
    0xa1, 0x00, 0x09, 0x30, 0x09, 0x31,             // X, Y
    0x15, 0x00, 0x27, 0xff, 0xff, 0x00, 0x00,       // 0..65535
    0x95, 0x02, 0x75, 0x10, 0x81, 0x02, 0xc0,
    0xa1, 0x00, 0x09, 0x33, 0x09, 0x34,             // Rx, Ry
    0x15, 0x00, 0x27, 0xff, 0xff, 0x00, 0x00,
    0x95, 0x02, 0x75, 0x10, 0x81, 0x02, 0xc0,
    0x05, 0x01, 0x09, 0x32,                         // Z: left trigger, 10 bits
    0x15, 0x00, 0x26, 0xff, 0x03, 0x95, 0x01, 0x75, 0x0a, 0x81, 0x02,
    0x15, 0x00, 0x25, 0x00, 0x75, 0x06, 0x95, 0x01, 0x81, 0x03,
    0x05, 0x01, 0x09, 0x35,                         // Rz: right trigger
    0x15, 0x00, 0x26, 0xff, 0x03, 0x95, 0x01, 0x75, 0x0a, 0x81, 0x02,
    0x15, 0x00, 0x25, 0x00, 0x75, 0x06, 0x95, 0x01, 0x81, 0x03,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x0a,             // Buttons 1-10
    0x95, 0x0a, 0x75, 0x01, 0x81, 0x02,
    0x15, 0x00, 0x25, 0x00, 0x75, 0x06, 0x95, 0x01, 0x81, 0x03,
    0x05, 0x01, 0x09, 0x39,                         // Hat 1-8, 0 = centred
    0x15, 0x01, 0x25, 0x08, 0x35, 0x00, 0x46, 0x3b, 0x01,
    0x66, 0x14, 0x00, 0x75, 0x04, 0x95, 0x01, 0x81, 0x42,
    0x75, 0x04, 0x95, 0x01, 0x15, 0x00, 0x25, 0x00,
    0x35, 0x00, 0x45, 0x00, 0x65, 0x00, 0x81, 0x03,
    0xa1, 0x02,                                     // Rumble output
    0x05, 0x0f, 0x09, 0x97,                         //   DC Enable Actuators
    0x15, 0x00, 0x25, 0x01, 0x75, 0x04, 0x95, 0x01, 0x91, 0x02,
    0x15, 0x00, 0x25, 0x00, 0x91, 0x03,
    0x09, 0x70,                                     //   Magnitude x4, 0-100
    0x15, 0x00, 0x25, 0x64, 0x75, 0x08, 0x95, 0x04, 0x91, 0x02,
    0x09, 0x50, 0x66, 0x01, 0x10, 0x55, 0x0e,       //   Duration
    0x26, 0xff, 0x00, 0x95, 0x01, 0x91, 0x02,
    0x09, 0xa7, 0x91, 0x02,                         //   Start Delay
    0x65, 0x00, 0x55, 0x00, 0x09, 0x7c, 0x91, 0x02, //   Loop Count
    0xc0,
    0x05, 0x01, 0x09, 0x80, 0xa1, 0x00, 0x09, 0x85, // System Main Menu: Xbox button
    0x15, 0x00, 0x25, 0x01, 0x95, 0x01, 0x75, 0x01, 0x81, 0x02,
    0x15, 0x00, 0x25, 0x00, 0x75, 0x07, 0x95, 0x01, 0x81, 0x03,
    0xc0,
    0x05, 0x06, 0x09, 0x20,                         // Battery Strength
    0x15, 0x00, 0x26, 0xff, 0x00, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
    0xc0
};

// The virtual device's hardware ID in Xbox mode (REG_MULTI_SZ). Windows'
// xinputhid.inf ([GIP_Hid]) matches the HID collection Windows makes from
// it and loads xinputhid.sys above it, which gives XInput the pad. VHF puts
// HID_DEVICE_SYSTEM_VHF before it, so hidvhf.inf still installs the VHF
// device itself.
static WCHAR PadXboxHardwareIds[] = L"HID\\VID_045E&PID_02FF&IG_00\0";

// VitaPadMode is the mode chosen on this device (the chord, or the kit's
// script); VitaPadDefaultMode is the package's default, which the INF
// rewrites on every install. The chosen mode wins; with neither, HID.
static ULONG PadReadMode(WDFDEVICE Device)
{
    UNICODE_STRING modeName = RTL_CONSTANT_STRING(L"VitaPadMode");
    UNICODE_STRING defaultName = RTL_CONSTANT_STRING(L"VitaPadDefaultMode");
    ULONG chosen = 0;
    ULONG fallback = 0;
    ULONG mode = VITA_PAD_MODE_HID;
    WDFKEY key;

    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_QUERY_VALUE,
                                            WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        if (NT_SUCCESS(WdfRegistryQueryULong(key, &modeName, &chosen))) {
            mode = chosen;
        } else if (NT_SUCCESS(WdfRegistryQueryULong(key, &defaultName, &fallback))) {
            mode = fallback;
        }
        WdfRegistryClose(key);
    }
    return mode == VITA_PAD_MODE_XBOX ? VITA_PAD_MODE_XBOX : VITA_PAD_MODE_HID;
}

static VOID PadWriteULong(WDFDEVICE Device, PCWSTR Name, ULONG Value)
{
    UNICODE_STRING name;
    WDFKEY key;

    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE,
                                            WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        RtlInitUnicodeString(&name, Name);
        WdfRegistryAssignULong(key, &name, Value);
        WdfRegistryClose(key);
    }
}

// Creates and starts the virtual HID device for Ctx->Mode. VitaPadModeActive
// records the mode it runs in, VitaPadVhfCreate and VitaPadVhfStart how
// creating it went.
static NTSTATUS PadCreateVhf(WDFDEVICE Device, PAD_CONTEXT *Ctx, BOOLEAN Start)
{
    VHF_CONFIG vhf;
    NTSTATUS status;

    if (Ctx->Mode == VITA_PAD_MODE_XBOX) {
        VHF_CONFIG_INIT(&vhf, WdfDeviceWdmGetDeviceObject(Device),
                        (USHORT)sizeof(PadXboxDescriptor), PadXboxDescriptor);
        vhf.VendorID = VITA_PAD_XBOX_VENDOR_ID;
        vhf.ProductID = VITA_PAD_XBOX_PRODUCT_ID;
        vhf.HardwareIDs = PadXboxHardwareIds;
        vhf.HardwareIDsLength = (USHORT)sizeof(PadXboxHardwareIds);
        vhf.EvtVhfAsyncOperationWriteReport = PadWriteReport;
        vhf.EvtVhfAsyncOperationGetInputReport = PadGetInputReport;
    } else {
        VHF_CONFIG_INIT(&vhf, WdfDeviceWdmGetDeviceObject(Device),
                        (USHORT)sizeof(PadDescriptor), PadDescriptor);
    }
    vhf.VhfClientContext = Ctx;
    vhf.EvtVhfCleanup = PadVhfCleanup;

    status = PadStatus(Device, L"VitaPadVhfCreate", VhfCreate(&vhf, &Ctx->Vhf));
    if (!NT_SUCCESS(status)) {
        Ctx->Vhf = NULL;
        return status;
    }
    PadWriteULong(Device, L"VitaPadModeActive", Ctx->Mode);
    Ctx->Started = FALSE;
    Ctx->HaveReport = FALSE;
    if (Ctx->Mode == VITA_PAD_MODE_XBOX) {
        const UCHAR pins[VITA_PAD_GPIO_BYTES] = {0xff, 0xff, 0xff};
        const int16_t axes[VITA_PAD_AXES] = {0};
        WdfSpinLockAcquire(Ctx->ReportLock);
        VitaPadXboxReport(Ctx->Snapshot, VitaPadControls(pins), axes);
        WdfSpinLockRelease(Ctx->ReportLock);
    }
    if (Start) {
        status = PadStatus(Device, L"VitaPadVhfStart", VhfStart(Ctx->Vhf));
        if (!NT_SUCCESS(status)) {
            InterlockedExchange(&Ctx->VhfDeleting, 1);
            Ctx->DeleteSince = PadNowMs();
            VhfDelete(Ctx->Vhf, FALSE);
            Ctx->Vhf = NULL;
            return status;
        }
        Ctx->Started = TRUE;
    }
    return STATUS_SUCCESS;
}

VOID PadVhfCleanup(PVOID VhfClientContext)
{
    PAD_CONTEXT *ctx = VhfClientContext;
    InterlockedExchange(&ctx->VhfDeleting, 0);
}

// Sets the motor's duty, in PWM counter cycles. Call with ReportLock held.
static VOID PadMotorLocked(PAD_CONTEXT *Ctx, ULONG Duty)
{
    if (Ctx->Pwm == NULL || Duty == Ctx->MotorDuty) {
        return;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Pwm + PAD_PWM_DUTY), Duty);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Pwm + PAD_PWM_ENABLE), PAD_PWM_ENABLE_UPDATE);
    Ctx->MotorDuty = Duty;
}

// Stops the motor and, unless Allow, ignores rumble until allowed again.
static VOID PadMotorOff(PAD_CONTEXT *Ctx, BOOLEAN Allow)
{
    WdfSpinLockAcquire(Ctx->ReportLock);
    Ctx->MotorAllowed = Allow;
    PadMotorLocked(Ctx, 0);
    WdfSpinLockRelease(Ctx->ReportLock);
}

// Rumble from XInput (Xbox mode only). The request drives the motor by its
// strongest magnitude (VitaPadRumblePercent) and is kept for the
// VitaPadRumble* diagnostics.
VOID PadWriteReport(PVOID VhfClientContext, VHFOPERATIONHANDLE VhfOperationHandle,
                    PVOID VhfOperationContext, PHID_XFER_PACKET HidTransferPacket)
{
    PAD_CONTEXT *ctx = VhfClientContext;
    struct vita_pad_rumble rumble = {0};
    NTSTATUS status = STATUS_INVALID_BUFFER_SIZE;
    UNREFERENCED_PARAMETER(VhfOperationContext);

    if (HidTransferPacket != NULL && HidTransferPacket->reportBuffer != NULL &&
        HidTransferPacket->reportBufferLen != 0) {
        ULONG length = min(HidTransferPacket->reportBufferLen, (ULONG)sizeof(ctx->RumbleRaw));
        BOOLEAN valid = VitaPadXboxRumble(HidTransferPacket->reportBuffer,
                                          HidTransferPacket->reportBufferLen, &rumble);
        WdfSpinLockAcquire(ctx->ReportLock);
        RtlCopyMemory(ctx->RumbleRaw, HidTransferPacket->reportBuffer, length);
        ctx->RumbleLength = HidTransferPacket->reportBufferLen;
        if (valid) {
            ctx->Rumble = rumble;
            if (ctx->MotorAllowed) {
                PadMotorLocked(ctx, VitaPadRumbleDuty(VitaPadRumblePercent(&rumble, ctx->RumbleFloor),
                                                      ctx->PwmPeriod));
            }
        }
        ++ctx->RumbleWrites;
        WdfSpinLockRelease(ctx->ReportLock);
        // Never fail the write, even one that cannot be read or with no
        // motor: a refusal could make xinputhid treat the pad as broken. The
        // raw bytes are recorded.
        status = STATUS_SUCCESS;
    }
    VhfAsyncOperationComplete(VhfOperationHandle, status);
}

// HidD_GetInputReport (Xbox mode): the last report sent. The report has no
// ID; a buffer one byte longer than the report gets the zero ID byte first,
// as the HID class passes it.
VOID PadGetInputReport(PVOID VhfClientContext, VHFOPERATIONHANDLE VhfOperationHandle,
                       PVOID VhfOperationContext, PHID_XFER_PACKET HidTransferPacket)
{
    PAD_CONTEXT *ctx = VhfClientContext;
    NTSTATUS status = STATUS_BUFFER_TOO_SMALL;
    UNREFERENCED_PARAMETER(VhfOperationContext);

    if (HidTransferPacket == NULL || HidTransferPacket->reportBuffer == NULL ||
        HidTransferPacket->reportId != 0) {
        status = STATUS_INVALID_DEVICE_REQUEST;
    } else if (HidTransferPacket->reportBufferLen >= VITA_PAD_XBOX_REPORT_BYTES) {
        PUCHAR out = HidTransferPacket->reportBuffer;
        if (HidTransferPacket->reportBufferLen > VITA_PAD_XBOX_REPORT_BYTES) {
            *out++ = 0;
        }
        WdfSpinLockAcquire(ctx->ReportLock);
        RtlCopyMemory(out, ctx->Snapshot, VITA_PAD_XBOX_REPORT_BYTES);
        WdfSpinLockRelease(ctx->ReportLock);
        status = STATUS_SUCCESS;
    }
    VhfAsyncOperationComplete(VhfOperationHandle, status);
}

static VOID PadRecordRumble(WDFDEVICE Device, PAD_CONTEXT *Ctx, ULONGLONG Now)
{
    UNICODE_STRING rawName = RTL_CONSTANT_STRING(L"VitaPadRumbleReport");
    UNICODE_STRING lengthName = RTL_CONSTANT_STRING(L"VitaPadRumbleBytes");
    UNICODE_STRING writesName = RTL_CONSTANT_STRING(L"VitaPadRumbleWrites");
    UNICODE_STRING motorsName = RTL_CONSTANT_STRING(L"VitaPadRumbleMotors");
    UNICODE_STRING dutyName = RTL_CONSTANT_STRING(L"VitaPadRumbleDuty");
    UCHAR raw[sizeof(Ctx->RumbleRaw)];
    ULONG duty;
    struct vita_pad_rumble rumble;
    ULONG writes;
    ULONG length;
    WDFKEY key;

    if (Now < Ctx->RumbleRecordAt || *(volatile ULONG *)&Ctx->RumbleWrites == Ctx->RumbleRecorded) {
        return;
    }
    WdfSpinLockAcquire(Ctx->ReportLock);
    writes = Ctx->RumbleWrites;
    length = Ctx->RumbleLength;
    rumble = Ctx->Rumble;
    duty = Ctx->MotorDuty;
    RtlCopyMemory(raw, Ctx->RumbleRaw, sizeof(raw));
    WdfSpinLockRelease(Ctx->ReportLock);
    if (writes == Ctx->RumbleRecorded) {
        return;
    }
    Ctx->RumbleRecorded = writes;
    Ctx->RumbleRecordAt = Now + PAD_RUMBLE_RECORD_MS;
    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE,
                                            WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        WdfRegistryAssignValue(key, &rawName, REG_BINARY, min(length, (ULONG)sizeof(raw)), raw);
        WdfRegistryAssignULong(key, &lengthName, length);
        WdfRegistryAssignULong(key, &writesName, writes);
        // Strong (left) motor in the high byte, weak (right) in the low byte.
        WdfRegistryAssignULong(key, &motorsName, ((ULONG)rumble.strong << 8) | rumble.weak);
        // The duty written to the motor's PWM, in cycles of VitaPadRumblePeriod.
        WdfRegistryAssignULong(key, &dutyName, duty);
        WdfRegistryClose(key);
    }
}

static NTSTATUS PadOpenTarget(WDFDEVICE Device, LARGE_INTEGER Connection,
                              ACCESS_MASK Access, WDFIOTARGET *Target)
{
    DECLARE_UNICODE_STRING_SIZE(path, RESOURCE_HUB_PATH_SIZE);
    WDF_IO_TARGET_OPEN_PARAMS open;
    NTSTATUS status = RESOURCE_HUB_CREATE_PATH_FROM_ID(&path,
        Connection.LowPart, Connection.HighPart);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = WdfIoTargetCreate(Device, WDF_NO_OBJECT_ATTRIBUTES, Target);
    if (NT_SUCCESS(status)) {
        WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&open, &path, Access);
        status = WdfIoTargetOpen(*Target, &open);
        if (!NT_SUCCESS(status)) {
            WdfObjectDelete(*Target);
            *Target = NULL;
        }
    }
    return status;
}

static VOID PadCloseTarget(WDFIOTARGET *Target)
{
    if (*Target != NULL) {
        WdfIoTargetClose(*Target);
        WdfObjectDelete(*Target);
        *Target = NULL;
    }
}

// VitaPadRumbleFloor (0-100, optional): the least duty, in percent, for a
// request above 0. Read at each start and each mode switch.
static ULONG PadReadFloor(WDFDEVICE Device)
{
    UNICODE_STRING floorName = RTL_CONSTANT_STRING(L"VitaPadRumbleFloor");
    ULONG floor = VITA_PAD_RUMBLE_FLOOR;
    WDFKEY key;

    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_QUERY_VALUE,
                                            WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        if (!NT_SUCCESS(WdfRegistryQueryULong(key, &floorName, &floor)) || floor > VITA_PAD_RUMBLE_MAX) {
            floor = VITA_PAD_RUMBLE_FLOOR;
        }
        WdfRegistryClose(key);
    }
    return floor;
}

// Maps the motor's PWM channel if Gamepad.asl gives it, and checks that it is
// the channel the firmware started. Without it the pad works as before and
// rumble is only recorded. VitaPadRumblePwm says which case this is.
static VOID PadPrepareMotor(WDFDEVICE Device, PAD_CONTEXT *Ctx, PCM_PARTIAL_RESOURCE_DESCRIPTOR Memory)
{
    ULONG state = PAD_PWM_NO_RESOURCE;
    ULONG version = 0;
    ULONG enable = 0;
    ULONG period = 0;
    ULONG floor = PadReadFloor(Device);
    volatile UCHAR *pwm = NULL;

    if (Memory != NULL) {
        pwm = MmMapIoSpaceEx(Memory->u.Memory.Start, PAD_PWM_BYTES, PAGE_READWRITE | PAGE_NOCACHE);
        state = PAD_PWM_MAP_FAILED;
    }
    if (pwm != NULL) {
        version = READ_REGISTER_ULONG((volatile ULONG *)(pwm + PAD_PWM_VERSION));
        enable = READ_REGISTER_ULONG((volatile ULONG *)(pwm + PAD_PWM_ENABLE));
        period = READ_REGISTER_ULONG((volatile ULONG *)(pwm + PAD_PWM_PERIOD));
        if (PAD_PWM_VERSION_MAJOR(version) != PAD_PWM_MAJOR ||
            PAD_PWM_VERSION_CHANNEL(version) != PAD_PWM_CHANNEL) {
            state = PAD_PWM_WRONG_BLOCK;
        } else if ((enable & PAD_PWM_ENABLE_RUNNING) != PAD_PWM_ENABLE_RUNNING || period == 0) {
            state = PAD_PWM_NOT_RUNNING;
        } else {
            state = PAD_PWM_READY;
        }
        if (state != PAD_PWM_READY) {
            MmUnmapIoSpace((PVOID)pwm, PAD_PWM_BYTES);
            pwm = NULL;
        }
    }

    WdfSpinLockAcquire(Ctx->ReportLock);
    Ctx->Pwm = pwm;
    Ctx->PwmPeriod = period;
    Ctx->RumbleFloor = floor;
    Ctx->MotorAllowed = FALSE;
    // Unknown until written: force the first write, which also stops a
    // motor left running.
    Ctx->MotorDuty = MAXULONG;
    PadMotorLocked(Ctx, 0);
    Ctx->MotorDuty = 0;
    WdfSpinLockRelease(Ctx->ReportLock);

    PadWriteULong(Device, L"VitaPadRumblePwm", state);
    PadWriteULong(Device, L"VitaPadRumblePwmVersion", version);
    PadWriteULong(Device, L"VitaPadRumblePeriod", period);
}

NTSTATUS PadPrepare(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    PAD_CONTEXT *ctx = PadGetContext(Device);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR gpio = NULL;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR spi = NULL;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR memory = NULL;
    ULONG count = WdfCmResourceListGetCount(Translated);
    UNREFERENCED_PARAMETER(Raw);

    for (ULONG i = 0; i < count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR resource = WdfCmResourceListGetDescriptor(Translated, i);
        if (resource != NULL && resource->Type == CmResourceTypeMemory &&
            resource->u.Memory.Length >= PAD_PWM_BYTES && memory == NULL) {
            memory = resource;
            continue;
        }
        if (resource == NULL || resource->Type != CmResourceTypeConnection) {
            continue;
        }
        if (resource->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_GPIO &&
            resource->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_GPIO_IO) {
            gpio = resource;
        } else if (resource->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_SERIAL &&
                   resource->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_SERIAL_SPI) {
            spi = resource;
        }
    }

    if (gpio == NULL || spi == NULL) {
        return PadStatus(Device, L"VitaPadResources", STATUS_DEVICE_CONFIGURATION_ERROR);
    }
    PadStatus(Device, L"VitaPadResources", STATUS_SUCCESS);
    LARGE_INTEGER gpioConnection;
    gpioConnection.LowPart = gpio->u.Connection.IdLowPart;
    gpioConnection.HighPart = gpio->u.Connection.IdHighPart;
    NTSTATUS status = PadOpenTarget(Device, gpioConnection, GENERIC_READ, &ctx->Gpio);
    PadStatus(Device, L"VitaPadGpioOpen", status);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    ctx->SpiConnection.LowPart = spi->u.Connection.IdLowPart;
    ctx->SpiConnection.HighPart = spi->u.Connection.IdHighPart;
    RtlZeroMemory(&ctx->Calibration, sizeof(ctx->Calibration));
    ctx->CenterChecked = FALSE;
    ctx->CalState = VITAPAD_CALST_IDLE;
    PadLoadSettings(Device, ctx);
    PadPrepareMotor(Device, ctx, memory);
    // DisplayGate (VitaDisplayGate.h), off unless set.
    (VOID)VitaDisplayGateRegister(&ctx->Display, Device, L"VitaPad", PadDisplayChanged, ctx);
    return STATUS_SUCCESS;
}

NTSTATUS PadRelease(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    PAD_CONTEXT *ctx = PadGetContext(Device);
    volatile UCHAR *pwm;
    UNREFERENCED_PARAMETER(Translated);

    VitaDisplayGateUnregister(&ctx->Display);
    PadMotorOff(ctx, FALSE);
    WdfSpinLockAcquire(ctx->ReportLock);
    pwm = ctx->Pwm;
    ctx->Pwm = NULL;
    WdfSpinLockRelease(ctx->ReportLock);
    if (pwm != NULL) {
        MmUnmapIoSpace((PVOID)pwm, PAD_PWM_BYTES);
    }
    PadCloseTarget(&ctx->Spi);
    PadCloseTarget(&ctx->Gpio);
    return STATUS_SUCCESS;
}

static NTSTATUS PadReadPins(WDFIOTARGET Target, UCHAR Pins[VITA_PAD_GPIO_BYTES])
{
    WDF_MEMORY_DESCRIPTOR output;
    WDF_REQUEST_SEND_OPTIONS options;
    ULONG_PTR count = 0;

    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&output, Pins, VITA_PAD_GPIO_BYTES);
    WDF_REQUEST_SEND_OPTIONS_INIT(&options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&options, WDF_REL_TIMEOUT_IN_MS(PAD_IO_TIMEOUT_MS));
    NTSTATUS status = WdfIoTargetSendIoctlSynchronously(Target, NULL, IOCTL_GPIO_READ_PINS,
                                                        NULL, &output, &options, &count);
    if (!NT_SUCCESS(status) || count != VITA_PAD_GPIO_BYTES) {
        RtlFillMemory(Pins, VITA_PAD_GPIO_BYTES, 0xff);
        return NT_SUCCESS(status) ? STATUS_DEVICE_PROTOCOL_ERROR : status;
    }
    return STATUS_SUCCESS;
}

static VOID PadSpiTrace(WDFDEVICE Device, NTSTATUS Status, ULONG_PTR Count,
                        const UCHAR Frame[VITA_PAD_FRAME_BYTES])
{
    UNICODE_STRING statusName = RTL_CONSTANT_STRING(L"VitaPadSpiTransfer");
    UNICODE_STRING countName = RTL_CONSTANT_STRING(L"VitaPadSpiBytes");
    UNICODE_STRING frameName = RTL_CONSTANT_STRING(L"VitaPadSpiFrame");
    WDFKEY key;

    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE,
                                            KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        WdfRegistryAssignULong(key, &statusName, (ULONG)Status);
        WdfRegistryAssignULong(key, &countName, (ULONG)Count);
        WdfRegistryAssignValue(key, &frameName, REG_BINARY, VITA_PAD_FRAME_BYTES, (PVOID)Frame);
        WdfRegistryClose(key);
    }
}

static BOOLEAN PadCentersWithin(const uint16_t A[VITA_PAD_AXES], const uint16_t B[VITA_PAD_AXES],
                                ULONG Limit)
{
    for (ULONG i = 0; i < VITA_PAD_AXES; ++i) {
        ULONG difference = A[i] > B[i] ? (ULONG)(A[i] - B[i]) : (ULONG)(B[i] - A[i]);
        if (difference > Limit) {
            return FALSE;
        }
    }
    return TRUE;
}

static BOOLEAN PadQueryCenter(WDFKEY Key, PCUNICODE_STRING Name, uint16_t Center[VITA_PAD_AXES])
{
    ULONG length = 0;
    ULONG type = 0;
    return NT_SUCCESS(WdfRegistryQueryValue(Key, Name, VITA_PAD_AXES * sizeof(uint16_t), Center,
                                            &length, &type)) &&
           type == REG_BINARY && length == VITA_PAD_AXES * sizeof(uint16_t) &&
           VitaPadCenterPlausible(Center);
}

// The centre is learned from the first frames after each start, so a stick
// held then would be taken as centred. Compare it with the centre stored by
// earlier starts and keep the stored one when they disagree. A centre that
// two starts in a row agree on replaces the stored one, so a wrong first
// value cannot stay for good.
static VOID PadReconcileCenter(WDFDEVICE Device, PAD_CONTEXT *Ctx)
{
    UNICODE_STRING centerName = RTL_CONSTANT_STRING(L"VitaPadCenter");
    UNICODE_STRING candidateName = RTL_CONSTANT_STRING(L"VitaPadCenterCandidate");
    UNICODE_STRING heldName = RTL_CONSTANT_STRING(L"VitaPadCenterHeld");
    uint16_t *learned = Ctx->Calibration.center;
    uint16_t stored[VITA_PAD_AXES];
    uint16_t candidate[VITA_PAD_AXES];
    ULONG held = 0;
    WDFKEY key;

    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE,
                                             KEY_QUERY_VALUE | KEY_SET_VALUE,
                                             WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        return;
    }

    if (!PadQueryCenter(key, &centerName, stored)) {
        WdfRegistryAssignValue(key, &centerName, REG_BINARY, sizeof(stored), learned);
    } else if (PadCentersWithin(learned, stored, VITA_PAD_CENTER_TOLERANCE)) {
        if (!PadCentersWithin(learned, stored, VITA_PAD_CENTER_UPDATE)) {
            WdfRegistryAssignValue(key, &centerName, REG_BINARY, sizeof(stored), learned);
        }
        WdfRegistryRemoveValue(key, &candidateName);
    } else if (PadQueryCenter(key, &candidateName, candidate) &&
               PadCentersWithin(learned, candidate, PAD_CENTER_AGREE)) {
        WdfRegistryAssignValue(key, &centerName, REG_BINARY, sizeof(stored), learned);
        WdfRegistryRemoveValue(key, &candidateName);
    } else {
        WdfRegistryAssignValue(key, &candidateName, REG_BINARY, sizeof(stored), learned);
        RtlCopyMemory(learned, stored, sizeof(stored));
        held = 1;
    }
    WdfRegistryAssignULong(key, &heldName, held);
    WdfRegistryClose(key);
}

// The control panel's "centre" step: the centre just learned with the
// sticks at rest is saved as is, without the agreement check that guards
// the centre learned at each start.
static VOID PadSaveCenter(WDFDEVICE Device, PAD_CONTEXT *Ctx)
{
    UNICODE_STRING centerName = RTL_CONSTANT_STRING(L"VitaPadCenter");
    UNICODE_STRING candidateName = RTL_CONSTANT_STRING(L"VitaPadCenterCandidate");
    UNICODE_STRING heldName = RTL_CONSTANT_STRING(L"VitaPadCenterHeld");
    WDFKEY key;

    Ctx->CalState = VITAPAD_CALST_IDLE;
    if (!VitaPadCenterPlausible(Ctx->Calibration.center)) {
        Ctx->CalResult = STATUS_DATA_ERROR;
        return;
    }
    Ctx->CalResult = WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE,
                                              KEY_QUERY_VALUE | KEY_SET_VALUE,
                                              WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (NT_SUCCESS(Ctx->CalResult)) {
        Ctx->CalResult = WdfRegistryAssignValue(key, &centerName, REG_BINARY,
                                                sizeof(Ctx->Calibration.center),
                                                Ctx->Calibration.center);
        WdfRegistryRemoveValue(key, &candidateName);
        WdfRegistryAssignULong(key, &heldName, 0);
        WdfRegistryClose(key);
    }
}

static VOID PadSaveBinary(WDFDEVICE Device, PCWSTR Name, ULONG Length, PVOID Data)
{
    UNICODE_STRING name;
    WDFKEY key;

    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE,
                                            WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        RtlInitUnicodeString(&name, Name);
        if (Data == NULL) {
            WdfRegistryRemoveValue(key, &name);
        } else {
            WdfRegistryAssignValue(key, &name, REG_BINARY, Length, Data);
        }
        WdfRegistryClose(key);
    }
}

static BOOLEAN PadQueryBinary(WDFKEY Key, PCWSTR Name, ULONG Length, PVOID Data)
{
    UNICODE_STRING name;
    ULONG got = 0;
    ULONG type = 0;

    RtlInitUnicodeString(&name, Name);
    return NT_SUCCESS(WdfRegistryQueryValue(Key, &name, Length, Data, &got, &type)) &&
           type == REG_BINARY && got == Length;
}

// Settings the control panel saved: the stick range and deadzones, the
// flags and the LEDs. Read at every PrepareHardware, after the calibration
// has been cleared.
static VOID PadLoadSettings(WDFDEVICE Device, PAD_CONTEXT *Ctx)
{
    UNICODE_STRING deadzoneName = RTL_CONSTANT_STRING(L"VitaPadDeadzone");
    UNICODE_STRING flagsName = RTL_CONSTANT_STRING(L"VitaPadFlags");
    uint16_t center[VITA_PAD_AXES];
    uint16_t range[2 * VITA_PAD_AXES];
    struct vitapad_leds leds;
    ULONG value;
    WDFKEY key;

    RtlCopyMemory(Ctx->Request, vita_pad_request, sizeof(Ctx->Request));
    VitaPadLedDefault(&Ctx->Leds);
    Ctx->Flags = 0;
    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_QUERY_VALUE,
                                             WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        return;
    }
    // The range is only used with a saved centre it was recorded around.
    if (PadQueryBinary(key, L"VitaPadRange", sizeof(range), range) &&
        PadQueryBinary(key, L"VitaPadCenter", sizeof(center), center) &&
        VitaPadRangePlausible(center, range, range + VITA_PAD_AXES)) {
        RtlCopyMemory(Ctx->Calibration.min, range, sizeof(Ctx->Calibration.min));
        RtlCopyMemory(Ctx->Calibration.max, range + VITA_PAD_AXES, sizeof(Ctx->Calibration.max));
    }
    if (NT_SUCCESS(WdfRegistryQueryULong(key, &deadzoneName, &value))) {
        Ctx->Calibration.deadzone[0] = (uint16_t)min(value & 0xffff, VITA_PAD_DEADZONE_MAX);
        Ctx->Calibration.deadzone[1] = (uint16_t)min(value >> 16, VITA_PAD_DEADZONE_MAX);
        Ctx->Calibration.deadzone_set = true;
    }
    if (NT_SUCCESS(WdfRegistryQueryULong(key, &flagsName, &value))) {
        Ctx->Flags = value & (VITAPAD_FLAG_SWAP_AB | VITAPAD_FLAG_MENU_PASSTHROUGH);
    }
    if (PadQueryBinary(key, L"VitaPadLeds", sizeof(leds), &leds) && VitaPadLedValid(&leds)) {
        Ctx->Leds = leds;
        VitaPadLedFrame(Ctx->Request, &Ctx->Leds, ++Ctx->LedSequence);
    }
    WdfRegistryClose(key);
}

static NTSTATUS PadReadAxes(WDFDEVICE Device, PAD_CONTEXT *Ctx, int16_t Axes[VITA_PAD_AXES],
                           BOOLEAN InitialRead)
{
    if (Ctx->Spi == NULL) {
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    UCHAR tx[VITA_PAD_FRAME_BYTES];
    UCHAR rx[VITA_PAD_FRAME_BYTES] = {0};
    uint16_t raw[VITA_PAD_AXES];
    SPB_TRANSFER_LIST_AND_ENTRIES(2) sequence;
    WDF_MEMORY_DESCRIPTOR input;
    WDF_REQUEST_SEND_OPTIONS options;
    ULONG_PTR count = 0;

    RtlCopyMemory(tx, Ctx->Request, sizeof(tx));
    SPB_TRANSFER_LIST_INIT(&sequence.List, 2);
    sequence.List.Transfers[0] =
        SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(SpbTransferDirectionToDevice, 0, tx, sizeof(tx));
    sequence.List.Transfers[1] =
        SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(SpbTransferDirectionFromDevice, 0, rx, sizeof(rx));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&input, &sequence, sizeof(sequence));
    WDF_REQUEST_SEND_OPTIONS_INIT(&options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&options, WDF_REL_TIMEOUT_IN_MS(PAD_IO_TIMEOUT_MS));
    NTSTATUS status = WdfIoTargetSendIoctlSynchronously(Ctx->Spi, NULL, IOCTL_SPB_FULL_DUPLEX,
                                                        &input, NULL, &options, &count);
    BOOLEAN valid = NT_SUCCESS(status) && count == sizeof(tx) + sizeof(rx) && VitaPadDecode(rx, raw);
    if (InitialRead || (valid && !Ctx->SpiFrameValid)) {
        PadSpiTrace(Device, status, count, rx);
    }
    if (!valid) {
        ++Ctx->SpiErrors;
        return NT_SUCCESS(status) ? STATUS_DEVICE_PROTOCOL_ERROR : status;
    }
    ++Ctx->SpiFrames;
    RtlCopyMemory(Ctx->LastRaw, raw, sizeof(raw));
    if (Ctx->CalState == VITAPAD_CALST_RANGE) {
        for (ULONG i = 0; i < VITA_PAD_AXES; ++i) {
            Ctx->RangeMin[i] = min(Ctx->RangeMin[i], raw[i]);
            Ctx->RangeMax[i] = max(Ctx->RangeMax[i], raw[i]);
        }
    }
    if (!Ctx->SpiFrameValid) {
        Ctx->SpiFrameValid = TRUE;
        if (!InitialRead) {
            PadStatus(Device, L"VitaPadSpiRead", STATUS_SUCCESS);
        }
    }
    VitaPadScale(&Ctx->Calibration, raw, Axes);
    if (!Ctx->CenterChecked && Ctx->Calibration.frames >= VITA_PAD_CALIBRATION_FRAMES) {
        Ctx->CenterChecked = TRUE;
        if (Ctx->CalState == VITAPAD_CALST_CENTER) {
            PadSaveCenter(Device, Ctx);
        } else {
            PadReconcileCenter(Device, Ctx);
        }
    }
    return STATUS_SUCCESS;
}

static VOID PadSubmit(PAD_CONTEXT *Ctx, uint32_t Controls, const int16_t Axes[VITA_PAD_AXES])
{
    UCHAR report[VITA_PAD_XBOX_REPORT_BYTES];
    HID_XFER_PACKET packet = {0};
    ULONG length;

    if (Ctx->Vhf == NULL || !Ctx->Started) {
        return;
    }
    if (Ctx->Mode == VITA_PAD_MODE_XBOX) {
        VitaPadXboxReport(report, Controls, Axes);
        length = VITA_PAD_XBOX_REPORT_BYTES;
        packet.reportId = 0;
    } else {
        VitaPadReport(report, Controls, Axes);
        length = VITA_PAD_REPORT_BYTES;
        packet.reportId = VITA_PAD_REPORT_ID;
    }
    if (Ctx->HaveReport && Ctx->LastReportLength == length &&
        RtlCompareMemory(report, Ctx->LastReport, length) == length) {
        return;
    }

    packet.reportBuffer = report;
    packet.reportBufferLen = length;
    if (NT_SUCCESS(VhfReadReportSubmit(Ctx->Vhf, &packet))) {
        RtlCopyMemory(Ctx->LastReport, report, length);
        Ctx->LastReportLength = length;
        Ctx->HaveReport = TRUE;
        if (Ctx->Mode == VITA_PAD_MODE_XBOX) {
            WdfSpinLockAcquire(Ctx->ReportLock);
            RtlCopyMemory(Ctx->Snapshot, report, VITA_PAD_XBOX_REPORT_BYTES);
            WdfSpinLockRelease(Ctx->ReportLock);
        }
    }
}

// Completes every waiting IOCTL_VITAPAD_WAIT_EVENT with Event, so each
// program that waits gets it. With none waiting, the event is dropped.
static VOID PadSignal(PAD_CONTEXT *Ctx, ULONG Event)
{
    WDFREQUEST request;
    PVOID buffer;

    while (NT_SUCCESS(WdfIoQueueRetrieveNextRequest(Ctx->EventQueue, &request))) {
        if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(request, sizeof(ULONG), &buffer, NULL))) {
            *(ULONG *)buffer = Event;
            WdfRequestCompleteWithInformation(request, STATUS_SUCCESS, sizeof(ULONG));
        } else {
            WdfRequestComplete(request, STATUS_BUFFER_TOO_SMALL);
        }
    }
}

// Menu + Select + Start held for two seconds: delete the virtual device and
// make one for the other mode. The new mode is saved as VitaPadMode, so it
// also applies after a restart. The deletion completes in the background
// (VhfDelete without waiting, as this runs from the poll timer); PadEnsureVhf
// creates the new device once it has.
static VOID PadSwitchMode(WDFDEVICE Device, PAD_CONTEXT *Ctx, ULONGLONG Now)
{
    const UCHAR pins[VITA_PAD_GPIO_BYTES] = {0xff, 0xff, 0xff};
    const int16_t axes[VITA_PAD_AXES] = {0};
    ULONG switches = 0;
    UNICODE_STRING switchesName = RTL_CONSTANT_STRING(L"VitaPadModeSwitches");
    WDFKEY key;

    if (Ctx->Vhf == NULL || Ctx->VhfDeleting) {
        return;
    }
    // Leave the old device released and centred while it goes away, and
    // stop the motor: nothing will tell it to stop once the device is gone.
    // A write the old device still delivers is ignored until the new one
    // exists (PadEnsureVhf).
    PadSubmit(Ctx, VitaPadControls(pins), axes);
    PadMotorOff(Ctx, FALSE);
    InterlockedExchange(&Ctx->VhfDeleting, 1);
    Ctx->DeleteSince = Now;
    VhfDelete(Ctx->Vhf, FALSE);
    Ctx->Vhf = NULL;
    Ctx->Started = FALSE;
    Ctx->Mode = Ctx->Mode == VITA_PAD_MODE_XBOX ? VITA_PAD_MODE_HID : VITA_PAD_MODE_XBOX;
    Ctx->CreateFailures = 0;
    Ctx->NextCreate = 0;
    PadWriteULong(Device, L"VitaPadMode", Ctx->Mode);
    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE,
                                            KEY_QUERY_VALUE | KEY_SET_VALUE,
                                            WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        if (!NT_SUCCESS(WdfRegistryQueryULong(key, &switchesName, &switches))) {
            switches = 0;
        }
        WdfRegistryAssignULong(key, &switchesName, switches + 1);
        WdfRegistryClose(key);
    }
}

// Creates the virtual device after a switch, once the old one is gone. If
// the Xbox device cannot be created, falls back to the HID gamepad.
static VOID PadEnsureVhf(WDFDEVICE Device, PAD_CONTEXT *Ctx, ULONGLONG Now)
{
    if (Ctx->Vhf != NULL || Now < Ctx->NextCreate) {
        return;
    }
    if (Ctx->VhfDeleting && Now - Ctx->DeleteSince < PAD_DELETE_WAIT_MS) {
        return;
    }
    InterlockedExchange(&Ctx->VhfDeleting, 0);
    if (NT_SUCCESS(PadCreateVhf(Device, Ctx, TRUE))) {
        ULONG floor = PadReadFloor(Device);
        Ctx->CreateFailures = 0;
        WdfSpinLockAcquire(Ctx->ReportLock);
        Ctx->RumbleFloor = floor;
        WdfSpinLockRelease(Ctx->ReportLock);
        PadMotorOff(Ctx, TRUE);
        return;
    }
    Ctx->NextCreate = Now + PAD_CREATE_RETRY_MS;
    if (++Ctx->CreateFailures >= PAD_CREATE_ATTEMPTS && Ctx->Mode != VITA_PAD_MODE_HID) {
        Ctx->Mode = VITA_PAD_MODE_HID;
        Ctx->CreateFailures = 0;
        PadWriteULong(Device, L"VitaPadMode", Ctx->Mode);
    }
}

VOID PadPoll(WDFTIMER Timer)
{
    WDFDEVICE device = WdfTimerGetParentObject(Timer);
    PAD_CONTEXT *ctx = PadGetContext(device);
    UCHAR pins[VITA_PAD_GPIO_BYTES] = {0xff, 0xff, 0xff};
    int16_t axes[VITA_PAD_AXES] = {0};
    ULONGLONG now = PadNowMs();
    uint32_t controls;

    WdfWaitLockAcquire(ctx->Lock, NULL);
    if (ctx->Running && VitaDisplayIsOn(&ctx->Display)) {
        PadEnsureVhf(device, ctx, now);
        // One failed read must not release the buttons or centre the
        // sticks: repeat the last good state until the failure has lasted.
        if (NT_SUCCESS(PadReadPins(ctx->Gpio, pins))) {
            RtlCopyMemory(ctx->LastPins, pins, sizeof(pins));
            ctx->PinFailures = 0;
        } else if (ctx->PinFailures < PAD_HOLD_POLLS) {
            ++ctx->PinFailures;
            RtlCopyMemory(pins, ctx->LastPins, sizeof(pins));
        }
        if (NT_SUCCESS(PadReadAxes(device, ctx, axes, FALSE))) {
            RtlCopyMemory(ctx->LastAxes, axes, sizeof(axes));
            ctx->AxisFailures = 0;
        } else if (ctx->AxisFailures < PAD_HOLD_POLLS) {
            ++ctx->AxisFailures;
            RtlCopyMemory(axes, ctx->LastAxes, sizeof(axes));
        }
        controls = VitaPadControls(pins);
        ctx->LastControls = controls;
        if (VitaPadChordStep(&ctx->Chord, controls, now)) {
            PadSwitchMode(device, ctx, now);
            PadSignal(ctx, VITAPAD_EVENT_MODE);
        } else {
            uint32_t out = controls;
            uint32_t event = 0;
            if (!(ctx->Flags & VITAPAD_FLAG_MENU_PASSTHROUGH)) {
                out = VitaPadMenuStep(&ctx->Menu, controls, now, &event);
            }
            if (event != 0) {
                PadSignal(ctx, event);
            }
            if (ctx->Flags & VITAPAD_FLAG_SWAP_AB) {
                out = VitaPadSwapAB(out);
            }
            // While the panel is open (and still polling), games get a
            // released, centred pad.
            if ((ctx->Flags & VITAPAD_FLAG_SUPPRESS) &&
                now - ctx->StateReadAt < VITAPAD_SUPPRESS_TIMEOUT_MS) {
                out = 0;
                RtlZeroMemory(axes, sizeof(axes));
            }
            RtlCopyMemory(ctx->LastOutAxes, axes, sizeof(axes));
            PadSubmit(ctx, out, axes);
        }
        PadRecordRumble(device, ctx, now);
        WdfTimerStart(Timer, WDF_REL_TIMEOUT_IN_MS(PAD_POLL_MS));
    }
    WdfWaitLockRelease(ctx->Lock);
}

static VOID PadGetState(PAD_CONTEXT *Ctx, struct vitapad_state *State)
{
    RtlZeroMemory(State, sizeof(*State));
    State->size = sizeof(*State);
    State->version = VITAPAD_CTL_VERSION;
    State->driver_version = PAD_DRIVER_VERSION;
    State->mode = Ctx->Mode;
    State->mode_active = (Ctx->Vhf != NULL && Ctx->Started) ? Ctx->Mode : 0xffffffff;
    State->controls = Ctx->LastControls;
    RtlCopyMemory(State->raw, Ctx->LastRaw, sizeof(State->raw));
    RtlCopyMemory(State->axes, Ctx->LastAxes, sizeof(State->axes));
    RtlCopyMemory(State->center, Ctx->Calibration.center, sizeof(State->center));
    for (ULONG i = 0; i < VITA_PAD_AXES; ++i) {
        // The range being recorded while that step runs, else the one in use.
        if (Ctx->CalState == VITAPAD_CALST_RANGE) {
            State->min[i] = Ctx->RangeMin[i];
            State->max[i] = Ctx->RangeMax[i];
        } else {
            State->min[i] = Ctx->Calibration.min[i] ? Ctx->Calibration.min[i] : 2500;
            State->max[i] = Ctx->Calibration.max[i] ? Ctx->Calibration.max[i] : 25000;
        }
    }
    for (ULONG i = 0; i < 2; ++i) {
        State->deadzone[i] = Ctx->Calibration.deadzone_set ? Ctx->Calibration.deadzone[i]
                                                           : VITA_PAD_DEADZONE_DEFAULT;
    }
    State->flags = Ctx->Flags;
    State->cal_state = Ctx->CalState;
    State->cal_result = Ctx->CalResult;
    State->spi_frames = Ctx->SpiFrames;
    State->spi_errors = Ctx->SpiErrors;
    State->leds = Ctx->Leds;
}

static NTSTATUS PadSetConfig(WDFDEVICE Device, PAD_CONTEXT *Ctx, const struct vitapad_config *Config)
{
    if (Config->size != sizeof(*Config) || (Config->mask & ~(VITAPAD_CFG_MODE | VITAPAD_CFG_DEADZONE |
                                                             VITAPAD_CFG_FLAGS)) != 0) {
        return STATUS_INVALID_PARAMETER;
    }
    if ((Config->mask & VITAPAD_CFG_MODE) && Config->mode > VITA_PAD_MODE_XBOX) {
        return STATUS_INVALID_PARAMETER;
    }
    if ((Config->mask & VITAPAD_CFG_DEADZONE) &&
        (Config->deadzone[0] > VITA_PAD_DEADZONE_MAX || Config->deadzone[1] > VITA_PAD_DEADZONE_MAX)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Config->mask & VITAPAD_CFG_DEADZONE) {
        Ctx->Calibration.deadzone[0] = Config->deadzone[0];
        Ctx->Calibration.deadzone[1] = Config->deadzone[1];
        Ctx->Calibration.deadzone_set = true;
        PadWriteULong(Device, L"VitaPadDeadzone",
                      (ULONG)Config->deadzone[0] | ((ULONG)Config->deadzone[1] << 16));
    }
    if (Config->mask & VITAPAD_CFG_FLAGS) {
        ULONG saved = Config->flags & (VITAPAD_FLAG_SWAP_AB | VITAPAD_FLAG_MENU_PASSTHROUGH);
        if (saved != (Ctx->Flags & ~VITAPAD_FLAG_SUPPRESS)) {
            PadWriteULong(Device, L"VitaPadFlags", saved);
        }
        Ctx->Flags = Config->flags & (VITAPAD_FLAG_SWAP_AB | VITAPAD_FLAG_MENU_PASSTHROUGH |
                                      VITAPAD_FLAG_SUPPRESS);
        if (Ctx->Flags & VITAPAD_FLAG_SUPPRESS) {
            Ctx->StateReadAt = PadNowMs();
        }
    }
    // Last, as it swaps the virtual device (through the same path as the
    // chord, which also stops the motor).
    if ((Config->mask & VITAPAD_CFG_MODE) && Config->mode != Ctx->Mode) {
        if (Ctx->Vhf == NULL || Ctx->VhfDeleting) {
            return STATUS_DEVICE_BUSY;
        }
        PadSwitchMode(Device, Ctx, PadNowMs());
        PadSignal(Ctx, VITAPAD_EVENT_MODE);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS PadCalibrate(WDFDEVICE Device, PAD_CONTEXT *Ctx, ULONG Step)
{
    switch (Step) {
    case VITAPAD_CAL_CENTER:
        if (!Ctx->Running || !Ctx->SpiFrameValid) {
            return STATUS_DEVICE_NOT_READY;
        }
        // Learn again from the next frames; PadReadAxes saves the result.
        RtlZeroMemory(Ctx->Calibration.sum, sizeof(Ctx->Calibration.sum));
        Ctx->Calibration.frames = 0;
        Ctx->CenterChecked = FALSE;
        Ctx->CalState = VITAPAD_CALST_CENTER;
        Ctx->CalResult = STATUS_PENDING;
        return STATUS_SUCCESS;
    case VITAPAD_CAL_RANGE_BEGIN:
        if (!Ctx->Running || !Ctx->SpiFrameValid || Ctx->CalState == VITAPAD_CALST_CENTER) {
            return STATUS_DEVICE_NOT_READY;
        }
        for (ULONG i = 0; i < VITA_PAD_AXES; ++i) {
            Ctx->RangeMin[i] = Ctx->Calibration.center[i];
            Ctx->RangeMax[i] = Ctx->Calibration.center[i];
        }
        Ctx->CalState = VITAPAD_CALST_RANGE;
        Ctx->CalResult = STATUS_PENDING;
        return STATUS_SUCCESS;
    case VITAPAD_CAL_RANGE_END: {
        uint16_t range[2 * VITA_PAD_AXES];
        if (Ctx->CalState != VITAPAD_CALST_RANGE) {
            return STATUS_INVALID_DEVICE_STATE;
        }
        Ctx->CalState = VITAPAD_CALST_IDLE;
        if (!VitaPadRangePlausible(Ctx->Calibration.center, Ctx->RangeMin, Ctx->RangeMax)) {
            Ctx->CalResult = STATUS_DATA_ERROR;
            return STATUS_DATA_ERROR;
        }
        RtlCopyMemory(Ctx->Calibration.min, Ctx->RangeMin, sizeof(Ctx->Calibration.min));
        RtlCopyMemory(Ctx->Calibration.max, Ctx->RangeMax, sizeof(Ctx->Calibration.max));
        RtlCopyMemory(range, Ctx->RangeMin, sizeof(Ctx->RangeMin));
        RtlCopyMemory(range + VITA_PAD_AXES, Ctx->RangeMax, sizeof(Ctx->RangeMax));
        PadSaveBinary(Device, L"VitaPadRange", sizeof(range), range);
        // The range belongs to the centre it was recorded around.
        PadSaveBinary(Device, L"VitaPadCenter", sizeof(Ctx->Calibration.center),
                      Ctx->Calibration.center);
        Ctx->CalResult = STATUS_SUCCESS;
        return STATUS_SUCCESS;
    }
    case VITAPAD_CAL_RANGE_CANCEL:
        if (Ctx->CalState == VITAPAD_CALST_RANGE) {
            Ctx->CalState = VITAPAD_CALST_IDLE;
            Ctx->CalResult = STATUS_CANCELLED;
        }
        return STATUS_SUCCESS;
    case VITAPAD_CAL_RESET:
        RtlZeroMemory(Ctx->Calibration.min, sizeof(Ctx->Calibration.min));
        RtlZeroMemory(Ctx->Calibration.max, sizeof(Ctx->Calibration.max));
        Ctx->Calibration.deadzone_set = false;
        PadSaveBinary(Device, L"VitaPadRange", 0, NULL);
        PadSaveBinary(Device, L"VitaPadDeadzone", 0, NULL);
        PadSaveBinary(Device, L"VitaPadCenterCandidate", 0, NULL);
        // Learn the centre again now; the start-time check then keeps it.
        PadSaveBinary(Device, L"VitaPadCenter", 0, NULL);
        RtlZeroMemory(Ctx->Calibration.sum, sizeof(Ctx->Calibration.sum));
        Ctx->Calibration.frames = 0;
        Ctx->CenterChecked = FALSE;
        Ctx->CalState = VITAPAD_CALST_IDLE;
        Ctx->CalResult = STATUS_SUCCESS;
        return STATUS_SUCCESS;
    default:
        return STATUS_INVALID_PARAMETER;
    }
}

// The control panel's requests (vitapadctl.h). The queue runs at passive
// level, so the work is done under Lock like the poll.
VOID PadIoControl(WDFQUEUE Queue, WDFREQUEST Request, size_t OutputBufferLength,
                  size_t InputBufferLength, ULONG IoControlCode)
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PAD_CONTEXT *ctx = PadGetContext(device);
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR information = 0;
    PVOID in = NULL;
    PVOID out = NULL;
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    if (IoControlCode == IOCTL_VITAPAD_WAIT_EVENT) {
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(ULONG), &out, NULL);
        if (NT_SUCCESS(status)) {
            ULONG waiting = 0;
            WdfIoQueueGetState(ctx->EventQueue, &waiting, NULL);
            status = waiting >= PAD_EVENT_WAITERS ? STATUS_TOO_MANY_COMMANDS
                                                  : WdfRequestForwardToIoQueue(Request, ctx->EventQueue);
            if (NT_SUCCESS(status)) {
                return;
            }
        }
        WdfRequestComplete(Request, status);
        return;
    }

    WdfWaitLockAcquire(ctx->Lock, NULL);
    switch (IoControlCode) {
    case IOCTL_VITAPAD_GET_STATE:
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(struct vitapad_state), &out, NULL);
        if (NT_SUCCESS(status)) {
            PadGetState(ctx, out);
            ctx->StateReadAt = PadNowMs();
            information = sizeof(struct vitapad_state);
        }
        break;
    case IOCTL_VITAPAD_SET_LEDS:
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(struct vitapad_leds), &in, NULL);
        if (NT_SUCCESS(status)) {
            struct vitapad_leds leds = *(struct vitapad_leds *)in;
            RtlZeroMemory(leds.reserved, sizeof(leds.reserved));
            if (!VitaPadLedValid(&leds)) {
                status = STATUS_INVALID_PARAMETER;
                break;
            }
            ctx->Leds = leds;
            // The next poll sends it; a new sequence number tells the MCU.
            VitaPadLedFrame(ctx->Request, &ctx->Leds, ++ctx->LedSequence);
            PadSaveBinary(device, L"VitaPadLeds", sizeof(leds), &leds);
        }
        break;
    case IOCTL_VITAPAD_SET_CONFIG:
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(struct vitapad_config), &in, NULL);
        if (NT_SUCCESS(status)) {
            status = PadSetConfig(device, ctx, in);
        }
        break;
    case IOCTL_VITAPAD_CALIBRATE:
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(ULONG), &in, NULL);
        if (NT_SUCCESS(status)) {
            status = PadCalibrate(device, ctx, *(ULONG *)in);
        }
        break;
    default:
        break;
    }
    WdfWaitLockRelease(ctx->Lock);
    WdfRequestCompleteWithInformation(Request, status, information);
}

NTSTATUS PadStart(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Previous)
{
    PAD_CONTEXT *ctx = PadGetContext(Device);
    UCHAR pins[VITA_PAD_GPIO_BYTES];
    int16_t axes[VITA_PAD_AXES] = {0};
    NTSTATUS status;
    UNREFERENCED_PARAMETER(Previous);

    if (ctx->Vhf != NULL && !ctx->Started) {
        status = VhfStart(ctx->Vhf);
        PadStatus(Device, L"VitaPadVhfStart", status);
        if (!NT_SUCCESS(status)) {
            return status;
        }
        ctx->Started = TRUE;
    }

    PadStatus(Device, L"VitaPadGpioRead", PadReadPins(ctx->Gpio, pins));
    // Give the SPI target another chance after a return to D0.
    if (ctx->Spi == NULL) {
        status = PadOpenTarget(Device, ctx->SpiConnection, GENERIC_READ | GENERIC_WRITE, &ctx->Spi);
        PadStatus(Device, L"VitaPadSpiOpen", status);
    }
    ctx->SpiFrameValid = FALSE;
    PadStatus(Device, L"VitaPadSpiRead", PadReadAxes(Device, ctx, axes, TRUE));

    WdfWaitLockAcquire(ctx->Lock, NULL);
    ctx->HaveReport = FALSE;
    // Nothing is held over from before the stop: start released and centred.
    RtlFillMemory(ctx->LastPins, sizeof(ctx->LastPins), 0xff);
    RtlZeroMemory(ctx->LastAxes, sizeof(ctx->LastAxes));
    ctx->PinFailures = 0;
    ctx->AxisFailures = 0;
    // A chord held across the start must be released before it counts.
    RtlZeroMemory(&ctx->Chord, sizeof(ctx->Chord));
    RtlZeroMemory(&ctx->Menu, sizeof(ctx->Menu));
    PadMotorOff(ctx, TRUE);
    ctx->Running = TRUE;
    // DisplayGate: with the display off the timer waits for it to come on.
    if (VitaDisplayIsOn(&ctx->Display)) {
        WdfTimerStart(ctx->Timer, WDF_REL_TIMEOUT_IN_MS(PAD_POLL_MS));
    }
    WdfWaitLockRelease(ctx->Lock);
    return STATUS_SUCCESS;
}

// DisplayGate (VitaDisplayGate.h). Off: every control released and the
// sticks centred, the motor stopped (rumble still allowed), the 10 ms
// GPIO/SPI poll stopped. The stick LEDs are left as they are. On: the
// state PadStart begins with (a fresh SPI frame, nothing held, no chord
// half-done), then the poll. PASSIVE_LEVEL, no lock held.
static VOID PadDisplayChanged(PVOID Context, BOOLEAN DisplayOn)
{
    PAD_CONTEXT *ctx = Context;
    const UCHAR pins[VITA_PAD_GPIO_BYTES] = {0xff, 0xff, 0xff};
    const int16_t axes[VITA_PAD_AXES] = {0};

    WdfWaitLockAcquire(ctx->Lock, NULL);
    if (ctx->Running) {
        if (!DisplayOn) {
            PadSubmit(ctx, VitaPadControls(pins), axes);
            PadMotorOff(ctx, TRUE);
        } else {
            ctx->SpiFrameValid = FALSE;
            ctx->HaveReport = FALSE;
            RtlFillMemory(ctx->LastPins, sizeof(ctx->LastPins), 0xff);
            RtlZeroMemory(ctx->LastAxes, sizeof(ctx->LastAxes));
            ctx->PinFailures = 0;
            ctx->AxisFailures = 0;
            RtlZeroMemory(&ctx->Chord, sizeof(ctx->Chord));
            RtlZeroMemory(&ctx->Menu, sizeof(ctx->Menu));
            WdfTimerStart(ctx->Timer, WDF_REL_TIMEOUT_IN_MS(PAD_POLL_MS));
        }
    }
    WdfWaitLockRelease(ctx->Lock);
    if (!DisplayOn) {
        WdfTimerStop(ctx->Timer, TRUE);
    }
}

NTSTATUS PadStop(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target)
{
    PAD_CONTEXT *ctx = PadGetContext(Device);
    const UCHAR pins[VITA_PAD_GPIO_BYTES] = {0xff, 0xff, 0xff};
    const int16_t axes[VITA_PAD_AXES] = {0};
    UNREFERENCED_PARAMETER(Target);

    WdfWaitLockAcquire(ctx->Lock, NULL);
    ctx->Running = FALSE;
    PadSubmit(ctx, VitaPadControls(pins), axes);
    PadMotorOff(ctx, FALSE);
    // Stick LEDs off for sleep and shutdown, as the Linux driver does; the
    // next start sends the saved state again (PadLoadSettings).
    if (ctx->Leds.enabled && ctx->Spi != NULL) {
        struct vitapad_leds off = ctx->Leds;
        int16_t ignored[VITA_PAD_AXES];
        off.enabled = 0;
        VitaPadLedFrame(ctx->Request, &off, ++ctx->LedSequence);
        PadReadAxes(Device, ctx, ignored, FALSE);
        VitaPadLedFrame(ctx->Request, &ctx->Leds, ++ctx->LedSequence);
    }
    WdfWaitLockRelease(ctx->Lock);
    WdfTimerStop(ctx->Timer, TRUE);
    return STATUS_SUCCESS;
}

VOID PadCleanup(WDFOBJECT Object)
{
    PAD_CONTEXT *ctx = PadGetContext((WDFDEVICE)Object);
    if (ctx->Vhf != NULL) {
        VhfDelete(ctx->Vhf, TRUE);
    }
}

NTSTATUS PadAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_TIMER_CONFIG timer;
    WDFDEVICE device;
    UNREFERENCED_PARAMETER(Driver);

    WdfDeviceInitSetCharacteristics(DeviceInit, FILE_DEVICE_SECURE_OPEN, TRUE);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = PadPrepare;
    pnp.EvtDeviceReleaseHardware = PadRelease;
    pnp.EvtDeviceD0Entry = PadStart;
    pnp.EvtDeviceD0Exit = PadStop;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, PAD_CONTEXT);
    attributes.EvtCleanupCallback = PadCleanup;
    NTSTATUS status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    PAD_CONTEXT *ctx = PadGetContext(device);
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfWaitLockCreate(&attributes, &ctx->Lock);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = WdfSpinLockCreate(&attributes, &ctx->ReportLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    // The control panel's interface: a parallel queue for its requests and
    // a manual one where IOCTL_VITAPAD_WAIT_EVENT waits.
    WDF_IO_QUEUE_CONFIG queueConfig;
    WDF_OBJECT_ATTRIBUTES queueAttributes;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig, WdfIoQueueDispatchParallel);
    queueConfig.EvtIoDeviceControl = PadIoControl;
    queueConfig.PowerManaged = WdfFalse;
    WDF_OBJECT_ATTRIBUTES_INIT(&queueAttributes);
    queueAttributes.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfIoQueueCreate(device, &queueConfig, &queueAttributes, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    WDF_IO_QUEUE_CONFIG_INIT(&queueConfig, WdfIoQueueDispatchManual);
    queueConfig.PowerManaged = WdfFalse;
    status = WdfIoQueueCreate(device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES, &ctx->EventQueue);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = WdfDeviceCreateDeviceInterface(device, &PadControlInterface, NULL);
    PadStatus(device, L"VitaPadControlInterface", status);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    RtlCopyMemory(ctx->Request, vita_pad_request, sizeof(ctx->Request));
    VitaPadLedDefault(&ctx->Leds);

    WDF_TIMER_CONFIG_INIT(&timer, PadPoll);
    timer.AutomaticSerialization = FALSE;
    attributes.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfTimerCreate(&timer, &attributes, &ctx->Timer);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    // 0 the HID gamepad, 1 an Xbox controller.
    ctx->Mode = PadReadMode(device);
    status = PadCreateVhf(device, ctx, FALSE);
    if (!NT_SUCCESS(status) && ctx->Mode != VITA_PAD_MODE_HID) {
        // Keep the pad usable: fall back to the HID gamepad for this start.
        PadWriteULong(device, L"VitaPadXboxCreate", (ULONG)status);
        ctx->Mode = VITA_PAD_MODE_HID;
        status = PadCreateVhf(device, ctx, FALSE);
    }
    return status;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, PadAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}
