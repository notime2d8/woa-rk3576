// SPDX-License-Identifier: GPL-2.0-only
#include "vitarmi.h"

extern UCHAR VitaReportDescriptor[];
extern USHORT VitaReportDescriptorLength;
EVT_VHF_ASYNC_OPERATION VitaEvtVhfGetFeature;
VOID VitaReportFrame(PVITA_DEVICE_CONTEXT Ctx, const VITA_POINT *Points, ULONG Count);

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD VitaDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE VitaPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE VitaReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY VitaD0Entry;
EVT_WDF_DEVICE_D0_EXIT VitaD0Exit;
EVT_WDF_OBJECT_CONTEXT_CLEANUP VitaCleanup;
EVT_WDF_TIMER VitaPoll;
EVT_WDF_INTERRUPT_ISR VitaIsr;
static VITA_DISPLAY_CHANGED VitaDisplayChanged;

static NTSTATUS VitaStartStatus(WDFDEVICE Device, PCWSTR Stage, NTSTATUS Status)
{
    PVITA_DEVICE_CONTEXT ctx = VitaGetContext(Device);
    UNICODE_STRING stageName = RTL_CONSTANT_STRING(L"VitaTouchStage");
    UNICODE_STRING statusName = RTL_CONSTANT_STRING(L"VitaTouchStatus");
    UNICODE_STRING busName = RTL_CONSTANT_STRING(L"VitaTouchBusStatus");
    UNICODE_STRING registerName = RTL_CONSTANT_STRING(L"VitaTouchRegister");
    UNICODE_STRING attemptsName = RTL_CONSTANT_STRING(L"VitaTouchDiscoveryAttempts");
    UNICODE_STRING interruptName = RTL_CONSTANT_STRING(L"VitaTouchInterrupt");
    UNICODE_STRING interruptsName = RTL_CONSTANT_STRING(L"VitaTouchInterrupts");
    UNICODE_STRING stage;
    WDFKEY key;

    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE,
                                            KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        RtlInitUnicodeString(&stage, Stage);
        WdfRegistryAssignUnicodeString(key, &stageName, &stage);
        WdfRegistryAssignULong(key, &statusName, (ULONG)Status);
        WdfRegistryAssignULong(key, &busName, (ULONG)ctx->BusStatus);
        WdfRegistryAssignULong(key, &registerName, ctx->FailedRegister);
        WdfRegistryAssignULong(key, &attemptsName, ctx->DiscoveryAttempts);
        // 0 no interrupt from the firmware, 1 connected and used, 2 connected
        // but silent (the timer polls instead).
        WdfRegistryAssignULong(key, &interruptName,
                               ctx->Interrupt == NULL ? 0 : ctx->IntTrusted ? 1 : 2);
        WdfRegistryAssignULong(key, &interruptsName, ctx->Interrupts);
        WdfRegistryClose(key);
    }
    return Status;
}

static bool VitaSpbWrite(PVITA_DEVICE_CONTEXT Context, uint8_t Register, uint8_t Value)
{
    UCHAR buffer[] = {Register, Value};
    WDF_MEMORY_DESCRIPTOR memory;
    WDF_REQUEST_SEND_OPTIONS options;
    ULONG_PTR written = 0;

    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&memory, buffer, sizeof(buffer));
    WDF_REQUEST_SEND_OPTIONS_INIT(&options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&options, WDF_REL_TIMEOUT_IN_MS(VITA_I2C_TIMEOUT_MS));
    NTSTATUS status = WdfIoTargetSendWriteSynchronously(Context->SpbTarget, NULL, &memory,
                                                         NULL, &options, &written);
    if (!NT_SUCCESS(status) || written != sizeof(buffer)) {
        Context->BusStatus = NT_SUCCESS(status) ? STATUS_DEVICE_PROTOCOL_ERROR : status;
        Context->FailedRegister = Register == 0xff ? 0xff : (USHORT)((Context->Page << 8) | Register);
        return false;
    }
    return true;
}

static bool VitaSelectPage(PVITA_DEVICE_CONTEXT Context, uint16_t Register)
{
    USHORT page = Register >> 8;
    if (Context->Page == page) {
        return true;
    }
    if (!VitaSpbWrite(Context, 0xff, (uint8_t)page)) {
        Context->Page = 0xffff;
        return false;
    }
    Context->Page = page;
    return true;
}

static bool VitaRead(void *Context, uint16_t Register, uint8_t *Buffer, size_t Length)
{
    PVITA_DEVICE_CONTEXT ctx = Context;
    SPB_TRANSFER_LIST_AND_ENTRIES(2) sequence;
    WDF_MEMORY_DESCRIPTOR input;
    WDF_REQUEST_SEND_OPTIONS options;
    UCHAR address = (UCHAR)Register;
    ULONG_PTR transferred = 0;

    if (address == 0xff || !VitaSelectPage(ctx, Register)) {
        return false;
    }

    SPB_TRANSFER_LIST_INIT(&sequence.List, 2);
    sequence.List.Transfers[0] =
        SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(SpbTransferDirectionToDevice, 0, &address, sizeof(address));
    sequence.List.Transfers[1] =
        SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(SpbTransferDirectionFromDevice, 0, Buffer, (ULONG)Length);
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&input, &sequence, sizeof(sequence));
    WDF_REQUEST_SEND_OPTIONS_INIT(&options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&options, WDF_REL_TIMEOUT_IN_MS(VITA_I2C_TIMEOUT_MS));

    NTSTATUS status = WdfIoTargetSendIoctlSynchronously(ctx->SpbTarget, NULL,
        IOCTL_SPB_EXECUTE_SEQUENCE, &input, NULL, &options, &transferred);
    if (!NT_SUCCESS(status) || transferred != Length + sizeof(address)) {
        ctx->BusStatus = NT_SUCCESS(status) ? STATUS_DEVICE_PROTOCOL_ERROR : status;
        ctx->FailedRegister = Register;
        ctx->Page = 0xffff;
        return false;
    }
    return true;
}

static bool VitaWrite(void *Context, uint16_t Register, uint8_t Value)
{
    PVITA_DEVICE_CONTEXT ctx = Context;
    return (uint8_t)Register != 0xff && VitaSelectPage(ctx, Register) &&
           VitaSpbWrite(ctx, (uint8_t)Register, Value);
}

// One pass over the RMI page description tables. On failure Sensor keeps
// its previous contents, but Configured is cleared so nothing reads it.
static bool VitaDiscover(PVITA_DEVICE_CONTEXT Context)
{
    Context->BusStatus = STATUS_SUCCESS;
    Context->FailedRegister = 0;
    Context->Page = 0xffff;
    ++Context->DiscoveryAttempts;
    Context->Configured = RmiConfigure(VitaRead, VitaWrite, Context, &Context->Sensor);
    return Context->Configured;
}

static NTSTATUS VitaDiscoveryStatus(PVITA_DEVICE_CONTEXT Context)
{
    return NT_SUCCESS(Context->BusStatus) ? STATUS_DEVICE_PROTOCOL_ERROR : Context->BusStatus;
}

static VOID VitaCloseSpb(PVITA_DEVICE_CONTEXT Context)
{
    if (Context->SpbTarget != NULL) {
        WdfIoTargetClose(Context->SpbTarget);
        WdfObjectDelete(Context->SpbTarget);
        Context->SpbTarget = NULL;
    }
}

NTSTATUS VitaPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    PVITA_DEVICE_CONTEXT ctx = VitaGetContext(Device);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR connection = NULL;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR interrupt = NULL;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR interruptRaw = NULL;
    DECLARE_UNICODE_STRING_SIZE(path, RESOURCE_HUB_PATH_SIZE);
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_IO_TARGET_OPEN_PARAMS open;
    ULONG count = WdfCmResourceListGetCount(Translated);

    for (ULONG i = 0; i < count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR candidate = WdfCmResourceListGetDescriptor(Translated, i);
        if (candidate != NULL && candidate->Type == CmResourceTypeConnection &&
            candidate->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_SERIAL &&
            candidate->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C) {
            if (connection == NULL) {
                connection = candidate;
            }
        } else if (candidate != NULL && candidate->Type == CmResourceTypeInterrupt && interrupt == NULL) {
            interrupt = candidate;
            interruptRaw = WdfCmResourceListGetDescriptor(Raw, i);
        }
    }

    // The attention line (GPIO0_C5, falling edge), on firmware that
    // describes it. I2C needs PASSIVE_LEVEL, so the handler runs there.
    // Without it, or if it cannot be connected, the timer polls as before.
    ctx->Interrupt = NULL;
    ctx->IntTrusted = FALSE;
    ctx->Interrupts = 0;
    if (interrupt != NULL && interruptRaw != NULL) {
        WDF_INTERRUPT_CONFIG config;
        WDF_INTERRUPT_CONFIG_INIT(&config, VitaIsr, NULL);
        config.PassiveHandling = TRUE;
        config.InterruptTranslated = interrupt;
        config.InterruptRaw = interruptRaw;
        if (!NT_SUCCESS(WdfInterruptCreate(Device, &config, WDF_NO_OBJECT_ATTRIBUTES, &ctx->Interrupt))) {
            ctx->Interrupt = NULL;
        }
    }

    if (connection == NULL) {
        return VitaStartStatus(Device, L"I2C resource", STATUS_DEVICE_CONFIGURATION_ERROR);
    }
    NTSTATUS status = RESOURCE_HUB_CREATE_PATH_FROM_ID(&path,
        connection->u.Connection.IdLowPart, connection->u.Connection.IdHighPart);
    if (!NT_SUCCESS(status)) {
        return VitaStartStatus(Device, L"I2C path", status);
    }
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = Device;
    status = WdfIoTargetCreate(Device, &attributes, &ctx->SpbTarget);
    if (!NT_SUCCESS(status)) {
        return VitaStartStatus(Device, L"I2C target", status);
    }
    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&open, &path, GENERIC_READ | GENERIC_WRITE);
    status = WdfIoTargetOpen(ctx->SpbTarget, &open);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(ctx->SpbTarget);
        ctx->SpbTarget = NULL;
        return VitaStartStatus(Device, L"I2C open", status);
    }
    // DisplayGate (VitaDisplayGate.h), off unless set.
    (VOID)VitaDisplayGateRegister(&ctx->Display, Device, L"VitaTouch", VitaDisplayChanged, ctx);
    return VitaStartStatus(Device, L"I2C open", status);
}

NTSTATUS VitaReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Translated);
    VitaDisplayGateUnregister(&VitaGetContext(Device)->Display);
    VitaCloseSpb(VitaGetContext(Device));
    return STATUS_SUCCESS;
}

NTSTATUS VitaD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Previous)
{
    PVITA_DEVICE_CONTEXT ctx = VitaGetContext(Device);
    LARGE_INTEGER interval;

    UNREFERENCED_PARAMETER(Previous);

    // The touch controller shares the panel supply. Allow a cold panel
    // reset to finish before falling back to the slower retry in VitaPoll.
    interval.QuadPart = -500000;
    ctx->DiscoveryAttempts = 0;
    ctx->Configured = FALSE;
    for (ULONG attempt = 0; attempt < 8; ++attempt) {
        if (VitaDiscover(ctx)) {
            break;
        }
        if (attempt + 1 < 8) {
            KeDelayExecutionThread(KernelMode, FALSE, &interval);
        }
    }

    if (!ctx->VhfStarted) {
        NTSTATUS status = VhfStart(ctx->Vhf);
        if (!NT_SUCCESS(status)) {
            return VitaStartStatus(Device, L"VhfStart", status);
        }
        ctx->VhfStarted = TRUE;
    }

    // A controller that is not answering yet (still in reset, or its supply
    // came up late because HDMI was chosen) must not fail the start: that
    // leaves the device at Code 10 until the next boot. Start anyway and
    // let the poll timer look for it once a second.
    if (ctx->Configured) {
        VitaStartStatus(Device, L"Running", STATUS_SUCCESS);
    } else {
        VITA_LOG("F01/F12 not found yet, bus status 0x%08X, register 0x%04X; retrying every %d ms",
                 ctx->BusStatus, ctx->FailedRegister, VITA_DISCOVERY_RETRY_MS);
        VitaStartStatus(Device, L"Waiting for F01/F12", VitaDiscoveryStatus(ctx));
    }

    WdfWaitLockAcquire(ctx->Lock, NULL);
    ctx->ReadErrors = 0;
    ctx->IdlePolls = 0;
    // The interrupt is believed until the timer finds touches it missed.
    ctx->IntTrusted = ctx->Interrupt != NULL;
    ctx->IntSeenByTimer = ctx->Interrupts;
    ctx->IntSilent = 0;
    ctx->Running = TRUE;
    // DisplayGate: with the display off the timer waits for it to come on.
    if (VitaDisplayIsOn(&ctx->Display)) {
        WdfTimerStart(ctx->Timer, WDF_REL_TIMEOUT_IN_MS(
            ctx->Configured ? VITA_POLL_MS : VITA_DISCOVERY_RETRY_MS));
    }
    WdfWaitLockRelease(ctx->Lock);
    return STATUS_SUCCESS;
}

NTSTATUS VitaD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target)
{
    PVITA_DEVICE_CONTEXT ctx = VitaGetContext(Device);
    UNREFERENCED_PARAMETER(Target);

    WdfWaitLockAcquire(ctx->Lock, NULL);
    ctx->Running = FALSE;
    VitaReportFrame(ctx, NULL, 0);
    WdfWaitLockRelease(ctx->Lock);
    WdfTimerStop(ctx->Timer, TRUE);
    return STATUS_SUCCESS;
}

// One look at the controller, with the lock held. Returns how long the timer
// should wait before the next one when the timer alone drives the polling;
// *Changed says whether the set of fingers differs from the last frame.
static ULONG VitaService(WDFDEVICE device, PVITA_DEVICE_CONTEXT ctx, BOOLEAN *Changed)
{
    VITA_POINT points[VITA_MAX_POINTS];
    unsigned int count;
    ULONG next = VITA_POLL_MS;

    *Changed = FALSE;
    if (!ctx->Configured) {
        // No function table yet, or it was lost: look again, slowly.
        if (VitaDiscover(ctx)) {
            ctx->ReadErrors = 0;
            VITA_LOG("F01/F12 found after %lu discovery attempts", ctx->DiscoveryAttempts);
            VitaStartStatus(device, L"Running", STATUS_SUCCESS);
        } else {
            if (ctx->DiscoveryAttempts % VITA_DISCOVERY_REPORT_EVERY == 0) {
                VitaStartStatus(device, L"Waiting for F01/F12", VitaDiscoveryStatus(ctx));
            }
            next = VITA_DISCOVERY_RETRY_MS;
        }
    } else {
        // A read that fails with the bus status still clear was answered:
        // the controller itself reports flash mode or a lost configuration.
        ctx->BusStatus = STATUS_SUCCESS;
        if (RmiReadContacts(VitaRead, ctx, &ctx->Sensor, points, &count)) {
            ctx->ReadErrors = 0;
            *Changed = count != ctx->DownCount;
            for (unsigned int i = 0; i < count && !*Changed; ++i) {
                *Changed = points[i].Id != ctx->Down[i].Id;
            }
            VitaReportFrame(ctx, points, count);
            // Nothing touching for a second: poll slowly until a finger lands.
            if (count != 0) {
                ctx->IdlePolls = 0;
            } else if (ctx->IdlePolls < VITA_IDLE_AFTER_POLLS) {
                ++ctx->IdlePolls;
            } else {
                next = VITA_IDLE_POLL_MS;
            }
        } else {
            ctx->IdlePolls = 0;
            if (++ctx->ReadErrors == 3) {
                // Lift every finger so nothing stays pressed while reads fail.
                VitaReportFrame(ctx, NULL, 0);
            } else if (ctx->ReadErrors >= (NT_SUCCESS(ctx->BusStatus) ? VITA_REDISCOVER_AFTER_STATUS
                                                                      : VITA_REDISCOVER_AFTER_BUS)) {
                // The controller may have reset and lost its configuration.
                if (VitaDiscover(ctx)) {
                    ctx->ReadErrors = 3;
                } else {
                    VITA_LOG("F01/F12 lost, bus status 0x%08X, register 0x%04X; retrying every %d ms",
                             ctx->BusStatus, ctx->FailedRegister, VITA_DISCOVERY_RETRY_MS);
                    VitaStartStatus(device, L"Lost F01/F12", VitaDiscoveryStatus(ctx));
                    next = VITA_DISCOVERY_RETRY_MS;
                }
            }
        }
    }
    return next;
}

VOID VitaPoll(WDFTIMER Timer)
{
    WDFDEVICE device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PVITA_DEVICE_CONTEXT ctx = VitaGetContext(device);
    BOOLEAN changed;
    ULONG next;

    WdfWaitLockAcquire(ctx->Lock, NULL);
    if (!ctx->Running || !VitaDisplayIsOn(&ctx->Display)) {
        WdfWaitLockRelease(ctx->Lock);
        return;
    }

    next = VitaService(device, ctx, &changed);
    if (ctx->IntTrusted && ctx->Configured && ctx->ReadErrors == 0) {
        // The interrupt handler reads every frame. A finger that came or
        // went with no interrupt since the last timer poll means the line
        // is not delivering: after a few of those, poll as before.
        if (changed && ctx->Interrupts == ctx->IntSeenByTimer) {
            if (++ctx->IntSilent >= VITA_INT_SILENT_LIMIT) {
                ctx->IntTrusted = FALSE;
                VITA_LOG("attention interrupt silent after %lu interrupts, polling", ctx->Interrupts);
                VitaStartStatus(device, L"Running", STATUS_SUCCESS);
            }
        } else if (ctx->Interrupts != ctx->IntSeenByTimer) {
            ctx->IntSilent = 0;
        }
        ctx->IntSeenByTimer = ctx->Interrupts;
        if (ctx->IntTrusted) {
            next = ctx->DownCount != 0 ? VITA_INT_WATCHDOG_DOWN_MS : VITA_INT_WATCHDOG_IDLE_MS;
        }
    }
    WdfTimerStart(Timer, WDF_REL_TIMEOUT_IN_MS(next));
    WdfWaitLockRelease(ctx->Lock);
}

// The controller pulled its attention line low: a frame is ready. Reading
// it (the F01 interrupt status with it) releases the line. PASSIVE_LEVEL.
BOOLEAN VitaIsr(WDFINTERRUPT Interrupt, ULONG MessageId)
{
    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PVITA_DEVICE_CONTEXT ctx = VitaGetContext(device);
    BOOLEAN changed;

    UNREFERENCED_PARAMETER(MessageId);

    WdfWaitLockAcquire(ctx->Lock, NULL);
    ++ctx->Interrupts;
    if (ctx->Running && ctx->Configured && !VitaDisplayIsOn(&ctx->Display)) {
        // DisplayGate: a finger on the dark screen. Read the frame, which
        // releases the attention line, and report nothing.
        VITA_POINT points[VITA_MAX_POINTS];
        unsigned int count;
        ++ctx->GatedInterrupts;
        (VOID)RmiReadContacts(VitaRead, ctx, &ctx->Sensor, points, &count);
    } else if (ctx->Running && ctx->Configured) {
        (VOID)VitaService(device, ctx, &changed);
    }
    WdfWaitLockRelease(ctx->Lock);
    return TRUE;
}

// DisplayGate (VitaDisplayGate.h). Off: every finger lifted, the timer
// stopped; the attention interrupt only drains frames (VitaIsr). On: the
// controller is looked for again (it shares the panel supply), the
// interrupt is trusted again until the timer catches it missing touches,
// and polling starts as after D0 entry. PASSIVE_LEVEL, no lock held.
static VOID VitaDisplayChanged(PVOID Context, BOOLEAN DisplayOn)
{
    PVITA_DEVICE_CONTEXT ctx = Context;
    WDFKEY key;

    WdfWaitLockAcquire(ctx->Lock, NULL);
    if (!DisplayOn) {
        if (ctx->Running) {
            VitaReportFrame(ctx, NULL, 0);
        }
    } else if (ctx->Running) {
        ctx->Configured = FALSE;
        ctx->ReadErrors = 0;
        ctx->IdlePolls = 0;
        ctx->IntTrusted = ctx->Interrupt != NULL;
        ctx->IntSeenByTimer = ctx->Interrupts;
        ctx->IntSilent = 0;
        WdfTimerStart(ctx->Timer, WDF_REL_TIMEOUT_IN_MS(VITA_DISPLAY_ON_DELAY_MS));
    }
    WdfWaitLockRelease(ctx->Lock);
    if (!DisplayOn) {
        WdfTimerStop(ctx->Timer, TRUE);
    } else if (NT_SUCCESS(WdfDeviceOpenRegistryKey(WdfObjectContextGetObject(ctx), PLUGPLAY_REGKEY_DEVICE,
                                                   KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        UNICODE_STRING name = RTL_CONSTANT_STRING(L"VitaTouchGatedInterrupts");
        WdfRegistryAssignULong(key, &name, ctx->GatedInterrupts);
        WdfRegistryClose(key);
    }
    VITA_LOG("display %s: polling %s", DisplayOn ? "on" : "off", DisplayOn ? "resumed" : "paused");
}

VOID VitaCleanup(WDFOBJECT Object)
{
    PVITA_DEVICE_CONTEXT ctx = VitaGetContext((WDFDEVICE)Object);
    if (ctx->Vhf != NULL) {
        VhfDelete(ctx->Vhf, TRUE);
        ctx->Vhf = NULL;
    }
}

NTSTATUS VitaDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_TIMER_CONFIG timer;
    VHF_CONFIG vhf;
    WDFDEVICE device;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = VitaPrepareHardware;
    pnp.EvtDeviceReleaseHardware = VitaReleaseHardware;
    pnp.EvtDeviceD0Entry = VitaD0Entry;
    pnp.EvtDeviceD0Exit = VitaD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, VITA_DEVICE_CONTEXT);
    attributes.EvtCleanupCallback = VitaCleanup;
    NTSTATUS status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    PVITA_DEVICE_CONTEXT ctx = VitaGetContext(device);
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfWaitLockCreate(&attributes, &ctx->Lock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_TIMER_CONFIG_INIT(&timer, VitaPoll);
    timer.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    attributes.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfTimerCreate(&timer, &attributes, &ctx->Timer);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    VHF_CONFIG_INIT(&vhf, WdfDeviceWdmGetDeviceObject(device),
                    VitaReportDescriptorLength, VitaReportDescriptor);
    vhf.VhfClientContext = ctx;
    vhf.EvtVhfAsyncOperationGetFeature = VitaEvtVhfGetFeature;
    status = VhfCreate(&vhf, &ctx->Vhf);
    return VitaStartStatus(device, L"VhfCreate", status);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, VitaDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}
