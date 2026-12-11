// SPDX-License-Identifier: GPL-2.0-only
#include <ntddk.h>
#include <wdf.h>
#define RESHUB_USE_HELPER_ROUTINES
#include <reshub.h>
#include <spb.h>
#include <vhf.h>

#include "icm42607.h"
#include "../../include/VitaDisplayGate.h"

enum { ImuAccel, ImuGyro, ImuSensorCount };
#define IMU_ACCEL_REPORT_ID (ImuAccel + 1)
#define IMU_GYRO_REPORT_ID (ImuGyro + 1)
// Selector values are 1-based indexes into each selector list (Logical
// Minimum 1): the first usage listed is 1. Windows writes them that way
// whatever the descriptor says: with a 0-based descriptor (1.0.0.13) it
// still sent power state 6 for D4 and read our "ready" (1) as unknown, so
// programs got the sensors but no readings. 1.0.0.12 and earlier had the
// right base but sent 3 for "ready", which is Not Available.
#define IMU_STATE_READY 2        // 0x0801
#define IMU_STATE_INITIALIZING 5 // 0x0804
#define IMU_EVENT_UNKNOWN 1      // 0x0810
#define IMU_EVENT_STATE_CHANGED 2
#define IMU_EVENT_DATA_UPDATED 4
#define IMU_EVENT_POLL_RESPONSE 5
#define IMU_REPORT_NONE 1        // 0x0840; 4 to 6 are the wake variants
#define IMU_REPORT_ALL 2
#define IMU_REPORT_THRESHOLD 3
#define IMU_REPORT_WAKE_OFFSET 3
#define IMU_POWER_MAX 6          // 0x0850 undefined (1) to 0x0855 D4 (6)
#define IMU_POWER_D0 2
#define IMU_PC_INTEGRATED 1      // 0x0830
#define IMU_MIN_MS 20
#define IMU_DEFAULT_MS 40
#define IMU_MAX_MS 1000
#define IMU_KICK_MS 1
#define IMU_TRACE_MS 5000
// "Motion sensors off" (VitaControl): the DWORD VitaAccMuted in the device's
// "Device Parameters" key, looked at once a second while anything is being
// read. Windows will not disable this device while it runs, and a removed
// sensor makes it turn the panel to portrait; so the device stays and
// reports a Vita held still the normal way up: no turn rate, gravity along
// the panel frame's +X (see icm42607.c), which is the landscape rotation.
#define IMU_MUTE_CHECK_MS 1000
#define IMU_MUTED_ACCEL {1000, 0, 0}

#include <pshpack1.h>
typedef struct {
    UCHAR Id;
    UCHAR Connection;
    UCHAR Reporting;
    UCHAR Power;
    UCHAR State;
    ULONG IntervalMs;
    ULONG MinimumMs;
    USHORT Sensitivity;
} IMU_FEATURE;

typedef struct {
    UCHAR Id;
    UCHAR State;
    UCHAR Event;
    int16_t Axes[ICM_AXES];
} IMU_INPUT;
#include <poppack.h>

C_ASSERT(sizeof(IMU_FEATURE) == 15);
C_ASSERT(sizeof(IMU_INPUT) == 9);

typedef struct {
    IMU_FEATURE Feature;
    IMU_INPUT Latest;
    IMU_INPUT Sent;
    ULONGLONG LastPollMs;
    BOOLEAN HaveSent;
    BOOLEAN Idle; // reporting was off at the last poll (under Lock)
    // A get-input-report request that arrived while this sensor is not
    // being polled; the next poll answers it with a fresh sample
    // (under ReportsLock).
    VHFOPERATIONHANDLE PendingOperation;
    PHID_XFER_PACKET PendingPacket;
} IMU_SENSOR;

typedef struct {
    WDFIOTARGET SpbTarget;
    WDFTIMER Timer;
    WDFWAITLOCK Lock;
    KSPIN_LOCK ReportsLock;
    VHFHANDLE Vhf;
    BOOLEAN VhfStarted;
    BOOLEAN Running; // written under Lock and ReportsLock, read under either
    ULONGLONG GyroEnabledAt;
    ULONG SpbReads;     // data reads sent to the bus (under Lock)
    BOOLEAN Muted;           // under Lock
    BOOLEAN MuteChecked;     // under Lock
    ULONGLONG MuteCheckedMs; // under Lock
    ULONGLONG TraceMs;  // when the counters last went to the registry
    IMU_SENSOR Sensors[ImuSensorCount];
    VITA_DISPLAY_GATE Display; // DisplayGate: chip off and no polling while the display is off
} IMU_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(IMU_CONTEXT, ImuGetContext)
DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD ImuDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE ImuPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE ImuReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY ImuD0Entry;
EVT_WDF_DEVICE_D0_EXIT ImuD0Exit;
EVT_WDF_OBJECT_CONTEXT_CLEANUP ImuCleanup;
EVT_WDF_TIMER ImuPoll;
EVT_VHF_ASYNC_OPERATION ImuGetFeature;
EVT_VHF_ASYNC_OPERATION ImuSetFeature;
EVT_VHF_ASYNC_OPERATION ImuGetInput;
static VITA_DISPLAY_CHANGED ImuDisplayChanged;

#define IMU_ACCEL_UNIT 0x65, 0x1a, 0x55, 0x0d // millig
#define IMU_GYRO_UNIT 0x66, 0x14, 0xf0, 0x55, 0x0e // 0.01 degree/second
#define IMU_NO_UNIT 0x65, 0x00, 0x55, 0x00
#define IMU_HID_U16(value) ((USHORT)(value) & 0xff), ((USHORT)(value) >> 8)
#define IMU_U8_ARRAY(count) 0x15, 0x01, 0x25, count, 0x75, 0x08, 0x95, 0x01

// Each sensor is a top-level collection with the same report layout, after
// Microsoft's HID sensor samples. Report IDs select independent reporting
// settings and the corresponding axis units. dataField is the low byte of
// the acceleration (0x0452) or angular velocity (0x0456) data field, whose
// change-sensitivity modifier (0x1000) carries the sensitivity.
#define IMU_SENSOR_COLLECTION(usage, id, dataField, axisX, axisY, axisZ, range, unit) \
    0x05, 0x20, 0x09, usage, 0xa1, 0x01, 0x85, id, IMU_NO_UNIT, \
    /* Feature: connection type, reporting state, power state, sensor state. */ \
    0x0a, 0x09, 0x03, IMU_U8_ARRAY(0x03), 0xa1, 0x02, \
    0x0a, 0x30, 0x08, 0x0a, 0x31, 0x08, 0x0a, 0x32, 0x08, 0xb1, 0x00, 0xc0, \
    0x0a, 0x16, 0x03, IMU_U8_ARRAY(0x06), 0xa1, 0x02, \
    0x0a, 0x40, 0x08, 0x0a, 0x41, 0x08, 0x0a, 0x42, 0x08, \
    0x0a, 0x43, 0x08, 0x0a, 0x44, 0x08, 0x0a, 0x45, 0x08, 0xb1, 0x00, 0xc0, \
    0x0a, 0x19, 0x03, IMU_U8_ARRAY(0x06), 0xa1, 0x02, \
    0x0a, 0x50, 0x08, 0x0a, 0x51, 0x08, 0x0a, 0x52, 0x08, \
    0x0a, 0x53, 0x08, 0x0a, 0x54, 0x08, 0x0a, 0x55, 0x08, 0xb1, 0x00, 0xc0, \
    0x0a, 0x01, 0x02, IMU_U8_ARRAY(0x07), 0xa1, 0x02, \
    0x0a, 0x00, 0x08, 0x0a, 0x01, 0x08, 0x0a, 0x02, 0x08, 0x0a, 0x03, 0x08, \
    0x0a, 0x04, 0x08, 0x0a, 0x05, 0x08, 0x0a, 0x06, 0x08, 0xb1, 0x00, 0xc0, \
    /* Feature: report interval and minimum report interval in ms. */ \
    0x0a, 0x0e, 0x03, 0x0a, 0x04, 0x03, 0x15, 0x00, 0x27, 0xe8, 0x03, 0x00, 0x00, \
    0x75, 0x20, 0x95, 0x02, 0xb1, 0x02, \
    /* Feature: change sensitivity in axis units. */ \
    0x0a, dataField, 0x14, 0x15, 0x00, 0x26, IMU_HID_U16(range), unit, \
    0x75, 0x10, 0x95, 0x01, 0xb1, 0x02, IMU_NO_UNIT, \
    /* Input: sensor state and event. */ \
    0x0a, 0x01, 0x02, IMU_U8_ARRAY(0x07), 0xa1, 0x02, \
    0x0a, 0x00, 0x08, 0x0a, 0x01, 0x08, 0x0a, 0x02, 0x08, 0x0a, 0x03, 0x08, \
    0x0a, 0x04, 0x08, 0x0a, 0x05, 0x08, 0x0a, 0x06, 0x08, 0x81, 0x00, 0xc0, \
    0x0a, 0x02, 0x02, IMU_U8_ARRAY(0x06), 0xa1, 0x02, \
    0x0a, 0x10, 0x08, 0x0a, 0x11, 0x08, 0x0a, 0x12, 0x08, \
    0x0a, 0x13, 0x08, 0x0a, 0x14, 0x08, 0x0a, 0x15, 0x08, 0x81, 0x00, 0xc0, \
    /* Input: signed X/Y/Z. */ \
    0x0a, axisX, 0x04, 0x0a, axisY, 0x04, 0x0a, axisZ, 0x04, \
    0x16, IMU_HID_U16(-range), 0x26, IMU_HID_U16(range), unit, \
    0x75, 0x10, 0x95, 0x03, 0x81, 0x02, 0xc0

static UCHAR ImuDescriptor[] = {
    IMU_SENSOR_COLLECTION(0x73, IMU_ACCEL_REPORT_ID, 0x52, 0x53, 0x54, 0x55,
                          ICM_ACCEL_MAX_MILLIG, IMU_ACCEL_UNIT),
    IMU_SENSOR_COLLECTION(0x76, IMU_GYRO_REPORT_ID, 0x56, 0x57, 0x58, 0x59,
                          ICM_GYRO_MAX_CENTIDPS, IMU_GYRO_UNIT)
};

static bool ImuRead(IMU_CONTEXT *Ctx, UCHAR Register, UCHAR *Buffer, ULONG Length)
{
    SPB_TRANSFER_LIST_AND_ENTRIES(2) sequence;
    WDF_MEMORY_DESCRIPTOR input;
    WDF_REQUEST_SEND_OPTIONS options;
    ULONG_PTR transferred = 0;

    SPB_TRANSFER_LIST_INIT(&sequence.List, 2);
    sequence.List.Transfers[0] =
        SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(SpbTransferDirectionToDevice, 0, &Register, 1);
    sequence.List.Transfers[1] =
        SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(SpbTransferDirectionFromDevice, 0, Buffer, Length);
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&input, &sequence, sizeof(sequence));
    WDF_REQUEST_SEND_OPTIONS_INIT(&options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&options, WDF_REL_TIMEOUT_IN_MS(50));

    NTSTATUS status = WdfIoTargetSendIoctlSynchronously(Ctx->SpbTarget, NULL,
        IOCTL_SPB_EXECUTE_SEQUENCE, &input, NULL, &options, &transferred);
    return NT_SUCCESS(status) && transferred == Length + 1;
}

static bool ImuWrite(IMU_CONTEXT *Ctx, UCHAR Register, UCHAR Value)
{
    UCHAR buffer[] = {Register, Value};
    WDF_MEMORY_DESCRIPTOR memory;
    WDF_REQUEST_SEND_OPTIONS options;
    ULONG_PTR written = 0;

    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&memory, buffer, sizeof(buffer));
    WDF_REQUEST_SEND_OPTIONS_INIT(&options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&options, WDF_REL_TIMEOUT_IN_MS(50));
    NTSTATUS status = WdfIoTargetSendWriteSynchronously(Ctx->SpbTarget, NULL, &memory,
                                                         NULL, &options, &written);
    return NT_SUCCESS(status) && written == sizeof(buffer);
}

static VOID ImuCloseSpb(IMU_CONTEXT *Context)
{
    if (Context->SpbTarget != NULL) {
        WdfIoTargetClose(Context->SpbTarget);
        WdfObjectDelete(Context->SpbTarget);
        Context->SpbTarget = NULL;
    }
}

NTSTATUS ImuPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    IMU_CONTEXT *ctx = ImuGetContext(Device);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR connection = NULL;
    DECLARE_UNICODE_STRING_SIZE(path, RESOURCE_HUB_PATH_SIZE);
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_IO_TARGET_OPEN_PARAMS open;
    ULONG count = WdfCmResourceListGetCount(Translated);

    UNREFERENCED_PARAMETER(Raw);

    for (ULONG i = 0; i < count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR candidate = WdfCmResourceListGetDescriptor(Translated, i);
        if (candidate != NULL && candidate->Type == CmResourceTypeConnection &&
            candidate->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_SERIAL &&
            candidate->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C) {
            connection = candidate;
            break;
        }
    }

    if (connection == NULL) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    NTSTATUS status = RESOURCE_HUB_CREATE_PATH_FROM_ID(&path,
        connection->u.Connection.IdLowPart, connection->u.Connection.IdHighPart);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = Device;
    status = WdfIoTargetCreate(Device, &attributes, &ctx->SpbTarget);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&open, &path, GENERIC_READ | GENERIC_WRITE);
    status = WdfIoTargetOpen(ctx->SpbTarget, &open);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(ctx->SpbTarget);
        ctx->SpbTarget = NULL;
        return status;
    }
    // DisplayGate (VitaDisplayGate.h), off unless set.
    (VOID)VitaDisplayGateRegister(&ctx->Display, Device, L"VitaAcc", ImuDisplayChanged, ctx);
    return status;
}

NTSTATUS ImuReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    UNREFERENCED_PARAMETER(Translated);
    VitaDisplayGateUnregister(&ImuGetContext(Device)->Display);
    ImuCloseSpb(ImuGetContext(Device));
    return STATUS_SUCCESS;
}

static IMU_SENSOR *ImuReportSensor(IMU_CONTEXT *Ctx, PHID_XFER_PACKET Packet, ULONG Size)
{
    if (Packet == NULL || Packet->reportBuffer == NULL || Packet->reportBufferLen < Size ||
        Packet->reportId < IMU_ACCEL_REPORT_ID || Packet->reportId > IMU_GYRO_REPORT_ID) {
        return NULL;
    }
    return &Ctx->Sensors[Packet->reportId - IMU_ACCEL_REPORT_ID];
}

VOID ImuGetFeature(PVOID Context, VHFOPERATIONHANDLE Operation, PVOID OperationContext,
                   PHID_XFER_PACKET Packet)
{
    IMU_CONTEXT *ctx = Context;
    IMU_SENSOR *sensor = ImuReportSensor(ctx, Packet, sizeof(IMU_FEATURE));
    KIRQL irql;
    UNREFERENCED_PARAMETER(OperationContext);

    if (sensor == NULL) {
        VhfAsyncOperationComplete(Operation, STATUS_INVALID_PARAMETER);
        return;
    }
    KeAcquireSpinLock(&ctx->ReportsLock, &irql);
    RtlCopyMemory(Packet->reportBuffer, &sensor->Feature, sizeof(sensor->Feature));
    KeReleaseSpinLock(&ctx->ReportsLock, irql);
    VhfAsyncOperationComplete(Operation, STATUS_SUCCESS);
}

VOID ImuSetFeature(PVOID Context, VHFOPERATIONHANDLE Operation, PVOID OperationContext,
                   PHID_XFER_PACKET Packet)
{
    IMU_CONTEXT *ctx = Context;
    IMU_FEATURE feature;
    IMU_SENSOR *sensor = ImuReportSensor(ctx, Packet, sizeof(feature));
    KIRQL irql;
    UNREFERENCED_PARAMETER(OperationContext);

    if (sensor == NULL) {
        VhfAsyncOperationComplete(Operation, STATUS_INVALID_PARAMETER);
        return;
    }
    RtlCopyMemory(&feature, Packet->reportBuffer, sizeof(feature));
    if (feature.Reporting > IMU_REPORT_THRESHOLD + IMU_REPORT_WAKE_OFFSET ||
        feature.Power > IMU_POWER_MAX) {
        VhfAsyncOperationComplete(Operation, STATUS_NOT_SUPPORTED);
        return;
    }
    if (feature.Reporting < IMU_REPORT_NONE) {
        feature.Reporting = IMU_REPORT_NONE;
    }
    // The chip cannot wake the system; the wake variants report as the
    // plain ones. The power state is kept for get-feature only: the
    // reporting state alone decides whether the chip is read.
    if (feature.Reporting > IMU_REPORT_THRESHOLD) {
        feature.Reporting -= IMU_REPORT_WAKE_OFFSET;
    }

    USHORT limit = Packet->reportId == IMU_GYRO_REPORT_ID ? ICM_GYRO_MAX_CENTIDPS : ICM_ACCEL_MAX_MILLIG;
    KeAcquireSpinLock(&ctx->ReportsLock, &irql);
    sensor->Feature.Reporting = feature.Reporting;
    sensor->Feature.Power = feature.Power;
    sensor->Feature.Sensitivity = min(feature.Sensitivity, limit);
    sensor->Feature.IntervalMs = min(max(feature.IntervalMs, (ULONG)IMU_MIN_MS), (ULONG)IMU_MAX_MS);
    KeReleaseSpinLock(&ctx->ReportsLock, irql);
    // The poll timer is stopped while no sensor has reporting on, and may
    // be waiting on a longer interval than the one just set. ImuPoll works
    // out the deadlines again and does nothing unless the device is in D0.
    if (feature.Reporting != IMU_REPORT_NONE) {
        WdfTimerStart(ctx->Timer, WDF_REL_TIMEOUT_IN_MS(IMU_KICK_MS));
    }
    VhfAsyncOperationComplete(Operation, STATUS_SUCCESS);
}

VOID ImuGetInput(PVOID Context, VHFOPERATIONHANDLE Operation, PVOID OperationContext,
                 PHID_XFER_PACKET Packet)
{
    IMU_CONTEXT *ctx = Context;
    IMU_INPUT report;
    IMU_SENSOR *sensor = ImuReportSensor(ctx, Packet, sizeof(report));
    KIRQL irql;
    UNREFERENCED_PARAMETER(OperationContext);

    if (sensor == NULL) {
        VhfAsyncOperationComplete(Operation, STATUS_INVALID_PARAMETER);
        return;
    }
    // A sensor with reporting on is polled, so Latest is current. With
    // reporting off nothing reads the chip: hold the request and let one
    // poll (PASSIVE_LEVEL, the only place that talks to the bus) answer it.
    // This callback may run at DISPATCH_LEVEL and must not do I/O itself.
    KeAcquireSpinLock(&ctx->ReportsLock, &irql);
    // DisplayGate: with the display off the chip is off; answer at once
    // with the last sample.
    bool hold = ctx->Running && sensor->Feature.Reporting == IMU_REPORT_NONE &&
                sensor->PendingOperation == NULL && VitaDisplayIsOn(&ctx->Display);
    if (hold) {
        sensor->PendingOperation = Operation;
        sensor->PendingPacket = Packet;
    } else {
        report = sensor->Latest;
    }
    KeReleaseSpinLock(&ctx->ReportsLock, irql);
    if (hold) {
        WdfTimerStart(ctx->Timer, WDF_REL_TIMEOUT_IN_MS(IMU_KICK_MS));
        return;
    }
    report.Event = IMU_EVENT_POLL_RESPONSE;
    RtlCopyMemory(Packet->reportBuffer, &report, sizeof(report));
    VhfAsyncOperationComplete(Operation, STATUS_SUCCESS);
}

// Answers held get-input-report requests with the latest sample. Call at
// PASSIVE_LEVEL with Lock held; All also takes requests the caller did not
// collect itself (D0 exit).
static VOID ImuCompletePending(IMU_CONTEXT *Ctx, VHFOPERATIONHANDLE Operations[ImuSensorCount],
                               PHID_XFER_PACKET Packets[ImuSensorCount])
{
    for (ULONG i = 0; i < ImuSensorCount; ++i) {
        IMU_INPUT report;
        KIRQL irql;

        if (Operations[i] == NULL) {
            continue;
        }
        KeAcquireSpinLock(&Ctx->ReportsLock, &irql);
        report = Ctx->Sensors[i].Latest;
        KeReleaseSpinLock(&Ctx->ReportsLock, irql);
        report.Event = IMU_EVENT_POLL_RESPONSE;
        RtlCopyMemory(Packets[i]->reportBuffer, &report, sizeof(report));
        VhfAsyncOperationComplete(Operations[i], STATUS_SUCCESS);
        Operations[i] = NULL;
    }
}

static VOID ImuTakePending(IMU_CONTEXT *Ctx, VHFOPERATIONHANDLE Operations[ImuSensorCount],
                           PHID_XFER_PACKET Packets[ImuSensorCount])
{
    // Caller holds ReportsLock.
    for (ULONG i = 0; i < ImuSensorCount; ++i) {
        Operations[i] = Ctx->Sensors[i].PendingOperation;
        Packets[i] = Ctx->Sensors[i].PendingPacket;
        Ctx->Sensors[i].PendingOperation = NULL;
        Ctx->Sensors[i].PendingPacket = NULL;
    }
}

// Test aid: how many data reads went to the I2C bus, and whether the poll
// timer is armed, in the device's "Device Parameters" key. Written when
// polling stops and every IMU_TRACE_MS while it runs; never while idle.
static VOID ImuTrace(WDFDEVICE Device, IMU_CONTEXT *Ctx, BOOLEAN Polling, ULONGLONG NowMs)
{
    UNICODE_STRING readsName = RTL_CONSTANT_STRING(L"VitaAccSpbReads");
    UNICODE_STRING pollingName = RTL_CONSTANT_STRING(L"VitaAccPolling");
    WDFKEY key;

    Ctx->TraceMs = NowMs;
    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE,
                                            KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        WdfRegistryAssignULong(key, &readsName, Ctx->SpbReads);
        WdfRegistryAssignULong(key, &pollingName, Polling);
        WdfRegistryClose(key);
    }
}

// Call at PASSIVE_LEVEL with Lock held.
static VOID ImuCheckMuted(WDFDEVICE Device, IMU_CONTEXT *Ctx, ULONGLONG NowMs)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"VitaAccMuted");
    WDFKEY key;
    ULONG value = 0;

    if (Ctx->MuteChecked && NowMs - Ctx->MuteCheckedMs < IMU_MUTE_CHECK_MS) {
        return;
    }
    Ctx->MuteChecked = TRUE;
    Ctx->MuteCheckedMs = NowMs;
    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE,
                                            KEY_QUERY_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        if (!NT_SUCCESS(WdfRegistryQueryULong(key, &name, &value))) {
            value = 0;
        }
        WdfRegistryClose(key);
    }
    if (Ctx->Muted != (value != 0)) {
        Ctx->Muted = value != 0;
        // The first report after a change always goes out.
        for (ULONG i = 0; i < ImuSensorCount; ++i) {
            Ctx->Sensors[i].HaveSent = FALSE;
        }
    }
}

static VOID ImuResetReports(IMU_CONTEXT *Ctx)
{
    KIRQL irql;

    KeAcquireSpinLock(&Ctx->ReportsLock, &irql);
    for (ULONG i = 0; i < ImuSensorCount; ++i) {
        IMU_SENSOR *sensor = &Ctx->Sensors[i];
        sensor->Latest = (IMU_INPUT){sensor->Feature.Id, IMU_STATE_INITIALIZING,
                                     IMU_EVENT_UNKNOWN, {0}};
        sensor->Feature.State = IMU_STATE_INITIALIZING;
        sensor->HaveSent = FALSE;
        sensor->Idle = FALSE;
        sensor->LastPollMs = 0;
    }
    KeReleaseSpinLock(&Ctx->ReportsLock, irql);
}

static VOID ImuSetRunning(IMU_CONTEXT *Ctx, BOOLEAN Running)
{
    KIRQL irql;

    // Caller holds Lock.
    KeAcquireSpinLock(&Ctx->ReportsLock, &irql);
    Ctx->Running = Running;
    KeReleaseSpinLock(&Ctx->ReportsLock, irql);
}

static VOID ImuPowerOff(IMU_CONTEXT *Ctx)
{
    const ULONGLONG minOnTime = ICM_GYRO_MIN_ON_MS * 10000ULL;
    ULONG64 counter;
    ULONGLONG elapsed = KeQueryInterruptTimePrecise(&counter) - Ctx->GyroEnabledAt;
    if (elapsed < minOnTime) {
        LARGE_INTEGER delay;
        delay.QuadPart = -(LONGLONG)(minOnTime - elapsed);
        KeDelayExecutionThread(KernelMode, FALSE, &delay);
    }
    (void)ImuWrite(Ctx, ICM_PWR_MGMT0, 0);
}

NTSTATUS ImuD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Previous)
{
    IMU_CONTEXT *ctx = ImuGetContext(Device);
    UCHAR id;
    UCHAR config;
    ULONG64 counter;
    UNREFERENCED_PARAMETER(Previous);

    if (!ImuRead(ctx, ICM_WHO_AM_I, &id, 1) || id != ICM42607P_ID) {
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    if (!ImuWrite(ctx, ICM_PWR_MGMT0, 0) ||
        !ImuRead(ctx, ICM_INTF_CONFIG0, &config, 1) ||
        !ImuWrite(ctx, ICM_INTF_CONFIG0, config | ICM_SENSOR_DATA_BIG_ENDIAN) ||
        !ImuWrite(ctx, ICM_ACCEL_CONFIG0, ICM_ACCEL_2G_100HZ) ||
        !ImuWrite(ctx, ICM_GYRO_CONFIG0, ICM_GYRO_250DPS_100HZ)) {
        return STATUS_IO_DEVICE_ERROR;
    }

    // Start VHF before powering the chip so an initialization failure leaves it off.
    if (!ctx->VhfStarted) {
        NTSTATUS status = VhfStart(ctx->Vhf);
        if (!NT_SUCCESS(status)) {
            return status;
        }
        ctx->VhfStarted = TRUE;
    }

    bool enabled = ImuWrite(ctx, ICM_PWR_MGMT0, ICM_ACCEL_GYRO_LOW_NOISE);
    ctx->GyroEnabledAt = KeQueryInterruptTimePrecise(&counter);
    if (!enabled) {
        ImuPowerOff(ctx); // The register write might have reached the device.
        return STATUS_IO_DEVICE_ERROR;
    }

    WdfWaitLockAcquire(ctx->Lock, NULL);
    ImuResetReports(ctx);
    ImuSetRunning(ctx, TRUE);
    // One poll after the gyro has started gives a first sample and the
    // ready status. It keeps going only if a sensor has reporting on.
    // DisplayGate: with the display off, the chip goes off again and the
    // poll waits for the display (ImuDisplayChanged).
    if (VitaDisplayIsOn(&ctx->Display)) {
        WdfTimerStart(ctx->Timer, WDF_REL_TIMEOUT_IN_MS(max(ICM_GYRO_STARTUP_MS, IMU_DEFAULT_MS)));
    } else {
        ImuPowerOff(ctx);
    }
    WdfWaitLockRelease(ctx->Lock);
    return STATUS_SUCCESS;
}

NTSTATUS ImuD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target)
{
    IMU_CONTEXT *ctx = ImuGetContext(Device);
    UNREFERENCED_PARAMETER(Target);

    VHFOPERATIONHANDLE pending[ImuSensorCount];
    PHID_XFER_PACKET pendingPacket[ImuSensorCount];
    KIRQL irql;

    WdfWaitLockAcquire(ctx->Lock, NULL);
    ImuSetRunning(ctx, FALSE); // no request is held from here on
    ImuResetReports(ctx);
    KeAcquireSpinLock(&ctx->ReportsLock, &irql);
    ImuTakePending(ctx, pending, pendingPacket);
    KeReleaseSpinLock(&ctx->ReportsLock, irql);
    ImuCompletePending(ctx, pending, pendingPacket);
    WdfWaitLockRelease(ctx->Lock);
    WdfTimerStop(ctx->Timer, TRUE);
    ImuPowerOff(ctx);
    return STATUS_SUCCESS;
}

// DisplayGate (VitaDisplayGate.h). Off: the poll stopped, held requests
// answered, the ICM-42607 off (PWR_MGMT0 = 0). On: the chip back in
// low-noise mode, the gyro's start-up time, then the same first poll as
// after D0 entry. PASSIVE_LEVEL, no lock held.
static VOID ImuDisplayChanged(PVOID Context, BOOLEAN DisplayOn)
{
    IMU_CONTEXT *ctx = Context;
    VHFOPERATIONHANDLE pending[ImuSensorCount];
    PHID_XFER_PACKET pendingPacket[ImuSensorCount];
    ULONG64 counter;
    KIRQL irql;

    if (!DisplayOn) {
        WdfTimerStop(ctx->Timer, TRUE);
        WdfWaitLockAcquire(ctx->Lock, NULL);
        if (ctx->Running) {
            KeAcquireSpinLock(&ctx->ReportsLock, &irql);
            ImuTakePending(ctx, pending, pendingPacket);
            KeReleaseSpinLock(&ctx->ReportsLock, irql);
            ImuCompletePending(ctx, pending, pendingPacket);
            ImuResetReports(ctx);
            ImuPowerOff(ctx);
        }
        WdfWaitLockRelease(ctx->Lock);
        return;
    }

    WdfWaitLockAcquire(ctx->Lock, NULL);
    if (ctx->Running) {
        (void)ImuWrite(ctx, ICM_PWR_MGMT0, ICM_ACCEL_GYRO_LOW_NOISE);
        ctx->GyroEnabledAt = KeQueryInterruptTimePrecise(&counter);
        ImuResetReports(ctx);
        WdfTimerStart(ctx->Timer, WDF_REL_TIMEOUT_IN_MS(max(ICM_GYRO_STARTUP_MS, IMU_DEFAULT_MS)));
    }
    WdfWaitLockRelease(ctx->Lock);
}

static bool ImuAboveThreshold(const IMU_INPUT *Current, const IMU_INPUT *Sent, USHORT Threshold)
{
    for (ULONG i = 0; i < ICM_AXES; ++i) {
        int delta = Current->Axes[i] - Sent->Axes[i];
        if (delta >= Threshold || delta <= -(int)Threshold) {
            return true;
        }
    }
    return false;
}

static VOID ImuPublish(IMU_CONTEXT *Ctx, IMU_SENSOR *Sensor, const IMU_FEATURE *Feature,
                       const int16_t Axes[ICM_AXES])
{
    IMU_INPUT report = {Feature->Id, IMU_STATE_READY, IMU_EVENT_DATA_UPDATED, {0}};
    KIRQL irql;

    RtlCopyMemory(report.Axes, Axes, sizeof(report.Axes));
    KeAcquireSpinLock(&Ctx->ReportsLock, &irql);
    Sensor->Latest = report;
    Sensor->Feature.State = IMU_STATE_READY;
    KeReleaseSpinLock(&Ctx->ReportsLock, irql);

    if (Feature->Reporting != IMU_REPORT_NONE &&
        (Feature->Reporting == IMU_REPORT_ALL || !Sensor->HaveSent ||
         ImuAboveThreshold(&report, &Sensor->Sent, Feature->Sensitivity))) {
        HID_XFER_PACKET packet = {(PUCHAR)&report, sizeof(report), Feature->Id};
        if (NT_SUCCESS(VhfReadReportSubmit(Ctx->Vhf, &packet))) {
            Sensor->Sent = report;
            Sensor->HaveSent = TRUE;
        }
    }
}

VOID ImuPoll(WDFTIMER Timer)
{
    WDFDEVICE device = WdfTimerGetParentObject(Timer);
    IMU_CONTEXT *ctx = ImuGetContext(device);
    IMU_FEATURE settings[ImuSensorCount];
    VHFOPERATIONHANDLE pending[ImuSensorCount];
    PHID_XFER_PACKET pendingPacket[ImuSensorCount];
    bool due[ImuSensorCount] = {false};
    bool sampled[ImuSensorCount] = {false};
    bool readNeeded = false;
    bool rearm = false;
    UCHAR bytes[ImuSensorCount * ICM_VECTOR_BYTES];
    ULONGLONG ticks;
    ULONGLONG now;
    ULONG64 counter;
    ULONG waitMs = IMU_MAX_MS;
    KIRQL irql;

    WdfWaitLockAcquire(ctx->Lock, NULL);
    if (!ctx->Running) {
        WdfWaitLockRelease(ctx->Lock); // D0 exit answered any held request
        return;
    }
    if (!VitaDisplayIsOn(&ctx->Display)) {
        // DisplayGate: the chip is off. Answer a request held just before
        // the display went off with the last sample, and stop.
        KeAcquireSpinLock(&ctx->ReportsLock, &irql);
        ImuTakePending(ctx, pending, pendingPacket);
        KeReleaseSpinLock(&ctx->ReportsLock, irql);
        ImuCompletePending(ctx, pending, pendingPacket);
        WdfWaitLockRelease(ctx->Lock);
        return;
    }

    // A set-feature or get-input-report can wake the poll right after D0
    // entry; the gyro output is not valid until its start-up time is over.
    ticks = KeQueryInterruptTimePrecise(&counter);
    if (ticks - ctx->GyroEnabledAt < ICM_GYRO_STARTUP_MS * 10000ULL) {
        ULONG left = ICM_GYRO_STARTUP_MS -
                     (ULONG)((ticks - ctx->GyroEnabledAt) / 10000);
        WdfTimerStart(Timer, WDF_REL_TIMEOUT_IN_MS(left));
        WdfWaitLockRelease(ctx->Lock);
        return;
    }

    KeAcquireSpinLock(&ctx->ReportsLock, &irql);
    for (ULONG i = 0; i < ImuSensorCount; ++i) {
        settings[i] = ctx->Sensors[i].Feature;
    }
    ImuTakePending(ctx, pending, pendingPacket);
    KeReleaseSpinLock(&ctx->ReportsLock, irql);

    // Per-sensor deadlines preserve the requested rates when they differ.
    now = ticks / 10000;
    ImuCheckMuted(device, ctx, now);
    for (ULONG i = 0; i < ImuSensorCount; ++i) {
        IMU_SENSOR *sensor = &ctx->Sensors[i];
        ULONG interval = settings[i].IntervalMs;

        if (settings[i].Reporting == IMU_REPORT_NONE) {
            // Nobody listening: read only for the first sample after D0
            // entry or for a held get-input-report, and do not keep the
            // timer running for this sensor.
            sensor->HaveSent = FALSE;
            sensor->Idle = TRUE;
            if (sensor->LastPollMs == 0 || pending[i] != NULL) {
                due[i] = true;
                readNeeded = true;
                sensor->LastPollMs = now;
            }
            continue;
        }

        rearm = true;
        ULONGLONG elapsed = now - sensor->LastPollMs;
        if (sensor->LastPollMs == 0 || sensor->Idle || elapsed >= interval) {
            due[i] = true;
            readNeeded = true;
            sensor->LastPollMs = now;
            waitMs = min(waitMs, interval);
        } else {
            waitMs = min(waitMs, interval - (ULONG)elapsed);
        }
        sensor->Idle = FALSE;
    }

    // Acceleration and angular velocity occupy contiguous data registers.
    if (readNeeded && ctx->Muted) {
        static const int16_t still[ImuSensorCount][ICM_AXES] = {IMU_MUTED_ACCEL, {0, 0, 0}};

        for (ULONG i = 0; i < ImuSensorCount; ++i) {
            if (due[i]) {
                ImuPublish(ctx, &ctx->Sensors[i], &settings[i], still[i]);
                sampled[i] = true;
            }
        }
        readNeeded = false; // the chip is left alone
    }
    if (readNeeded) {
        ++ctx->SpbReads;
    }
    if (readNeeded && ImuRead(ctx, ICM_ACCEL_DATA, bytes, sizeof(bytes))) {
        int16_t axes[ICM_AXES];

        if (due[ImuAccel] && IcmDecodeAcceleration(bytes, axes)) {
            ImuPublish(ctx, &ctx->Sensors[ImuAccel], &settings[ImuAccel], axes);
            sampled[ImuAccel] = true;
        }
        if (due[ImuGyro] && IcmDecodeAngularVelocity(bytes + ICM_VECTOR_BYTES, axes)) {
            ImuPublish(ctx, &ctx->Sensors[ImuGyro], &settings[ImuGyro], axes);
            sampled[ImuGyro] = true;
        }
    }
    ImuCompletePending(ctx, pending, pendingPacket);

    // A one-off read that failed is tried again, once a second, so a bus
    // error cannot leave an idle sensor without its first sample for good.
    for (ULONG i = 0; i < ImuSensorCount; ++i) {
        if (due[i] && !sampled[i] && settings[i].Reporting == IMU_REPORT_NONE) {
            ctx->Sensors[i].LastPollMs = 0;
            rearm = true; // waitMs is still IMU_MAX_MS unless a sensor is reporting
        }
    }

    // With no sensor reporting the timer stays stopped: ImuSetFeature and
    // ImuGetInput start it again when there is something to read.
    if (rearm) {
        // Muted, nothing changes: one look a second is enough to see the
        // switch go back on.
        WdfTimerStart(Timer, WDF_REL_TIMEOUT_IN_MS(ctx->Muted ? IMU_MUTE_CHECK_MS : waitMs));
    }
    if (!rearm || now - ctx->TraceMs >= IMU_TRACE_MS) {
        ImuTrace(device, ctx, rearm, now);
    }
    WdfWaitLockRelease(ctx->Lock);
}

VOID ImuCleanup(WDFOBJECT Object)
{
    IMU_CONTEXT *ctx = ImuGetContext((WDFDEVICE)Object);
    if (ctx->Vhf != NULL) {
        VhfDelete(ctx->Vhf, TRUE);
        ctx->Vhf = NULL;
    }
}

NTSTATUS ImuDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_TIMER_CONFIG timer;
    VHF_CONFIG vhf;
    WDFDEVICE device;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = ImuPrepareHardware;
    pnp.EvtDeviceReleaseHardware = ImuReleaseHardware;
    pnp.EvtDeviceD0Entry = ImuD0Entry;
    pnp.EvtDeviceD0Exit = ImuD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, IMU_CONTEXT);
    attributes.EvtCleanupCallback = ImuCleanup;
    NTSTATUS status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    IMU_CONTEXT *ctx = ImuGetContext(device);
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfWaitLockCreate(&attributes, &ctx->Lock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    KeInitializeSpinLock(&ctx->ReportsLock);
    for (ULONG i = 0; i < ImuSensorCount; ++i) {
        UCHAR id = (UCHAR)(IMU_ACCEL_REPORT_ID + i);
        ctx->Sensors[i].Feature = (IMU_FEATURE){id, IMU_PC_INTEGRATED, IMU_REPORT_NONE,
                                                IMU_POWER_D0, IMU_STATE_INITIALIZING,
                                                IMU_DEFAULT_MS, IMU_MIN_MS, 10};
    }
    ImuResetReports(ctx);
    WDF_TIMER_CONFIG_INIT(&timer, ImuPoll);
    timer.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    attributes.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfTimerCreate(&timer, &attributes, &ctx->Timer);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    VHF_CONFIG_INIT(&vhf, WdfDeviceWdmGetDeviceObject(device),
                    (USHORT)sizeof(ImuDescriptor), ImuDescriptor);
    vhf.VhfClientContext = ctx;
    vhf.EvtVhfAsyncOperationGetFeature = ImuGetFeature;
    vhf.EvtVhfAsyncOperationSetFeature = ImuSetFeature;
    vhf.EvtVhfAsyncOperationGetInputReport = ImuGetInput;
    return VhfCreate(&vhf, &ctx->Vhf);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, ImuDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}
