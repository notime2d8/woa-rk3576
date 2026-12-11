// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// VitaDisplayGate.h - console display on/off notifications for the RG Vita
// Pro polling drivers (vitarmi touch, vitapad gamepad, vitaacc motion,
// vitabatt battery).
//
// None of these devices sleeps on its own: each driver polls from a WDF
// timer and stays in D0, and Modern Standby sends it no Dx IRP. So with the
// screen off they keep polling, which keeps cores out of idle.
//
// GUID_CONSOLE_DISPLAY_STATE (0 off, 1 on, 2 dimmed) is the signal Modern
// Standby starts with. PoRegisterPowerSettingCallback calls back once at
// registration with the current value, then at every change, at
// PASSIVE_LEVEL. Dimmed counts as on.
//
// Off by default: the DWORD "DisplayGate" in the service's Parameters key
// (HKLM\SYSTEM\CurrentControlSet\Services\<service>\Parameters), read at
// PrepareHardware, so a change needs the device restarted. 0 or missing:
// the driver never registers and behaves exactly as before.
//
// Trace, in the device's "Device Parameters" key, <Prefix> being the
// driver's own (VitaTouch, VitaPad, VitaAcc, VitaBatt):
//   <Prefix>DisplayGate     0 off by setting, 1 registered, else the
//                           NTSTATUS PoRegisterPowerSettingCallback failed with
//   <Prefix>DisplayOffs     times the driver gated (display went off)
//   <Prefix>DisplayOns      times it restored (display came back)
//   <Prefix>DisplayState    the last state acted on: 0 off, 1 on
// Healthy: after each sleep and wake Offs and Ons both go up by one and are
// equal with the screen on, and DisplayState is 1.
//
// Usage: VitaDisplayGateRegister() at the end of a successful
// EvtDevicePrepareHardware (the driver's locks and timer exist),
// VitaDisplayGateUnregister() first thing in EvtDeviceReleaseHardware. The
// Changed callback runs with no driver lock held, so it may take the
// driver's wait lock and call WdfTimerStop(..., TRUE). DisplayOn is updated
// before Changed runs, so a poll that starts meanwhile already sees it.
#pragma once

#include <ntddk.h>
#include <wdf.h>

// {6FE69556-704A-47A0-8F24-C28D936FDA47}
static const GUID VitaGuidConsoleDisplayState =
    {0x6fe69556, 0x704a, 0x47a0, {0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47}};

typedef VOID VITA_DISPLAY_CHANGED(_In_ PVOID Context, _In_ BOOLEAN DisplayOn);

typedef struct _VITA_DISPLAY_GATE {
    PVOID Handle;
    VITA_DISPLAY_CHANGED *Changed;
    PVOID Context;
    WDFDEVICE Device;
    PCWSTR Prefix;
    volatile LONG DisplayOn;   // 1 unless a notification said off
    volatile LONG Offs;
    volatile LONG Ons;
} VITA_DISPLAY_GATE;

static __inline BOOLEAN VitaDisplayIsOn(_In_ VITA_DISPLAY_GATE *Gate)
{
    return InterlockedCompareExchange(&Gate->DisplayOn, 0, 0) != 0;
}

static __inline VOID VitaDisplayGateTraceOne(_In_ WDFKEY Key, _In_ PCWSTR Prefix, _In_ PCWSTR Name,
                                             _In_ ULONG Value)
{
    WCHAR buffer[48];
    UNICODE_STRING name;
    size_t i = 0;

    for (; Prefix[i] != L'\0' && i < ARRAYSIZE(buffer) - 1; ++i) {
        buffer[i] = Prefix[i];
    }
    for (size_t j = 0; Name[j] != L'\0' && i < ARRAYSIZE(buffer) - 1; ++j, ++i) {
        buffer[i] = Name[j];
    }
    buffer[i] = L'\0';
    RtlInitUnicodeString(&name, buffer);
    (VOID)WdfRegistryAssignULong(Key, &name, Value);
}

// PASSIVE_LEVEL. Registration, Status: the <Prefix>DisplayGate value.
static __inline VOID VitaDisplayGateTrace(_In_ VITA_DISPLAY_GATE *Gate, _In_ BOOLEAN Registration,
                                          _In_ ULONG Status)
{
    WDFKEY key;

    if (Gate->Device == NULL || Gate->Prefix == NULL ||
        !NT_SUCCESS(WdfDeviceOpenRegistryKey(Gate->Device, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE,
                                             WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        return;
    }
    if (Registration) {
        VitaDisplayGateTraceOne(key, Gate->Prefix, L"DisplayGate", Status);
    }
    VitaDisplayGateTraceOne(key, Gate->Prefix, L"DisplayOffs", (ULONG)Gate->Offs);
    VitaDisplayGateTraceOne(key, Gate->Prefix, L"DisplayOns", (ULONG)Gate->Ons);
    VitaDisplayGateTraceOne(key, Gate->Prefix, L"DisplayState", (ULONG)Gate->DisplayOn);
    WdfRegistryClose(key);
}

static __inline NTSTATUS VitaDisplayGateCallback(_In_ LPCGUID SettingGuid,
                                                 _In_reads_bytes_(ValueLength) PVOID Value,
                                                 _In_ ULONG ValueLength, _Inout_opt_ PVOID Context)
{
    VITA_DISPLAY_GATE *gate = (VITA_DISPLAY_GATE *)Context;
    LONG on;

    if (gate == NULL || Value == NULL || ValueLength < sizeof(ULONG) ||
        !IsEqualGUID(SettingGuid, &VitaGuidConsoleDisplayState)) {
        return STATUS_SUCCESS;
    }
    on = (*(const ULONG *)Value != 0) ? 1 : 0;
    if (InterlockedExchange(&gate->DisplayOn, on) != on) {
        InterlockedIncrement(on ? &gate->Ons : &gate->Offs);
        if (gate->Changed != NULL) {
            gate->Changed(gate->Context, (BOOLEAN)on);
        }
        VitaDisplayGateTrace(gate, FALSE, 0);
    }
    return STATUS_SUCCESS;
}

// The "DisplayGate" DWORD in the service's Parameters key; 0 if missing.
static __inline ULONG VitaDisplayGateSetting(_In_ WDFDEVICE Device)
{
    UNICODE_STRING name = RTL_CONSTANT_STRING(L"DisplayGate");
    WDFKEY key;
    ULONG value = 0;

    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(WdfDeviceGetDriver(Device), KEY_READ,
                                                       WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        if (!NT_SUCCESS(WdfRegistryQueryULong(key, &name, &value))) {
            value = 0;
        }
        WdfRegistryClose(key);
    }
    return value;
}

// Never fails the start: without the notification the driver polls as it
// always did. Returns TRUE if registered.
static __inline BOOLEAN VitaDisplayGateRegister(_Inout_ VITA_DISPLAY_GATE *Gate, _In_ WDFDEVICE Device,
                                                _In_ PCWSTR Prefix, _In_ VITA_DISPLAY_CHANGED *Changed,
                                                _In_ PVOID Context)
{
    NTSTATUS status;

    if (Gate->Handle != NULL) {
        return TRUE;
    }
    Gate->Device = Device;
    Gate->Prefix = Prefix;
    Gate->Changed = Changed;
    Gate->Context = Context;
    InterlockedExchange(&Gate->DisplayOn, 1);
    if (VitaDisplayGateSetting(Device) == 0) {
        VitaDisplayGateTrace(Gate, TRUE, 0);
        return FALSE;
    }
    status = PoRegisterPowerSettingCallback(WdfDeviceWdmGetDeviceObject(Device), &VitaGuidConsoleDisplayState,
                                            VitaDisplayGateCallback, Gate, &Gate->Handle);
    if (!NT_SUCCESS(status)) {
        Gate->Handle = NULL;
        InterlockedExchange(&Gate->DisplayOn, 1);
    }
    VitaDisplayGateTrace(Gate, TRUE, NT_SUCCESS(status) ? 1 : (ULONG)status);
    return NT_SUCCESS(status);
}

// Afterwards the driver behaves as without the gate: display on. Its D0
// entry starts the polling again if it was gated.
static __inline VOID VitaDisplayGateUnregister(_Inout_ VITA_DISPLAY_GATE *Gate)
{
    if (Gate->Handle != NULL) {
        PoUnregisterPowerSettingCallback(Gate->Handle);
        Gate->Handle = NULL;
    }
    InterlockedExchange(&Gate->DisplayOn, 1);
}
