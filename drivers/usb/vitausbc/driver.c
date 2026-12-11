// SPDX-License-Identifier: BSD-2-Clause-Patent

#include <ntifs.h>

#include "../../include/VitaUsbPort.h"

#define POLL_INTERVAL_MS 250
// Each poll is a firmware call that runs several I2C transfers, so poll
// only as fast as the port's state needs.
#define POLL_IDLE_MS 500        // nothing attached: the firmware is looking for a device
#define POLL_CHARGING_MS 1000   // a charger is attached
#define POLL_ABSENT_MS 2000     // the firmware has no port to report
#define USB_PORT_LOCK_TAG 'CPuV'

typedef struct {
    PDEVICE_OBJECT LowerDevice;
    PDEVICE_OBJECT Physical;
    IO_REMOVE_LOCK RemoveLock;
    HANDLE Worker;
    KEVENT Stop;
    KEVENT Wake;
    KEVENT Tick;        // set by the high-resolution timer while polling fast
    volatile LONG Awake;
} USB_PORT_CONTEXT;

DRIVER_INITIALIZE DriverEntry;
static DRIVER_ADD_DEVICE AddUsbPort;
static DRIVER_DISPATCH DispatchPnp;
static DRIVER_DISPATCH DispatchPower;
static DRIVER_DISPATCH RejectRequest;
static DRIVER_UNLOAD UnloadDriver;
static KSTART_ROUTINE PollUsbPort;
static IO_COMPLETION_ROUTINE CompleteStart;
static IO_COMPLETION_ROUTINE CompletePower;
static IO_COMPLETION_ROUTINE CompleteWake;

static GUID PortGuid = VITA_USB_PORT_VARIABLE_GUID;
C_ASSERT(sizeof(VITA_USB_PORT_STATUS) == 20);
C_ASSERT(sizeof(VITA_USB_PD_STATUS) == 56);
C_ASSERT(FIELD_OFFSET(VITA_USB_PD_STATUS, PdState) == sizeof(VITA_USB_PORT_STATUS));

static EXT_CALLBACK FastTick;

static NTSTATUS ReadUsbPort(PCWSTR variable, VITA_USB_PORT_STATUS *sample)
{
    UNICODE_STRING name;
    ULONG size = sizeof(*sample);
    NTSTATUS status;

    RtlInitUnicodeString(&name, variable);
    status = ExGetFirmwareEnvironmentVariable(&name, &PortGuid, sample, &size, NULL);
    if (NT_SUCCESS(status) &&
        (size != sizeof(*sample) || sample->Version != VITA_USB_PORT_VERSION)) {
        return STATUS_REVISION_MISMATCH;
    }
    return status;
}

// The port's status with its Power Delivery part. Reading this name is
// what lets the firmware run Power Delivery, because it tells the firmware
// that this driver polls fast enough. Firmware without it answers "not
// found"; the caller then stays on the first name.
static NTSTATUS ReadUsbPd(VITA_USB_PD_STATUS *sample)
{
    UNICODE_STRING name;
    ULONG size = sizeof(*sample);
    NTSTATUS status;

    RtlInitUnicodeString(&name, VITA_USB_PD_VARIABLE_NAME);
    status = ExGetFirmwareEnvironmentVariable(&name, &PortGuid, sample, &size, NULL);
    if (NT_SUCCESS(status) &&
        (size != sizeof(*sample) || sample->Version != VITA_USB_PD_VERSION)) {
        return STATUS_REVISION_MISMATCH;
    }
    return status;
}

// The latest status in the device's registry key, where it can be read
// from the card on another machine: VitaUsbPd (the VITA_USB_PD_STATUS
// words) and VitaUsbPdStatus.
static void SaveUsbPd(USB_PORT_CONTEXT *port, const VITA_USB_PD_STATUS *sample, NTSTATUS status)
{
    UNICODE_STRING dataName = RTL_CONSTANT_STRING(L"VitaUsbPd");
    UNICODE_STRING statusName = RTL_CONSTANT_STRING(L"VitaUsbPdStatus");
    ULONG value = (ULONG)status;
    HANDLE key;

    if (port->Physical == NULL ||
        !NT_SUCCESS(IoOpenDeviceRegistryKey(port->Physical, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE, &key))) {
        return;
    }
    ZwSetValueKey(key, &dataName, 0, REG_BINARY, (PVOID)sample, sizeof(*sample));
    ZwSetValueKey(key, &statusName, 0, REG_DWORD, &value, sizeof(value));
    ZwClose(key);
}

static void StopSourcing(void)
{
    VITA_USB_PORT_STATUS sample = {0};
    NTSTATUS status = ReadUsbPort(VITA_USB_PORT_STOP_NAME, &sample);
    if (NT_SUCCESS(status) && sample.State != VITA_USB_PORT_UNAVAILABLE &&
        sample.Reason != VITA_USB_PORT_STOPPED) {
        status = STATUS_DEVICE_POWER_FAILURE;
    }
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL, "vitausbc: stop status=%08lx\n", (ULONG)status);
    }
}

static void LogUsbPort(PDEVICE_OBJECT device, const VITA_USB_PD_STATUS *sample, NTSTATUS status)
{
    PIO_ERROR_LOG_PACKET packet;

    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL,
              "vitausbc: status=%08lx state=%lu reason=%lu boot-cc=%lu watchdog-refreshes=%lu "
              "pd=%lu %lu mV %lu mA flags=%lx hard-resets=%lu\n",
              (ULONG)status, sample->State, sample->Reason, sample->BootCc, sample->Refreshes,
              sample->PdState, sample->Millivolts, sample->Milliamps, sample->Flags, sample->HardResets);

    packet = IoAllocateErrorLogEntry(device, sizeof(*packet) - sizeof(ULONG) + sizeof(*sample));
    if (packet != NULL) {
        // The System event log retains the firmware status even during OOBE.
        packet->ErrorCode = STATUS_SUCCESS;
        packet->UniqueErrorValue = 1;
        packet->FinalStatus = status;
        packet->DumpDataSize = sizeof(*sample);
        RtlCopyMemory(packet->DumpData, sample, sizeof(*sample));
        IoWriteErrorLogEntry(packet);
    }
}

// With nothing attached the firmware alternates between offering and looking
// (SINK and WAIT_RD) about once a second, whatever the reason it carries (OK,
// or STOPPED after this driver restarted). That is one state to a reader:
// 0.3.1.0 logged and saved every flip, an event a second for ever. A change
// of the reason is still reported by the caller.
static BOOLEAN SameState(const VITA_USB_PD_STATUS *a, const VITA_USB_PD_STATUS *b)
{
    BOOLEAN idleA = a->State == VITA_USB_PORT_SINK || a->State == VITA_USB_PORT_WAIT_RD;
    BOOLEAN idleB = b->State == VITA_USB_PORT_SINK || b->State == VITA_USB_PORT_WAIT_RD;
    return a->State == b->State || (idleA && idleB);
}

// Qualifying, verifying and sourcing VBUS keep the fast rate: the firmware
// advances and checks those states only when it is polled.
static LONG PollIntervalMs(NTSTATUS status, const VITA_USB_PD_STATUS *sample)
{
    if (!NT_SUCCESS(status) || sample->State == VITA_USB_PORT_UNAVAILABLE) {
        return POLL_ABSENT_MS;
    }
    // A Power Delivery source expects an answer within 30 ms.
    if (sample->State == VITA_USB_PORT_PD_WAIT || sample->State == VITA_USB_PORT_PD_SINK) {
        return VITA_USB_PD_POLL_MS;
    }
    // A DisplayPort adapter this end supplies: its messages are read, and
    // the next one acknowledged, only when the firmware is polled.
    if ((sample->Flags & VITA_USB_PD_FLAG_DP_LIVE) != 0) {
        return VITA_USB_PD_POLL_MS;
    }
    if (sample->State == VITA_USB_PORT_SINK && sample->Reason == VITA_USB_PORT_EXTERNAL_VBUS) {
        return POLL_CHARGING_MS;
    }
    if (sample->State == VITA_USB_PORT_SINK || sample->State == VITA_USB_PORT_WAIT_RD) {
        return POLL_IDLE_MS;
    }
    return POLL_INTERVAL_MS;
}

_Use_decl_annotations_
static void FastTick(PEX_TIMER timer, PVOID context)
{
    UNREFERENCED_PARAMETER(timer);
    KeSetEvent((PKEVENT)context, IO_NO_INCREMENT, FALSE);
}

_Use_decl_annotations_
static void PollUsbPort(PVOID context)
{
    PDEVICE_OBJECT device = context;
    USB_PORT_CONTEXT *port = device->DeviceExtension;
    PVOID events[] = { &port->Stop, &port->Wake, &port->Tick };
    LARGE_INTEGER interval;
    NTSTATUS lastStatus = STATUS_UNSUCCESSFUL;
    VITA_USB_PD_STATUS last = {0};
    BOOLEAN polling = FALSE;
    BOOLEAN usePd = TRUE;       // until the firmware says it has no such name
    BOOLEAN fast = FALSE;
    ULONG fastFailures = 0;
    // The system clock ticks every 15.6 ms: a 3 ms poll needs its own
    // high-resolution timer. Without one the poll stays slow, and the
    // firmware is then read by the first name, which keeps Power Delivery off.
    PEX_TIMER timer = ExAllocateTimer(FastTick, &port->Tick, EX_TIMER_HIGH_RESOLUTION);

    if (timer == NULL) {
        usePd = FALSE;
    }
    interval.QuadPart = -POLL_INTERVAL_MS * 10000LL;
    while (KeReadStateEvent(&port->Stop) == 0) {
        BOOLEAN awake = InterlockedCompareExchange(&port->Awake, 0, 0) != 0;
        LONG wantMs = POLL_INTERVAL_MS;

        if (awake) {
            VITA_USB_PD_STATUS sample = {0};
            NTSTATUS status = usePd ? ReadUsbPd(&sample) : STATUS_VARIABLE_NOT_FOUND;

            if (usePd && status == STATUS_VARIABLE_NOT_FOUND) {
                usePd = FALSE;
            }
            if (!usePd) {
                status = ReadUsbPort(VITA_USB_PORT_VARIABLE_NAME, (VITA_USB_PORT_STATUS *)&sample);
            }
            if (!NT_SUCCESS(status) && fast && ++fastFailures <= 100) {
                // One busy firmware call must not slow the poll down in the
                // middle of a Power Delivery exchange: ask again at the next
                // tick, and report only a failure that lasts.
                wantMs = VITA_USB_PD_POLL_MS;
            } else {
                if (NT_SUCCESS(status)) {
                    fastFailures = 0;
                }
                if (!polling || status != lastStatus ||
                    !SameState(&sample, &last) || sample.Reason != last.Reason ||
                    sample.Millivolts != last.Millivolts || sample.Flags != last.Flags ||
                    sample.HardResets != last.HardResets ||
                    (sample.Refreshes > 1 && last.Refreshes <= 1)) {
                    LogUsbPort(device, &sample, status);
                    SaveUsbPd(port, &sample, status);
                }
                last = sample;
                lastStatus = status;
                wantMs = PollIntervalMs(status, &sample);
            }
            polling = TRUE;
        } else if (polling) {
            StopSourcing();
            polling = FALSE;
        }

        if (awake && wantMs == VITA_USB_PD_POLL_MS) {
            if (!fast) {
                ExSetTimer(timer, -(LONGLONG)VITA_USB_PD_POLL_MS * 10000, (LONGLONG)VITA_USB_PD_POLL_MS * 10000, NULL);
                fast = TRUE;
            }
            KeWaitForMultipleObjects(RTL_NUMBER_OF(events), events, WaitAny, Executive, KernelMode,
                                     FALSE, NULL, NULL);
        } else {
            if (fast) {
                ExCancelTimer(timer, NULL);
                KeClearEvent(&port->Tick);
                fast = FALSE;
            }
            interval.QuadPart = -(LONGLONG)wantMs * 10000LL;
            // Stop and Wake only: no timer is running.
            KeWaitForMultipleObjects(2, events, WaitAny, Executive, KernelMode,
                                     FALSE, awake ? &interval : NULL, NULL);
        }
    }
    if (timer != NULL) {
        ExDeleteTimer(timer, TRUE, TRUE, NULL);
    }
    if (polling) {
        StopSourcing();
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static NTSTATUS StartWorker(PDEVICE_OBJECT device)
{
    USB_PORT_CONTEXT *port = device->DeviceExtension;
    OBJECT_ATTRIBUTES attributes;

    if (port->Worker != NULL) {
        return STATUS_SUCCESS;
    }
    KeClearEvent(&port->Stop);
    InterlockedExchange(&port->Awake, TRUE);
    InitializeObjectAttributes(&attributes, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    return PsCreateSystemThread(&port->Worker, SYNCHRONIZE, &attributes, NULL, NULL, PollUsbPort, device);
}

static void StopWorker(USB_PORT_CONTEXT *port)
{
    if (port->Worker != NULL) {
        KeSetEvent(&port->Stop, IO_NO_INCREMENT, FALSE);
        ZwWaitForSingleObject(port->Worker, FALSE, NULL);
        ZwClose(port->Worker);
        port->Worker = NULL;
    }
}

_Use_decl_annotations_
static NTSTATUS CompleteStart(PDEVICE_OBJECT device, PIRP irp, PVOID context)
{
    UNREFERENCED_PARAMETER(device);
    UNREFERENCED_PARAMETER(irp);
    KeSetEvent((PKEVENT)context, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

_Use_decl_annotations_
static NTSTATUS CompletePower(PDEVICE_OBJECT device, PIRP irp, PVOID context)
{
    USB_PORT_CONTEXT *port = context;
    UNREFERENCED_PARAMETER(device);

    if (irp->PendingReturned) {
        IoMarkIrpPending(irp);
    }
    IoReleaseRemoveLock(&port->RemoveLock, irp);
    return STATUS_CONTINUE_COMPLETION;
}

_Use_decl_annotations_
static NTSTATUS CompleteWake(PDEVICE_OBJECT device, PIRP irp, PVOID context)
{
    USB_PORT_CONTEXT *port = context;

    if (NT_SUCCESS(irp->IoStatus.Status)) {
        InterlockedExchange(&port->Awake, TRUE);
        KeSetEvent(&port->Wake, IO_NO_INCREMENT, FALSE);
    }
    return CompletePower(device, irp, context);
}

static NTSTATUS FinishRequest(PIRP irp, NTSTATUS status)
{
    irp->IoStatus.Status = status;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return status;
}

_Use_decl_annotations_
static NTSTATUS DispatchPower(PDEVICE_OBJECT device, PIRP irp)
{
    USB_PORT_CONTEXT *port = device->DeviceExtension;
    PIO_STACK_LOCATION request = IoGetCurrentIrpStackLocation(irp);
    BOOLEAN wake = FALSE;
    NTSTATUS status = IoAcquireRemoveLock(&port->RemoveLock, irp);
    if (!NT_SUCCESS(status)) {
        return FinishRequest(irp, status);
    }

    if (request->MinorFunction == IRP_MN_SET_POWER) {
        if (request->Parameters.Power.Type == DevicePowerState) {
            wake = request->Parameters.Power.State.DeviceState == PowerDeviceD0;
        } else {
            wake = request->Parameters.Power.State.SystemState == PowerSystemWorking;
        }
        if (!wake) {
            InterlockedExchange(&port->Awake, FALSE);
            KeSetEvent(&port->Wake, IO_NO_INCREMENT, FALSE);
        }
    }
    IoCopyCurrentIrpStackLocationToNext(irp);
    IoSetCompletionRoutine(irp, wake ? CompleteWake : CompletePower, port, TRUE, TRUE, TRUE);
    return PoCallDriver(port->LowerDevice, irp);
}

_Use_decl_annotations_
static NTSTATUS DispatchPnp(PDEVICE_OBJECT device, PIRP irp)
{
    USB_PORT_CONTEXT *port = device->DeviceExtension;
    PDEVICE_OBJECT lower = port->LowerDevice;
    UCHAR minor = IoGetCurrentIrpStackLocation(irp)->MinorFunction;
    NTSTATUS status = IoAcquireRemoveLock(&port->RemoveLock, irp);

    if (!NT_SUCCESS(status)) {
        return FinishRequest(irp, status);
    }
    switch (minor) {
    case IRP_MN_START_DEVICE: {
        KEVENT started;

        KeInitializeEvent(&started, NotificationEvent, FALSE);
        IoCopyCurrentIrpStackLocationToNext(irp);
        IoSetCompletionRoutine(irp, CompleteStart, &started, TRUE, TRUE, TRUE);
        if (IoCallDriver(lower, irp) == STATUS_PENDING) {
            KeWaitForSingleObject(&started, Executive, KernelMode, FALSE, NULL);
        }
        status = irp->IoStatus.Status;
        if (NT_SUCCESS(status)) {
            status = StartWorker(device);
        }
        IoReleaseRemoveLock(&port->RemoveLock, irp);
        return FinishRequest(irp, status);
    }
    case IRP_MN_STOP_DEVICE:
    case IRP_MN_SURPRISE_REMOVAL:
        StopWorker(port);
        irp->IoStatus.Status = STATUS_SUCCESS;
        break;

    case IRP_MN_REMOVE_DEVICE:
        StopWorker(port);
        IoReleaseRemoveLockAndWait(&port->RemoveLock, irp);
        irp->IoStatus.Status = STATUS_SUCCESS;
        IoSkipCurrentIrpStackLocation(irp);
        status = IoCallDriver(lower, irp);
        IoDetachDevice(lower);
        IoDeleteDevice(device);
        return status;

    case IRP_MN_QUERY_STOP_DEVICE:
    case IRP_MN_CANCEL_STOP_DEVICE:
    case IRP_MN_QUERY_REMOVE_DEVICE:
    case IRP_MN_CANCEL_REMOVE_DEVICE:
        irp->IoStatus.Status = STATUS_SUCCESS;
        break;
    }

    IoSkipCurrentIrpStackLocation(irp);
    status = IoCallDriver(lower, irp);
    IoReleaseRemoveLock(&port->RemoveLock, irp);
    return status;
}

_Use_decl_annotations_
static NTSTATUS AddUsbPort(PDRIVER_OBJECT driver, PDEVICE_OBJECT physical)
{
    USB_PORT_CONTEXT *port;
    PDEVICE_OBJECT device;
    NTSTATUS status = IoCreateDevice(driver, sizeof(*port), NULL,
                                     FILE_DEVICE_CONTROLLER, FILE_DEVICE_SECURE_OPEN, FALSE, &device);

    if (!NT_SUCCESS(status)) {
        return status;
    }
    port = device->DeviceExtension;
    IoInitializeRemoveLock(&port->RemoveLock, USB_PORT_LOCK_TAG, 0, 0);
    KeInitializeEvent(&port->Stop, NotificationEvent, FALSE);
    KeInitializeEvent(&port->Wake, SynchronizationEvent, FALSE);
    KeInitializeEvent(&port->Tick, SynchronizationEvent, FALSE);
    port->Physical = physical;
    status = IoAttachDeviceToDeviceStackSafe(device, physical, &port->LowerDevice);
    if (!NT_SUCCESS(status)) {
        IoDeleteDevice(device);
        return status;
    }

    device->Flags |= port->LowerDevice->Flags & (DO_POWER_PAGABLE | DO_POWER_INRUSH);
    device->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS RejectRequest(PDEVICE_OBJECT device, PIRP irp)
{
    UNREFERENCED_PARAMETER(device);
    return FinishRequest(irp, STATUS_INVALID_DEVICE_REQUEST);
}

_Use_decl_annotations_
static void UnloadDriver(PDRIVER_OBJECT driver)
{
    // PnP removes all device stacks and joins their workers before unload.
    UNREFERENCED_PARAMETER(driver);
}

_Use_decl_annotations_
NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING registryPath)
{
    UNREFERENCED_PARAMETER(registryPath);
    for (ULONG major = 0; major <= IRP_MJ_MAXIMUM_FUNCTION; ++major) {
        driver->MajorFunction[major] = RejectRequest;
    }
    driver->MajorFunction[IRP_MJ_PNP] = DispatchPnp;
    driver->MajorFunction[IRP_MJ_POWER] = DispatchPower;
    driver->DriverExtension->AddDevice = AddUsbPort;
    driver->DriverUnload = UnloadDriver;
    return STATUS_SUCCESS;
}
