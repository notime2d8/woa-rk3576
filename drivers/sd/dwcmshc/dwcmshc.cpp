/*++

Copyright (c) 2024 Mario Bălănică <mariobalanica02@gmail.com>
Copyright (c) Microsoft Corporation. All rights reserved.

SPDX-License-Identifier: MIT

Module Name:

    dwcmshc.cpp

Abstract:

    This file contains the code that interfaces with host controller.

Environment:

    Kernel mode only.

--*/

#include "precomp.h"
#pragma hdrstop

#include <acpiutil.hpp>
#include <sddef.h>

#include "trace.h"
#include "dwcmshc.tmh"

#include "dwcmshc.h"
#include "rk_mshc_soc.h"
#include "../../include/rk_soc_km.h"
#include <ntstrsafe.h>

#include "rockchip_ops.h"

//
// Configuration variables used by tracing macros.
//
BOOLEAN gCrashdumpMode = FALSE;
BOOLEAN gBreakOnError = FALSE;

//
// A driver wide log to track events not associated with a specific
// slot extension.
//
RECORDER_LOG DriverLogHandle = NULL;

//
// Platform data read from ACPI for each miniport instance.
//
static PLIST_ENTRY gPlatformInfoList;
static FAST_MUTEX gPlatformInfoListLock;

//
// sdport's own DriverUnload, chained from MshcDriverUnload.
//
static PDRIVER_UNLOAD gSdportDriverUnload;
static DRIVER_UNLOAD MshcDriverUnload;

static
VOID
MshcDriverUnload(
    _In_ PDRIVER_OBJECT DriverObject
    )
{
    if (gSdportDriverUnload != NULL) {
        gSdportDriverUnload(DriverObject);
    }

    WPP_CLEANUP(DriverObject);
}

//
// Supported controllers
//
static MSHC_PLATFORM_DRIVER_DATA SupportedPlatforms[] = {
    {
        {                                           // Info
            MshcPlatformRockchip,                       // Type
            { },                                        // Capabilities
        },
        {                                           // Operations
            MshcRockchipSetClock,                       // SetClock
            MshcRockchipSetVoltage,                     // SetVoltage
            MshcRockchipSetSignalingVoltage,            // SetSignalingVoltage
            MshcRockchipExecuteTuning                   // ExecuteTuning
        }
    }
};

#define MSHC_PLATFORM_INFO_LIST_DRIVER_EXT_ID (PVOID)1

//
// sdport reads two per-command flag tables, SdCmdFlags and SdAppCmdFlags,
// from <service key>\Parameters in SdPortInitialize; the INF writes them.
// A missing value leaves its table all zero, and sdport then refuses every
// device command the card's storage driver (sdstor) sends with
// STATUS_ACCESS_DENIED: no command has SDCMDF_VALID_FOR_MEMORY. On the slot
// Windows boots from that is bugcheck 0x7B INACCESSIBLE_BOOT_DEVICE, whatever
// the version of this driver. (RG Vita Pro, November 30 2026: an install
// script recreated Parameters with PowerShell's New-Item -Force, which
// empties an existing key.)
//
// So before sdport reads them, put the INF's tables back when either value
// is missing or isn't usable binary data, and record which ones in
// Parameters\CmdFlagsRepaired (bit 0 SdCmdFlags, bit 1 SdAppCmdFlags).
// Values that are present are left alone, and nothing is written when both
// are there. Not in crashdump mode, which runs at raised IRQL and doesn't
// read the registry.
//
// The tables below are the INF's (dwcmshc.inx, DWCMSHC_ServiceReg): pairs of
// command index and SDCMDF_* flags.
//
static const UCHAR MshcDefaultSdCmdFlags[] = {
    0x05, 0x01, 0x06, 0x01, 0x08, 0x11, 0x09, 0x19, 0x0A, 0x19, 0x0D, 0x11,
    0x10, 0x01, 0x11, 0x01, 0x12, 0x01, 0x17, 0x01, 0x18, 0x05, 0x19, 0x05,
    0x1A, 0x01, 0x1B, 0x01, 0x1C, 0x01,
    0x20, 0x05, 0x21, 0x05, 0x26, 0x05,
    0x2A, 0x01,
    0x34, 0x02, 0x35, 0x02,
    0x37, 0x01, 0x38, 0x01,
    0x22, 0x01, 0x23, 0x05, 0x24, 0x01, 0x25, 0x01,
};

static const UCHAR MshcDefaultSdAppCmdFlags[] = {
    0x06, 0x01, 0x0D, 0x01, 0x16, 0x01, 0x17, 0x01, 0x33, 0x01,
    0x12, 0x01, 0x19, 0x01, 0x1A, 0x01, 0x26, 0x01, 0x2B, 0x01,
    0x2C, 0x01, 0x2D, 0x01, 0x2E, 0x01, 0x2F, 0x01, 0x30, 0x01, 0x31, 0x01,
};

//
// TRUE if ValueName under Key holds REG_BINARY data of a whole number of
// (command, flags) pairs.
//
INIT_CODE_SEG
static
BOOLEAN
MshcCommandFlagsPresent(
    _In_ HANDLE Key,
    _In_ PCWSTR ValueName
    )
{
    struct {
        KEY_VALUE_PARTIAL_INFORMATION Info;
        UCHAR Room[16];
    } Value;
    UNICODE_STRING Name;
    ULONG Length = 0;
    NTSTATUS Status;

    RtlZeroMemory(&Value, sizeof(Value));
    RtlInitUnicodeString(&Name, ValueName);

    //
    // A table longer than the buffer comes back as STATUS_BUFFER_OVERFLOW
    // with Type and DataLength filled in, which is all that is checked.
    //
    Status = ZwQueryValueKey(Key, &Name, KeyValuePartialInformation, &Value, sizeof(Value), &Length);
    if (!NT_SUCCESS(Status) && (Status != STATUS_BUFFER_OVERFLOW)) {
        return FALSE;
    }

    return (Value.Info.Type == REG_BINARY) &&
           (Value.Info.DataLength >= 2) &&
           ((Value.Info.DataLength % 2) == 0);
}

INIT_CODE_SEG
static
VOID
MshcEnsureSdportCommandFlags(
    _In_ PUNICODE_STRING RegistryPath
    )
{
    static const struct {
        PCWSTR Name;
        const UCHAR *Data;
        ULONG Size;
    } Tables[] = {
        { L"SdCmdFlags", MshcDefaultSdCmdFlags, sizeof(MshcDefaultSdCmdFlags) },
        { L"SdAppCmdFlags", MshcDefaultSdAppCmdFlags, sizeof(MshcDefaultSdAppCmdFlags) },
    };
    OBJECT_ATTRIBUTES Attributes;
    UNICODE_STRING Name;
    HANDLE ServiceKey = NULL;
    HANDLE ParametersKey = NULL;
    ULONG Repaired = 0;
    ULONG Index;
    NTSTATUS Status;

    if ((RegistryPath == NULL) || (RegistryPath->Length == 0)) {
        return;
    }

    InitializeObjectAttributes(
        &Attributes,
        RegistryPath,
        OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
        NULL,
        NULL);

    Status = ZwOpenKey(&ServiceKey, KEY_READ, &Attributes);
    if (!NT_SUCCESS(Status)) {
        return;
    }

    RtlInitUnicodeString(&Name, L"Parameters");
    InitializeObjectAttributes(
        &Attributes,
        &Name,
        OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
        ServiceKey,
        NULL);

    Status = ZwCreateKey(
        &ParametersKey,
        KEY_QUERY_VALUE | KEY_SET_VALUE,
        &Attributes,
        0,
        NULL,
        REG_OPTION_NON_VOLATILE,
        NULL);

    if (NT_SUCCESS(Status)) {
        for (Index = 0; Index < ARRAYSIZE(Tables); Index++) {
            if (MshcCommandFlagsPresent(ParametersKey, Tables[Index].Name)) {
                continue;
            }

            RtlInitUnicodeString(&Name, Tables[Index].Name);
            Status = ZwSetValueKey(
                ParametersKey,
                &Name,
                0,
                REG_BINARY,
                (PVOID)Tables[Index].Data,
                Tables[Index].Size);

            if (NT_SUCCESS(Status)) {
                Repaired |= 1UL << Index;
            }
        }

        if (Repaired != 0) {
            RtlInitUnicodeString(&Name, L"CmdFlagsRepaired");
            (VOID)ZwSetValueKey(ParametersKey, &Name, 0, REG_DWORD, &Repaired, sizeof(Repaired));

            MSHC_LOG_ERROR(
                DriverLogHandle,
                NULL,
                "Parameters lacked sdport command flags; restored the INF tables (mask 0x%x)",
                Repaired);
        }

        ZwClose(ParametersKey);
    }

    ZwClose(ServiceKey);
}

_Use_decl_annotations_
INIT_CODE_SEG
NTSTATUS
DriverEntry(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath
    )
{
    NTSTATUS Status;

    //
    // Crashdump stack will call DriverEntry at IRQL >= DISPATCH_LEVEL,
    // which is not possible to initialize WPP at by design, among other things.
    //
    if (KeGetCurrentIrql() >= DISPATCH_LEVEL) {
        gCrashdumpMode = TRUE;
    } else {
        ExInitializeDriverRuntime(0);

        //
        // Allocate a driver extension for the list of platform infos, so it can be
        // conveniently accessed from crashdump mode as well.
        //
        Status = IoAllocateDriverObjectExtension(
            DriverObject,
            MSHC_PLATFORM_INFO_LIST_DRIVER_EXT_ID,
            sizeof(LIST_ENTRY),
            (PVOID *)&gPlatformInfoList);

        if (!NT_SUCCESS(Status)) {
            MSHC_LOG_ERROR(
                DriverLogHandle,
                NULL,
                "Failed to allocate driver extension. Status: %!STATUS!",
                Status);
            return Status;
        }

        InitializeListHead(gPlatformInfoList);

        ExInitializeFastMutex(&gPlatformInfoListLock);

        //
        // After WPP is enabled for the driver project, WPP creates a default log.
        // The buffer size of the default log to which WPP prints is 4096 bytes.
        // For a debug build, the buffer is 24576 bytes.
        //
        WPP_INIT_TRACING(DriverObject, RegistryPath);

        //
        // If the default log buffer fails to allocate, trace messages are
        // sent to the WPP but can't be recorded through IFR.
        //
        if (WppRecorderIsDefaultLogAvailable()) {
            RECORDER_CONFIGURE_PARAMS recorderConfig;
            RECORDER_CONFIGURE_PARAMS_INIT(&recorderConfig);
            WppRecorderConfigure(&recorderConfig);
            DriverLogHandle = WppRecorderLogGetDefault();
        }

#if DBG
        //
        // Enable verbose/trace messages only for debug builds.
        //
        WPP_CONTROL(WPP_BIT_DEFAULT).AutoLogVerboseEnabled = TRUE;
        WPP_CONTROL(WPP_BIT_ENTEREXIT).AutoLogVerboseEnabled = TRUE;
#endif

        //
        // Before SdPortInitialize reads them.
        //
        MshcEnsureSdportCommandFlags(RegistryPath);
    }

    MSHC_LOG_TRACE(
        DriverLogHandle,
        NULL,
        "DriverObject:0x%p",
        DriverObject);

    SDPORT_INITIALIZATION_DATA InitializationData;

    RtlZeroMemory(&InitializationData, sizeof(InitializationData));
    InitializationData.StructureSize = sizeof(InitializationData);

    //
    // Initialize the entry points/callbacks for the miniport interface.
    //
    InitializationData.GetSlotCount = MshcGetSlotCount;
    InitializationData.GetSlotCapabilities = MshcGetSlotCapabilities;
    InitializationData.Initialize = MshcSlotInitialize;
    InitializationData.IssueBusOperation = MshcSlotIssueBusOperation;
    InitializationData.GetCardDetectState = MshcSlotGetCardDetectState;
    InitializationData.GetWriteProtectState = MshcSlotGetWriteProtectState;
    InitializationData.Interrupt = MshcSlotInterrupt;
    InitializationData.IssueRequest = MshcSlotIssueRequest;
    InitializationData.GetResponse = MshcSlotGetResponse;
    InitializationData.ToggleEvents = MshcSlotToggleEvents;
    InitializationData.ClearEvents = MshcSlotClearEvents;
    InitializationData.RequestDpc = MshcRequestDpc;
    InitializationData.SaveContext = MshcSaveContext;
    InitializationData.RestoreContext = MshcRestoreContext;
    InitializationData.PowerControlCallback = MshcPoFxPowerControlCallback;
    InitializationData.Cleanup = MshcCleanup;

    InitializationData.PrivateExtensionSize = sizeof(MSHC_EXTENSION);
    InitializationData.CrashdumpSupported = TRUE;

    //
    // Hook up the IRP dispatch routines.
    //
    Status = SdPortInitialize(DriverObject, RegistryPath, &InitializationData);
    if (NT_SUCCESS(Status) && !gCrashdumpMode) {
        //
        // sdport installs its own unload routine (SdhostUnload).  Run it,
        // then tear WPP down, once the image is really going away.
        //
        gSdportDriverUnload = DriverObject->DriverUnload;
        DriverObject->DriverUnload = MshcDriverUnload;
    }

    if (!NT_SUCCESS(Status)) {
        MSHC_LOG_ERROR(
            DriverLogHandle,
            NULL,
            "SdPortInitialize() failed. Status: %!STATUS!",
            Status);

        if (!gCrashdumpMode) {
            WPP_CLEANUP(DriverObject);
        }
    }

    return Status;
}

//
// sdport DDI callbacks
//

_Use_decl_annotations_
NTSTATUS
MshcGetSlotCount(
    _In_ PSD_MINIPORT Miniport,
    _Out_ PUCHAR SlotCount
    )
{
    NTSTATUS Status;

    MSHC_LOG_ENTER(DriverLogHandle, NULL, "()");

    // Don't expect this to be called in crashdump mode!
    NT_ASSERT(!gCrashdumpMode);

    switch (Miniport->ConfigurationInfo.BusType) {
    case SdBusTypeAcpi:
        //
        // Only support a single slot.
        // Oh, also, sdport crashes with any other value.
        //
        *SlotCount = 1;

        Status = MshcMiniportInitialize(Miniport);
        break;

    default:
        *SlotCount = 0;
        Status = STATUS_INVALID_PARAMETER;
        break;
    }

    MSHC_LOG_EXIT(DriverLogHandle, NULL, "()");
    return Status;
}

_Use_decl_annotations_
VOID
MshcGetSlotCapabilities(
    _In_ PVOID PrivateExtension,
    _Out_ PSDPORT_CAPABILITIES Capabilities
    )
{
    PMSHC_EXTENSION MshcExtension;

    MshcExtension = (PMSHC_EXTENSION)PrivateExtension;
    RtlCopyMemory(Capabilities,
                  &MshcExtension->Capabilities,
                  sizeof(MshcExtension->Capabilities));
}

//
// Error log (see ErrLog in dwcmshc.h).  Any IRQL.
//
static
VOID
MshcErrLogAdd(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ ULONG Kind,
    _In_ ULONG Cmd,
    _In_ ULONG Arg,
    _In_ ULONG Status
    )
{
    LONG Slot = (InterlockedIncrement(&MshcExtension->ErrLog.Next) - 1) & 15;

    MshcExtension->ErrLog.Ring[Slot].UptimeMs = (ULONG)(KeQueryInterruptTime() / 10000ULL);
    MshcExtension->ErrLog.Ring[Slot].Kind = Kind;
    MshcExtension->ErrLog.Ring[Slot].Cmd = Cmd;
    MshcExtension->ErrLog.Ring[Slot].Arg = Arg;
    MshcExtension->ErrLog.Ring[Slot].Status = Status;
    MshcExtension->ErrLog.Ring[Slot].Errors = MshcExtension->CurrentErrors;
    MshcExtension->ErrLog.Ring[Slot].Rintsts =
        (MshcExtension->BaseAddress != NULL) ? MshcReadRegister(MshcExtension, MSHC_RINTSTS) : 0;
    MshcExtension->ErrLog.Ring[Slot].ClockKhz = MshcExtension->BusFrequencyKhz;
}

//
// Request watchdog (defined before MshcSlotIssueRequest).
//
static VOID MshcWatchdogInit(_In_ PMSHC_EXTENSION MshcExtension);
static VOID MshcWatchdogStop(_In_ PMSHC_EXTENSION MshcExtension);

_Use_decl_annotations_
NTSTATUS
MshcSlotInitialize(
    _In_ PVOID PrivateExtension,
    _In_ PHYSICAL_ADDRESS PhysicalBase,
    _In_ PVOID VirtualBase,
    _In_ ULONG Length,
    _In_ BOOLEAN CrashdumpMode
    )
{
    NTSTATUS Status;
    PMSHC_EXTENSION MshcExtension;
    PSD_MINIPORT Miniport;
    PDEVICE_OBJECT MiniportFdo;
    PMSHC_PLATFORM_CAPABILITIES PlatformCapabilities;
    PMSHC_PLATFORM_DRIVER_DATA PlatformDriverData;
    PSDPORT_CAPABILITIES Capabilities;
    ULONG HconReg;

    MSHC_LOG_ENTER(DriverLogHandle, NULL, "()");

    MSHC_LOG_INFO(
        DriverLogHandle,
        NULL,
        "PhysicalBase:0x%p, VirtualBase:0x%p, Length:%lu, CrashdumpMode:%!bool!",
        PVOID(PhysicalBase.LowPart),
        VirtualBase,
        Length,
        CrashdumpMode);

    Status = STATUS_SUCCESS;

    MshcExtension = (PMSHC_EXTENSION)PrivateExtension;
    Miniport = MINIPORT_FROM_SLOTEXT(PrivateExtension);
    MiniportFdo = (PDEVICE_OBJECT)Miniport->ConfigurationInfo.DeviceObject;
    PlatformCapabilities = NULL;

    //
    // Initialize the MSHC_EXTENSION register space.
    //
    MshcExtension->PhysicalAddress = (PVOID)PhysicalBase.QuadPart;
    MshcExtension->BaseAddress = VirtualBase;
    MshcExtension->IsSdio = (BOOLEAN)(RkMshcSocIsSdioBase((ULONGLONG)PhysicalBase.QuadPart) != 0);

    //
    // Check whether the driver is in crashdump mode.
    //
    if (!CrashdumpMode) {
        // Initialize IFR log for this slot.
        MshcLogInit(MshcExtension);

        // Allocate a work item for commands with busy signaling.
        MshcExtension->CompleteRequestBusyWorkItem = IoAllocateWorkItem(MiniportFdo);

        // Initialize the DPC that handles local request completions.
        KeInitializeDpc(&MshcExtension->LocalRequestDpc, MshcLocalRequestDpc, MshcExtension);

        // Registry breadcrumbs: SdioDiag (Wi-Fi bring-up) or SdDiag.
        {
            LARGE_INTEGER Frequency;

            (VOID)KeQueryPerformanceCounter(&Frequency);
            MshcExtension->Xfer.TickFrequency = Frequency.QuadPart;
        }
        MshcSdioDiagInit(MshcExtension, MiniportFdo);

        // Live bus state record (BusState\<base>), best effort.
        MshcBusStateInit(MshcExtension, MiniportFdo);

        // Request watchdog (on unless Parameters\RequestWatchdog is 0).
        MshcWatchdogInit(MshcExtension);

        // Card clock cap for this slot, Parameters\MaxClockKhz<base>.
        MshcExtension->MaxClockKhz = MshcReadParameter(
            RkMshcSocIsSdioBase((ULONGLONG)PhysicalBase.QuadPart) ?
                L"MaxClockKhz2A320000" : L"MaxClockKhz2A310000",
            0);
        if ((MshcExtension->MaxClockKhz != 0) && (MshcExtension->MaxClockKhz < 400)) {
            MshcExtension->MaxClockKhz = 400;
        }

    } else {
        //
        // Recover platform data list from normal driver image still in memory.
        //
        if (gPlatformInfoList == NULL) {
            //
            // sdport saves most of the previous miniport configuration data,
            // including a pointer to its FDO.
            //
            if (MiniportFdo != NULL) {
                gPlatformInfoList = (PLIST_ENTRY)IoGetDriverObjectExtension(
                    MiniportFdo->DriverObject,
                    MSHC_PLATFORM_INFO_LIST_DRIVER_EXT_ID);
            }

            if (gPlatformInfoList == NULL) {
                Status = STATUS_DEVICE_CONFIGURATION_ERROR;
                NT_ASSERTMSG("Normal driver context lost!", FALSE);
                goto Exit;
            }
        }
    }

    //
    // Process platform info.
    //
    if (!CrashdumpMode) {
        ExAcquireFastMutex(&gPlatformInfoListLock);
    }

    for (PLIST_ENTRY Entry = gPlatformInfoList->Flink;
         Entry != gPlatformInfoList;
         Entry = Entry->Flink) {
        PMSHC_PLATFORM_INFO_LIST_ENTRY PlatformInfoEntry =
            CONTAINING_RECORD(Entry, MSHC_PLATFORM_INFO_LIST_ENTRY, ListEntry);

        if (PlatformInfoEntry->MiniportFdo != MiniportFdo) {
            continue;
        }

        MshcExtension->PlatformInfo = &PlatformInfoEntry->PlatformInfo;
        PlatformCapabilities = &MshcExtension->PlatformInfo->Capabilities;

        //
        // If FIFO depth was not supplied, try to determine it from hardware.
        // RX_WMark is FIFO_DEPTH - 1 at power-on, though it may have been
        // clobbered by early firmware.
        //
        if (PlatformCapabilities->FifoDepth == 0) {
            ULONG Fifoth = MshcReadRegister(MshcExtension, MSHC_FIFOTH);

            PlatformCapabilities->FifoDepth =
                ((Fifoth & MSHC_FIFOTH_RX_WMARK_MASK) >> MSHC_FIFOTH_RX_WMARK_SHIFT) + 1;
        }
    }

    //
    // Work from a private copy from here on (see PlatformInfoCopy).
    //
    if (PlatformCapabilities != NULL) {
        RtlCopyMemory(&MshcExtension->PlatformInfoCopy,
                      MshcExtension->PlatformInfo,
                      sizeof(MSHC_PLATFORM_INFO));
        MshcExtension->PlatformInfo = &MshcExtension->PlatformInfoCopy;
        PlatformCapabilities = &MshcExtension->PlatformInfo->Capabilities;

        //
        // IsSdio comes from the controller's address. On the RG Vita Pro
        // that controller is the TF2 card slot, which the firmware marks
        // "no-sdio": treat it as an SD slot (no SDIO breadcrumbs, which
        // flush the SYSTEM hive several times a second, and clock
        // auto-gating on). Its card clock is still CCLK_SRC_SDIO (the
        // RkMshcSocTable entry for its base).
        //
        if (MshcExtension->IsSdio && PlatformCapabilities->NoSdio) {
            MshcExtension->IsSdio = FALSE;
        }
    }

    if (!CrashdumpMode) {
        ExReleaseFastMutex(&gPlatformInfoListLock);
    }

    if (PlatformCapabilities == NULL) {
        Status = STATUS_DEVICE_CONFIGURATION_ERROR;
        MSHC_LOG_ERROR(
            MshcExtension->LogHandle,
            MshcExtension,
            "Platform info not found!");
        goto Exit;
    }

    //
    // Which SoC, which controller (rk_mshc_soc.h): the HID found at
    // MshcMiniportInitialize and this register base. Refuse a pair the
    // table does not know: its clock select would be a guess, and on
    // another SoC the guess can be DRAM.
    //
    MshcExtension->RkMshc = NULL;
    if (MshcExtension->PlatformInfo->RkHid < RK_MSHC_SOC_HID_COUNT) {
        MshcExtension->RkMshc = RkMshcSocFind(
            RkMshcSocHids[MshcExtension->PlatformInfo->RkHid],
            (ULONGLONG)PhysicalBase.QuadPart);
    }
    if (MshcExtension->RkMshc == NULL) {
        Status = STATUS_NOT_SUPPORTED;
        MSHC_LOG_ERROR(
            MshcExtension->LogHandle,
            MshcExtension,
            "Controller at 0x%p is not one this driver knows for its HID",
            PVOID(PhysicalBase.QuadPart));
        if (!CrashdumpMode) {
            WCHAR Text[160];

            (VOID)RtlStringCchPrintfW(Text, ARRAYSIZE(Text),
                L"dwcmshc: not started: %S at 0x%I64X is not an SD/SDIO "
                L"controller this driver knows; nothing outside its registers "
                L"was touched",
                (MshcExtension->PlatformInfo->RkHid < RK_MSHC_SOC_HID_COUNT) ?
                    RkMshcSocHids[MshcExtension->PlatformInfo->RkHid] : "?",
                PhysicalBase.QuadPart);
            RkSocLogRefusal(MiniportFdo, STATUS_NOT_SUPPORTED, Text);
        }
        goto Exit;
    }
    MshcExtension->IsSdio = (BOOLEAN)(MshcExtension->RkMshc->IsSdio != 0);

    //
    // Get supported platform operations.
    // This has to be part of the slot extension rather than the global
    // platform info, because that is shared between the normal/crashdump
    // driver images while function pointers are specific to the current image.
    //
    PlatformDriverData = MshcGetPlatformDriverData(MshcExtension->PlatformInfo->Type);
    if (PlatformDriverData == NULL) {
        Status = STATUS_NOT_SUPPORTED;
        MSHC_LOG_ERROR(DriverLogHandle, NULL, "Failed to get platform driver data!");
        goto Exit;
    }
    MshcExtension->PlatformOperations = &PlatformDriverData->Operations;

    //
    // Get IP core version.
    //
    MshcExtension->CoreVersion = MshcReadRegister(MshcExtension, MSHC_VERID);

    MSHC_LOG_INFO(
        MshcExtension->LogHandle,
        MshcExtension,
        "MSHC Core Version: %lx",
        MshcExtension->CoreVersion);

    //
    // Initialize host capabilities.
    //
    Capabilities = (PSDPORT_CAPABILITIES) &MshcExtension->Capabilities;
    HconReg = MshcReadRegister(MshcExtension, MSHC_HCON);

    Capabilities->SpecVersion = 3;
    Capabilities->MaximumOutstandingRequests = 1;

    Capabilities->MaximumBlockSize = 0xFFFF;
    Capabilities->MaximumBlockCount = 0xFFFF;

    //
    // RK3576 sdmmc and sdio both report a 32-bit IDMAC (mainline Linux:
    // "IDMAC supports 32-bit address mode", Version ID 270a).
    //
    // Address64Bit = 0 is what keeps the IDMAC below 4 GiB, and the board
    // has RAM above it (4 GB from 0x40000000).  sdport
    // (SdhostInitializeScatterGatherDma, 10.0.22621.608) asks IoGetDmaAdapter
    // for a version 3 scatter/gather bus master with Dma32BitAddresses set,
    // Dma64BitAddresses = Address64Bit and DmaAddressWidth 32, and maps every
    // transfer with BuildScatterGatherList, so the HAL double-buffers any
    // page above 4 GiB through its map registers.  The descriptor table is
    // AllocateCommonBuffer of the same adapter, so it is below 4 GiB too.
    // The builder still refuses an element past 4 GiB rather than truncate it.
    //
    // Cache maintenance is the HAL's as well: the controllers are _CCA 0 in
    // the DSDT, so the adapter is not coherent, the common buffer is mapped
    // uncached (sdport passes CacheEnabled FALSE), and sdport's
    // FlushAdapterBuffers/PutScatterGatherList do the flushes and
    // invalidates around each transfer.
    //
    ULONG DmaInterface = (HconReg & MSHC_HCON_DMA_INTERFACE_MASK) >> MSHC_HCON_DMA_INTERFACE_SHIFT;
    switch (DmaInterface) {
    case MSHC_HCON_DMA_INTERFACE_IDMAC:
        if ((HconReg & MSHC_HCON_ADDR_CONFIG_IDMAC64) == 0) {
            //
            // sdport allocates DmaDescriptorSize * NumberOfMapRegisters for
            // the table; see MshcIdmacCapacityFor for why that is enough.
            //
            Capabilities->DmaDescriptorSize = sizeof(MSHC_IDMAC_DESCRIPTOR);

            Capabilities->Supported.ScatterGatherDma = 1;
            Capabilities->Supported.Address64Bit = 0;
        } else {
            MSHC_LOG_WARN(
                MshcExtension->LogHandle,
                MshcExtension,
                "Unsupported 64-bit IDMAC");
        }
        break;

    default:
        MSHC_LOG_WARN(
            MshcExtension->LogHandle,
            MshcExtension,
            "Unsupported DMA interface: %d",
            DmaInterface);
        break;
    }

    Capabilities->AlignmentRequirement = sizeof(ULONG) - 1;

    //
    // How sdport (SdhostBuildTransfer, 10.0.22621.608) picks the transfer
    // method: scatter/gather DMA whenever ScatterGatherDma is set, except
    // that a transfer of PioTransferMaxThreshold bytes or less goes PIO when
    // UsePioForRead (reads) or UsePioForWrite (writes) is set.  So these
    // flags do not force PIO; with the threshold at 64 only the short
    // register reads (SCR, SD status, CMD6 switch status, CMD53 byte reads
    // of a few words) are PIO, and every block transfer is IDMAC.
    //
    // The SDIO controller keeps the same split: what the Wi-Fi driver moves
    // through CMD53 is padded to whole words (bcmwlsdio), and its bring-up
    // ran with this setting.
    //
    Capabilities->PioTransferMaxThreshold = 64;
    Capabilities->Flags.UsePioForRead = TRUE;
    Capabilities->Flags.UsePioForWrite = TRUE;

    Capabilities->Supported.AutoCmd12 = 1;
    Capabilities->Supported.AutoCmd23 = 0;

    Capabilities->BaseClockFrequencyKhz = PlatformCapabilities->ClockFrequency / 1000;

    if (PlatformCapabilities->BusWidth == 8) {
        Capabilities->Supported.BusWidth8Bit = 1;
    }

    if (PlatformCapabilities->SupportHighSpeed) {
        Capabilities->Supported.HighSpeed = 1;
    }

    if (PlatformCapabilities->SupportDdr50) {
        // XXX: DDR50 is broken in sdport.
        // Capabilities->Supported.DDR50 = 1;
    }

    if (PlatformCapabilities->SupportSdr50) {
        Capabilities->Supported.SDR50 = 1;
    }

    if (PlatformCapabilities->SupportSdr104) {
        Capabilities->Supported.SDR104 = 1;
    }

    if (PlatformCapabilities->SupportHs200) {
        Capabilities->Supported.HS200 = 1;
    }

    //
    // When set, this flag has no effect (i.e. no tuning is actually
    // requested) other than forcing the crashdump stack to use HS mode.
    //
    // From my (limited) testing, SDR50 works fine with any phase shift
    // value on Rockchip hardware, therefore tuning is not required.
    //
    Capabilities->Supported.TuningForSDR50 = 0;

    if (!PlatformCapabilities->No18vRegulator) {
        Capabilities->Supported.SignalingVoltage18V = 1;
    }

    Capabilities->Supported.Voltage18V = 0;
    Capabilities->Supported.Voltage30V = 0;
    Capabilities->Supported.Voltage33V = 1;

    Capabilities->Supported.DriverTypeA = 1;
    Capabilities->Supported.DriverTypeB = 1;
    Capabilities->Supported.DriverTypeC = 1;
    Capabilities->Supported.DriverTypeD = 1;

    Capabilities->Supported.Limit800mA = 1;
    Capabilities->Supported.Limit600mA = 1;
    Capabilities->Supported.Limit400mA = 1;
    Capabilities->Supported.Limit200mA = 1;

    //
    // Only support slot #0.
    //
    MshcExtension->SlotId = 0;

    //
    // The single active request.
    //
    MshcExtension->OutstandingRequest = NULL;

    //
    // Make sure to start from a fresh state.
    //
    MshcResetHost(MshcExtension, SdResetTypeAll);

Exit:
    //
    // WORKAROUND:
    // We can't return failure here (sdport will crash...), so keep track
    // of the extension state and do it in MshcSlotIssueBusOperation().
    //
    MshcExtension->Initialized = NT_SUCCESS(Status);

    MSHC_LOG_EXIT(DriverLogHandle, NULL, "()");

    return STATUS_SUCCESS;
}

//
// Diagnostic only: note what the bus operation that just ran left behind,
// for the BusState registry record (sdiodiag.cpp writes it from a work item).
// Four reads of this controller's own configuration registers (CLKDIV,
// CLKENA, CTYPE, UHS_REG: plain read/write registers, none clears on read)
// and one of the card clock's CRU register; no register write, no wait, no
// allocation, and nothing the driver acts on.  The registers are read only
// after the operations in which the driver has just accessed the controller
// itself, so the record never touches hardware at a moment the driver would
// not have.  Does nothing in crashdump mode or when the record is off.
//
static
VOID
MshcBusStateRecord(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ PSDPORT_BUS_OPERATION BusOperation,
    _In_ NTSTATUS Status
    )
{
    ULONG SourceHz = 0;
    ULONG CruClkSel = 0;
    ULONG Divider;
    BOOLEAN Changed = FALSE;
    BOOLEAN ReadBack = TRUE;

    if (gCrashdumpMode || (MshcExtension->Bus.WorkItem == NULL)) {
        return;
    }

    MshcExtension->Bus.LastOpType = (ULONG)BusOperation->Type;
    MshcExtension->Bus.LastOpStatus = (ULONG)Status;

    switch (BusOperation->Type) {
    case SdSetClock:
        MshcExtension->Bus.RequestedClockKhz = BusOperation->Parameters.FrequencyKhz;
        if (NT_SUCCESS(Status)) {
            InterlockedIncrement(&MshcExtension->Bus.ClockSets);
            Changed = TRUE;
        }
        break;

    case SdSetBusWidth:
        if (NT_SUCCESS(Status)) {
            InterlockedIncrement(&MshcExtension->Bus.WidthSets);
            Changed = TRUE;
        }
        break;

    case SdSetBusSpeed:
        MshcExtension->Bus.RequestedSpeed = (ULONG)BusOperation->Parameters.BusSpeed;
        if (NT_SUCCESS(Status)) {
            InterlockedIncrement(&MshcExtension->Bus.SpeedSets);
            Changed = TRUE;
        }
        break;

    case SdSetSignalingVoltage:
        MshcExtension->Bus.RequestedVoltage = (ULONG)BusOperation->Parameters.SignalingVoltage;
        if (NT_SUCCESS(Status)) {
            InterlockedIncrement(&MshcExtension->Bus.VoltageSwitches);
            Changed = TRUE;
        }
        break;

    case SdExecuteTuning:
        //
        // MshcExecuteTuning keeps the tuning counters itself, so a retune
        // after CRC errors (from MshcResetHost) is counted too.
        //
        if (NT_SUCCESS(Status)) {
            Changed = TRUE;
        }
        break;

    case SdResetHost:
    case SdSetVoltage:
        break;

    default:
        //
        // The driver does nothing for these, so neither does the record.
        //
        ReadBack = FALSE;
        break;
    }

    if (Changed) {
        InterlockedIncrement(&MshcExtension->Bus.Changes);
    }

    //
    // STATUS_NOT_SUPPORTED is this driver's answer to the operations it has
    // nothing to do for (SdResetHw, SdSetPower, SdSetDriveStrength...).
    //
    if (!NT_SUCCESS(Status) && (Status != STATUS_NOT_SUPPORTED)) {
        InterlockedIncrement(&MshcExtension->Bus.Failures);
        MshcExtension->Bus.LastFailedOpType = (ULONG)BusOperation->Type;
        MshcExtension->Bus.LastFailedOpStatus = (ULONG)Status;
    }

    if (!ReadBack) {
        MshcBusStateKick(MshcExtension);
        return;
    }

    //
    // The registers as they are now.
    //
    MshcExtension->Bus.Clkdiv = MshcReadRegister(MshcExtension, MSHC_CLKDIV);
    MshcExtension->Bus.Clkena = MshcReadRegister(MshcExtension, MSHC_CLKENA);
    MshcExtension->Bus.Ctype = MshcReadRegister(MshcExtension, MSHC_CTYPE);
    MshcExtension->Bus.UhsReg = MshcReadRegister(MshcExtension, MSHC_UHS_REG);

    //
    // The clock into the controller: from the CRU divider on Rockchip (the
    // driver's own RkCardClockHz is the same sum, done when it wrote the
    // register), otherwise the base clock the driver was told about.
    //
    if ((MshcExtension->PlatformOperations != NULL) &&
        (MshcExtension->PlatformOperations->SetClock == MshcRockchipSetClock) &&
        MshcRockchipReadCardClock(MshcExtension, &CruClkSel, &SourceHz)) {
        MshcExtension->Bus.CruValid = 1;
    } else {
        MshcExtension->Bus.CruValid = 0;
        SourceHz = 0;
        if (MshcExtension->Capabilities.BaseClockFrequencyKhz <= (MAXULONG / 1000)) {
            SourceHz = MshcExtension->Capabilities.BaseClockFrequencyKhz * 1000;
        }
    }
    MshcExtension->Bus.CruClkSel = CruClkSel;
    MshcExtension->Bus.SourceHz = SourceHz;

    //
    // Through the controller's divider 0 (CLKSRC is always 0 here): bypass
    // when 0, otherwise divide by twice its value.  No clock if the card
    // clock enable bit is off.
    //
    Divider = MshcExtension->Bus.Clkdiv & 0xFF;
    if ((MshcExtension->Bus.Clkena & MSHC_CLKENA_CCLK_ENABLE(MshcExtension->SlotId)) == 0) {
        MshcExtension->Bus.CardClockHz = 0;
    } else if (Divider == 0) {
        MshcExtension->Bus.CardClockHz = SourceHz;
    } else {
        MshcExtension->Bus.CardClockHz = SourceHz / (2 * Divider);
    }

    MshcBusStateKick(MshcExtension);
}

_Use_decl_annotations_
NTSTATUS
MshcSlotIssueBusOperation(
    _In_ PVOID PrivateExtension,
    _In_ PSDPORT_BUS_OPERATION BusOperation
    )
{
    PMSHC_EXTENSION MshcExtension;
    NTSTATUS Status;

    MshcExtension = (PMSHC_EXTENSION)PrivateExtension;

    // If SlotInitialize() failed, or Cleanup has run, it's not safe to continue...
    if (!MshcExtension->Initialized || MshcExtension->Shutdown) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    MSHC_LOG_ENTER(MshcExtension->LogHandle, MshcExtension, "()");

    MSHC_LOG_INFO(
        MshcExtension->LogHandle,
        MshcExtension,
        "Type:%!BUSOPERATIONTYPE!",
        BusOperation->Type);

    InterlockedIncrement(&MshcExtension->Diag.BusOps);
    MshcExtension->Diag.LastBusOpType = (ULONG)BusOperation->Type;
    if (BusOperation->Type == SdSetBusWidth) {
        MshcExtension->Diag.BusWidth = (ULONG)BusOperation->Parameters.BusWidth;
    }
    MshcSdioDiagKick(MshcExtension);

    Status = STATUS_NOT_SUPPORTED;

    switch (BusOperation->Type) {
    case SdResetHw:
        break;

    case SdResetHost:
        MSHC_LOG_INFO(
            MshcExtension->LogHandle,
            MshcExtension,
            "ResetType:%!RESETTYPE!",
            BusOperation->Parameters.ResetType);

        Status = MshcResetHost(
                    MshcExtension,
                    BusOperation->Parameters.ResetType);
        break;

    case SdSetClock:
        MSHC_LOG_INFO(
            MshcExtension->LogHandle,
            MshcExtension,
            "FrequencyKhz:%lu",
            BusOperation->Parameters.FrequencyKhz);

        Status = MshcSetClock(
                    MshcExtension,
                    BusOperation->Parameters.FrequencyKhz);
        break;

    case SdSetVoltage:
        MSHC_LOG_INFO(
            MshcExtension->LogHandle,
            MshcExtension,
            "Voltage:%!BUSVOLTAGE!",
            BusOperation->Parameters.Voltage);

        Status = MshcSetVoltage(
                    MshcExtension,
                    BusOperation->Parameters.Voltage);
        break;

    case SdSetPower:
        break;

    case SdSetBusWidth:
        MSHC_LOG_INFO(
            MshcExtension->LogHandle,
            MshcExtension,
            "BusWidth:%!BUSWIDTH!",
            BusOperation->Parameters.BusWidth);

        Status = MshcSetBusWidth(
                    MshcExtension,
                    BusOperation->Parameters.BusWidth);
        break;

    case SdSetBusSpeed:
        MSHC_LOG_INFO(
            MshcExtension->LogHandle,
            MshcExtension,
            "BusSpeed:%!BUSSPEED!",
            BusOperation->Parameters.BusSpeed);

        Status = MshcSetBusSpeed(MshcExtension, BusOperation->Parameters.BusSpeed);
        break;

    case SdSetSignalingVoltage:
        MSHC_LOG_INFO(
            MshcExtension->LogHandle,
            MshcExtension,
            "SignalingVoltage:%!SIGNALINGVOLTAGE!",
            BusOperation->Parameters.SignalingVoltage);

        Status = MshcSetSignalingVoltage(
                    MshcExtension,
                    BusOperation->Parameters.SignalingVoltage);
        break;

    case SdSetDriveStrength:
        break;

    case SdSetDriverType:
        break;

    case SdSetPresetValue:
        break;

    case SdSetBlockGapInterrupt:
        break;

    case SdExecuteTuning:
        Status = MshcExecuteTuning(MshcExtension);
        break;

    default:
        Status = STATUS_INVALID_PARAMETER;
        break;
    }

    //
    // Diagnostic only, after the operation: the BusState record, and a
    // second kick for the RegistryDiag breadcrumbs so they show the result
    // of this operation (the kick above ran before it).
    //
    MshcBusStateRecord(MshcExtension, BusOperation, Status);
    MshcSdioDiagKick(MshcExtension);

    MSHC_LOG_EXIT(MshcExtension->LogHandle, MshcExtension, "%!STATUS!", Status);
    return Status;
}

_Use_decl_annotations_
BOOLEAN
MshcSlotGetCardDetectState(
    _In_ PVOID PrivateExtension
    )
{
    PMSHC_EXTENSION MshcExtension;
    BOOLEAN Present;

    MshcExtension = (PMSHC_EXTENSION)PrivateExtension;

    if (MshcExtension->Shutdown || !MshcExtension->Initialized) {
        return FALSE;
    }

    MSHC_LOG_ENTER(MshcExtension->LogHandle, MshcExtension, "()");

    Present = MshcIsCardInserted(MshcExtension);

    InterlockedIncrement(&MshcExtension->ErrLog.CdQueries);
    if (!Present) {
        InterlockedIncrement(&MshcExtension->ErrLog.CdAbsent);
        MshcErrLogAdd(MshcExtension, 5, 0, 0, MshcReadRegister(MshcExtension, MSHC_CDETECT));
        MshcBusStateKick(MshcExtension);
    }
    if (!MshcExtension->ErrLog.CdKnown) {
        MshcExtension->ErrLog.CdKnown = TRUE;
        MshcExtension->ErrLog.CdLastPresent = Present;
    }

    if (MshcExtension->IsSdio) {
        InterlockedIncrement(&MshcExtension->Diag.CardDetectCalls);
        MshcSdioDiagKick(MshcExtension);
    }

    MSHC_LOG_EXIT(MshcExtension->LogHandle, MshcExtension, "%!bool!", Present);

    return Present;
}

_Use_decl_annotations_
BOOLEAN
MshcSlotGetWriteProtectState(
    _In_ PVOID PrivateExtension
    )
{
    PMSHC_EXTENSION MshcExtension;
    BOOLEAN WriteProtected;

    MshcExtension = (PMSHC_EXTENSION)PrivateExtension;

    if (MshcExtension->Shutdown || !MshcExtension->Initialized) {
        return FALSE;
    }

    MSHC_LOG_ENTER(MshcExtension->LogHandle, MshcExtension, "()");

    WriteProtected = MshcIsCardWriteProtected(MshcExtension);

    MSHC_LOG_EXIT(MshcExtension->LogHandle, MshcExtension, "%!bool!", WriteProtected);

    return WriteProtected;
}

_Use_decl_annotations_
BOOLEAN
MshcSlotInterrupt(
    _In_ PVOID PrivateExtension,
    _Out_ PULONG Events,
    _Out_ PULONG Errors,
    _Out_ PBOOLEAN CardChange,
    _Out_ PBOOLEAN SdioInterrupt,
    _Out_ PBOOLEAN Tuning
    )
{
    PMSHC_EXTENSION MshcExtension;
    PSDPORT_REQUEST Request;
    ULONG Rintsts;
    ULONG Idsts;
    ULONG Ctrl;
    BOOLEAN Handled;

    MshcExtension = (PMSHC_EXTENSION)PrivateExtension;

    //
    // After MshcCleanup (sdport disconnects the interrupt only after it), or
    // on a slot that never initialised, there is nothing to service: the
    // log and the platform info may be gone.
    //
    *Events = 0;
    *Errors = 0;
    *CardChange = FALSE;
    *SdioInterrupt = FALSE;
    *Tuning = FALSE;

    if (MshcExtension->Shutdown) {
        return FALSE;
    }

    if (!MshcExtension->Initialized) {
        if (MshcExtension->BaseAddress != NULL) {
            MshcWriteRegister(MshcExtension, MSHC_INTMASK, 0);
            MshcWriteRegister(MshcExtension, MSHC_RINTSTS, 0xFFFFFFFF);
        }
        return FALSE;
    }

    MSHC_LOG_ENTER(MshcExtension->LogHandle, MshcExtension, "()");

    //
    // Ideally we'd read MINTSTS here to ignore masked bits,
    // but that doesn't work well with RXDR/TXDR during PIO
    // transfers.
    //
    Rintsts = MshcReadRegister(MshcExtension, MSHC_RINTSTS);
    Idsts = MshcReadRegister(MshcExtension, MSHC_IDSTS);
    Ctrl = MshcReadRegister(MshcExtension, MSHC_CTRL);

    if (Idsts & (MSHC_IDINT_FBE | MSHC_IDINT_DUI | MSHC_IDINT_CES)) {
        InterlockedIncrement(&MshcExtension->Xfer.IdmacErrors);
        MshcExtension->Xfer.LastIdmacIdsts = Idsts;
    }

    if (Rintsts & MSHC_INT_ERROR) {
        MSHC_LOG_ERROR(
            MshcExtension->LogHandle,
            MshcExtension,
            "RINTSTS:0x%lx"
            " (EBE:%lu"
            "  ACD:%lu"
            "  SBE:%lu"
            "  HLE:%lu"
            "  FRUN:%lu"
            "  HTO:%lu"
            "  DRTO:%lu"
            "  RTO:%lu"
            "  DCRC:%lu"
            "  RCRC:%lu"
            "  RXDR:%lu"
            "  TXDR:%lu"
            "  DTO:%lu"
            "  CMD:%lu"
            "  RE:%lu"
            "  CD:%lu)",
            Rintsts,
            (Rintsts & MSHC_INT_EBE) != 0,
            (Rintsts & MSHC_INT_ACD) != 0,
            (Rintsts & MSHC_INT_SBE) != 0,
            (Rintsts & MSHC_INT_HLE) != 0,
            (Rintsts & MSHC_INT_FRUN) != 0,
            (Rintsts & MSHC_INT_HTO) != 0,
            (Rintsts & MSHC_INT_DRTO) != 0,
            (Rintsts & MSHC_INT_RTO) != 0,
            (Rintsts & MSHC_INT_DCRC) != 0,
            (Rintsts & MSHC_INT_RCRC) != 0,
            (Rintsts & MSHC_INT_RXDR) != 0,
            (Rintsts & MSHC_INT_TXDR) != 0,
            (Rintsts & MSHC_INT_DTO) != 0,
            (Rintsts & MSHC_INT_CMD) != 0,
            (Rintsts & MSHC_INT_RE) != 0,
            (Rintsts & MSHC_INT_CD) != 0);
    } else {
        MSHC_LOG_TRACE(
            MshcExtension->LogHandle,
            MshcExtension,
            "RINTSTS:0x%lx"
            " (ACD:%lu"
            "  RXDR:%lu"
            "  TXDR:%lu"
            "  DTO:%lu"
            "  CMD:%lu"
            "  CD:%lu)",
            Rintsts,
            (Rintsts & MSHC_INT_ACD) != 0,
            (Rintsts & MSHC_INT_RXDR) != 0,
            (Rintsts & MSHC_INT_TXDR) != 0,
            (Rintsts & MSHC_INT_DTO) != 0,
            (Rintsts & MSHC_INT_CMD) != 0,
            (Rintsts & MSHC_INT_CD) != 0);
    }

    if (Idsts & MSHC_IDINT_AIS) {
        MSHC_LOG_ERROR(
            MshcExtension->LogHandle,
            MshcExtension,
            "IDSTS:0x%lx"
            " (AIS:%lu"
            "  NIS:%lu"
            "  CES:%lu"
            "  DUI:%lu"
            "  FBE:%lu"
            "  RI:%lu"
            "  TI:%lu)",
            Idsts,
            (Idsts & MSHC_IDINT_AIS) != 0,
            (Idsts & MSHC_IDINT_NIS) != 0,
            (Idsts & MSHC_IDINT_CES) != 0,
            (Idsts & MSHC_IDINT_DUI) != 0,
            (Idsts & MSHC_IDINT_FBE) != 0,
            (Idsts & MSHC_IDINT_RI) != 0,
            (Idsts & MSHC_IDINT_TI) != 0);
    } else {
        MSHC_LOG_TRACE(
            MshcExtension->LogHandle,
            MshcExtension,
            "IDSTS:0x%lx"
            " (NIS:%lu"
            "  RI:%lu"
            "  TI:%lu)",
            Idsts,
            (Idsts & MSHC_IDINT_NIS) != 0,
            (Idsts & MSHC_IDINT_RI) != 0,
            (Idsts & MSHC_IDINT_TI) != 0);
    }

    *Events = 0;
    *Errors = 0;
    *CardChange = FALSE;
    *SdioInterrupt = FALSE;
    *Tuning = FALSE;

    //
    // If there aren't any events to handle or interrupt signals
    // are disabled, then we don't need to process anything.
    //
    if (!Rintsts && !Idsts || ((Ctrl & MSHC_CTRL_INT_ENABLE) == 0)) {
        MSHC_LOG_TRACE(MshcExtension->LogHandle, MshcExtension, "Spurious interrupt");
        return FALSE;
    }

    //
    // Acknowledge/clear interrupt status. Request completions will occur in
    // the port driver's slot completion DPC.
    //
    MshcAcknowledgeInterrupts(MshcExtension, Rintsts, Idsts);

    InterlockedIncrement(&MshcExtension->Xfer.Isrs);
    if ((Rintsts & MSHC_INT_DTO) &&
        (MshcExtension->Xfer.DmaIssueTick != 0) &&
        (MshcExtension->Xfer.DtoTick == 0)) {
        InterlockedExchange64(
            &MshcExtension->Xfer.DtoTick,
            KeQueryPerformanceCounter(NULL).QuadPart);
    }

    Request = (PSDPORT_REQUEST)InterlockedCompareExchangePointer(
                (PVOID volatile *)&MshcExtension->OutstandingRequest, NULL, NULL);
    if (Request != NULL) {
        if (Request->Command.Index == SDCMD_VOLTAGE_SWITCH) {
            //
            // HTO after CMD11 means the command has completed.
            //
            if (Rintsts & MSHC_INT_HTO) {
                Rintsts &= ~MSHC_INT_HTO;
                Rintsts |= MSHC_INT_CMD;
            }
        }
    }

    //
    // RXDR/TXDR can only be cleared after the data is transferred.
    // Mask them here to prevent an interrupt storm.
    //
    if (Rintsts & (MSHC_INT_RXDR | MSHC_INT_TXDR)) {
        MshcDisableInterrupts(MshcExtension, MSHC_INT_RXDR | MSHC_INT_TXDR, 0);
    }

    if (Rintsts & MSHC_INT_CD) {
        BOOLEAN Present = MshcIsCardInserted(MshcExtension);

        *CardChange = !MshcExtension->PlatformInfo->Capabilities.BrokenCd &&
                      !MshcExtension->PlatformInfo->Capabilities.NonRemovable;
        Rintsts &= ~MSHC_INT_CD;

        //
        // A detect edge that leaves the card where it was (present before,
        // present now) is a glitch on the line, not a card change: sdport
        // answers a change by setting the card up from scratch, and D: froze
        // in such a re-initialisation loop with no request failing.  Linux
        // waits 800 ms (card-detect-delay) and only checks the card is alive.
        //
        InterlockedIncrement(&MshcExtension->ErrLog.CdIrqs);
        if (*CardChange && MshcExtension->ErrLog.CdKnown &&
            (Present == MshcExtension->ErrLog.CdLastPresent)) {
            *CardChange = FALSE;
            InterlockedIncrement(&MshcExtension->ErrLog.CdGlitches);
        }
        MshcExtension->ErrLog.CdKnown = TRUE;
        MshcExtension->ErrLog.CdLastPresent = Present;
        // In the ISR (DIRQL): no kick here; the next reset or error writes it.
        MshcErrLogAdd(MshcExtension, 4, Present ? 1 : 0, *CardChange ? 1 : 0, Rintsts);

        //
        // RG Vita Pro TF2 (vqmmc switched by a GPIO): the card is gone, so
        // the next one put in is powered up fresh, in 3.3 V signalling.
        // Forget that the old one was switched to 1.8 V, or vqmmc stays at
        // 1.8 V for every later card until the next boot (rockchip_ops.cpp,
        // RkCardAt18). Only on removal: a card still in the slot keeps its
        // 1.8 V. The PLDO slot (TF1, the boot card) is not touched.
        //
        if (*CardChange &&
            (MshcExtension->PlatformInfo->Capabilities.VqmmcGpioReg != 0) &&
            !MshcIsCardInserted(MshcExtension)) {
            MshcExtension->RkCardAt18 = FALSE;
        }
    }

    //
    // SDIO card interrupt (DAT1).  RINTSTS shows it whether or not it is
    // masked, so only an enabled one counts.  It stays asserted until the
    // function driver clears its source, so mask it here and let sdport turn
    // it back on with ToggleEvents(SDPORT_EVENT_CARD_INTERRUPT) once the
    // function driver has acknowledged it, as the Microsoft sdhc sample does.
    //
    if (MshcExtension->IsSdio && (Rintsts & MSHC_INT_SDIO_RK)) {
        if (MshcReadRegister(MshcExtension, MSHC_INTMASK) & MSHC_INT_SDIO_RK) {
            MshcDisableInterrupts(MshcExtension, MSHC_INT_SDIO_RK, 0);
            *SdioInterrupt = TRUE;
            InterlockedIncrement(&MshcExtension->Diag.SdioInterrupts);
        }
    }
    Rintsts &= ~MSHC_INT_SDIO_RK;

    if (MshcExtension->IsSdio && (Rintsts & MSHC_INT_ERROR)) {
        MshcExtension->Diag.LastErrorRintsts = Rintsts;
        if (Rintsts & MSHC_INT_CMD_ERROR) {
            InterlockedIncrement(&MshcExtension->Diag.CmdErrors);
        }
        if (Rintsts & MSHC_INT_DATA_ERROR) {
            InterlockedIncrement(&MshcExtension->Diag.DataErrors);
        }
    }

    MshcConvertIntStatusToStandardEvents(Rintsts, Idsts, Events, Errors);

    Handled = (*Events != 0) ||
              (*Errors != 0) ||
              (*CardChange == TRUE) ||
              (*SdioInterrupt == TRUE) ||
              (*Tuning == TRUE);

    //
    // Only request events go to the local DPC.  A card change or an SDIO card
    // interrupt is sdport's business whether or not a local command is on the
    // bus, and queueing the local DPC for one only gives it another chance to
    // run after the local request has ended.
    //
    if (Handled && !gCrashdumpMode && ((*Events != 0) || (*Errors != 0))) {
        if (InterlockedCompareExchange(&MshcExtension->LocalRequestPending, 0, 0)) {
            //
            // We may not get a DPC from sdport when issuing local requests.
            // Queue a custom DPC instead.
            //
            InterlockedOr((PLONG)&MshcExtension->CurrentEvents, *Events);
            InterlockedOr((PLONG)&MshcExtension->CurrentErrors, *Errors);

            KeInsertQueueDpc(&MshcExtension->LocalRequestDpc, NULL, NULL);

            //
            // Actually ensure we don't get a DpcForIsr at the same time.
            // Let sdport sense card changes but not anything else.
            //
            Handled = (*CardChange == TRUE) || (*SdioInterrupt == TRUE);
            *Events = 0;
            *Errors = 0;
        }
    }

    MSHC_LOG_EXIT(MshcExtension->LogHandle, MshcExtension, "%!bool!", Handled);
    return Handled;
}

//
// Request watchdog (9.99.0.7; see Watchdog in dwcmshc.h).  A 250 ms timer,
// set unless Parameters\RequestWatchdog is 0, looks for an
// sdport request still owed after RequestWatchdogMs.  Requests in their busy
// wait (MshcCompleteRequestBusyWorker has its own timeout) and erases, which
// may take long by design, are left alone.
//
#define MSHC_SDCMD_ERASE    38

static KDEFERRED_ROUTINE MshcWatchdogDpc;

static
VOID
MshcWatchdogInit(
    _In_ PMSHC_EXTENSION MshcExtension
    )
{
    LARGE_INTEGER Due;

    MshcExtension->Watchdog.Mode = MshcReadParameter(L"RequestWatchdog", 2);
    if (MshcExtension->Watchdog.Mode > 2) {
        MshcExtension->Watchdog.Mode = 2;
    }
    MshcExtension->Watchdog.LimitMs = MshcReadParameter(L"RequestWatchdogMs", 2000);
    if (MshcExtension->Watchdog.LimitMs < 500) {
        MshcExtension->Watchdog.LimitMs = 500;
    }
    MshcExtension->Watchdog.ReportedSeq = -1;

    if (MshcExtension->Watchdog.Mode == 0) {
        return;
    }

    KeInitializeTimer(&MshcExtension->Watchdog.Timer);
    KeInitializeDpc(&MshcExtension->Watchdog.Dpc, MshcWatchdogDpc, MshcExtension);
    Due.QuadPart = -2500000LL;
    (VOID)KeSetCoalescableTimer(
        &MshcExtension->Watchdog.Timer,
        Due,
        250,
        100,
        &MshcExtension->Watchdog.Dpc);
    MshcExtension->Watchdog.TimerSet = TRUE;
}

static
VOID
MshcWatchdogStop(
    _In_ PMSHC_EXTENSION MshcExtension
    )
{
    if (MshcExtension->Watchdog.TimerSet) {
        (VOID)KeCancelTimer(&MshcExtension->Watchdog.Timer);
        MshcExtension->Watchdog.TimerSet = FALSE;
    }
}

static
VOID
MshcWatchdogDpc(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2
    )
{
    PMSHC_EXTENSION MshcExtension = (PMSHC_EXTENSION)DeferredContext;
    PSDPORT_REQUEST Request;
    LONG Seq;
    LONG64 Issued;
    ULONG64 OpenMs;
    LARGE_INTEGER Now;
    BOOLEAN DataAllIn;

    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);

    if ((MshcExtension == NULL) || MshcExtension->Shutdown || !MshcExtension->Initialized) {
        return;
    }

    //
    // The request, its issue time and its number must belong together: read
    // the number before and after, and give up on a change (a new request
    // went out meanwhile, so the bus is moving).
    //
    Seq = InterlockedCompareExchange(&MshcExtension->Watchdog.Seq, 0, 0);
    Request = (PSDPORT_REQUEST)InterlockedCompareExchangePointer(
        (PVOID volatile *)&MshcExtension->SdportRequest, NULL, NULL);
    Issued = InterlockedCompareExchange64(&MshcExtension->Watchdog.IssueTime, 0, 0);
    if ((Request == NULL) ||
        (Request != MshcExtension->Watchdog.Request) ||
        (Seq != InterlockedCompareExchange(&MshcExtension->Watchdog.Seq, 0, 0)) ||
        (Seq == MshcExtension->Watchdog.ReportedSeq)) {
        return;
    }

    OpenMs = (KeQueryInterruptTime() - (ULONG64)Issued) / 10000ULL;
    if (OpenMs < MshcExtension->Watchdog.LimitMs) {
        return;
    }

    if ((MshcExtension->BusyRequest == Request) ||
        (Request->Command.Index == MSHC_SDCMD_ERASE)) {
        return;
    }

    //
    // Stuck.  What it was, and what the controller says.
    //
    MshcExtension->Watchdog.ReportedSeq = Seq;
    InterlockedIncrement(&MshcExtension->Watchdog.Fires);
    KeQuerySystemTime(&Now);
    MshcExtension->Watchdog.LastTime = Now.QuadPart;
    MshcExtension->Watchdog.LastCmd = Request->Command.Index;
    MshcExtension->Watchdog.LastArg = Request->Command.Argument;
    MshcExtension->Watchdog.LastBlocks = Request->Command.BlockCount;
    MshcExtension->Watchdog.LastType = (ULONG)Request->Type;
    MshcExtension->Watchdog.LastMs = (OpenMs > MAXULONG) ? MAXULONG : (ULONG)OpenMs;
    MshcExtension->Watchdog.LastEvents = MshcExtension->CurrentEvents;
    MshcExtension->Watchdog.LastErrors = MshcExtension->CurrentErrors;
    MshcExtension->Watchdog.LastRequired = Request->RequiredEvents;
    MshcExtension->Watchdog.LastRintsts = MshcReadRegister(MshcExtension, MSHC_RINTSTS);
    MshcExtension->Watchdog.LastStatus = MshcReadRegister(MshcExtension, MSHC_STATUS);
    MshcExtension->Watchdog.LastIdsts = MshcReadRegister(MshcExtension, MSHC_IDSTS);
    MshcExtension->Watchdog.LastCtrl = MshcReadRegister(MshcExtension, MSHC_CTRL);
    MshcExtension->Watchdog.LastTcbcnt = MshcReadRegister(MshcExtension, MSHC_TCBCNT);
    MshcExtension->Watchdog.LastTbbcnt = MshcReadRegister(MshcExtension, MSHC_TBBCNT);
    MshcExtension->Watchdog.LastRecovered = 0;

    //
    // A PIO read that waits only for its DTO, with every byte read out of
    // the FIFO, no error and the data path idle, is done but for the
    // interrupt.
    //
    DataAllIn =
        (Request->RequiredEvents == SDPORT_EVENT_CARD_RW_END) &&
        (MshcExtension->CurrentErrors == 0) &&
        (Request->Command.TransferMethod != SdTransferMethodSgDma) &&
        (Request->Command.TransferDirection == SdTransferDirectionRead) &&
        (MshcExtension->Watchdog.LastTbbcnt ==
            (ULONG)Request->Command.BlockCount * Request->Command.BlockSize) &&
        ((MshcExtension->Watchdog.LastStatus &
            (MSHC_STATUS_FIFO_COUNT_MASK | MSHC_STATUS_DATA_BUSY | MSHC_STATUS_DATA_STATE_MC_BUSY)) == 0);

    //
    // Mode 2: take the request the way MshcCompleteRequest does, so it is
    // completed to sdport once whoever comes second; stop the DMA and the
    // FIFO so nothing more lands in its buffers; fail it.  OutstandingRequest
    // stays, as after any failed request, for sdport's ResetHost.
    //
    if ((MshcExtension->Watchdog.Mode >= 2) &&
        (InterlockedCompareExchangePointer(
            (PVOID volatile *)&MshcExtension->SdportRequest, NULL, Request) == Request)) {
        ULONG Ctrl;

        InterlockedExchangePointer((PVOID volatile *)&MshcExtension->IdmacLastDes0, NULL);
        (VOID)MshcResetWait(MshcExtension, MSHC_CTRL_FIFO_RESET | MSHC_CTRL_DMA_RESET);
        MshcWriteRegister(MshcExtension, MSHC_BMOD, MSHC_BMOD_SWR);
        Ctrl = MshcReadRegister(MshcExtension, MSHC_CTRL);
        MshcWriteRegister(MshcExtension, MSHC_CTRL, Ctrl & ~MSHC_CTRL_USE_INTERNAL_DMAC);

        InterlockedAnd((PLONG)&MshcExtension->CurrentEvents, 0);
        InterlockedAnd((PLONG)&MshcExtension->CurrentErrors, 0);
        Request->RequiredEvents = 0;
        InterlockedIncrement(&MshcExtension->Watchdog.Recoveries);

        if (DataAllIn) {
            //
            // Only the DTO is missing (Linux's dto_timer case on Rockchip):
            // the data is in the caller's buffer, so the request succeeded.
            // Failing it made sdport give up on the card.
            //
            Request->Status = STATUS_SUCCESS;
            InterlockedIncrement(&MshcExtension->Watchdog.DtoRescues);
            MshcExtension->Watchdog.LastRecovered = 2;
        } else {
            Request->Status = STATUS_IO_TIMEOUT;
            InterlockedIncrement(&MshcExtension->Xfer.DataErrors);
            MshcExtension->Watchdog.LastRecovered = 1;
        }

        SdPortCompleteRequest(Request, Request->Status);
    }

    MshcBusStateKick(MshcExtension);
}

_Use_decl_annotations_
NTSTATUS
MshcSlotIssueRequest(
    _In_ PVOID PrivateExtension,
    _In_ PSDPORT_REQUEST Request
    )
{
    PMSHC_EXTENSION MshcExtension;
    NTSTATUS Status;

    MshcExtension = (PMSHC_EXTENSION)PrivateExtension;

    if (MshcExtension->Shutdown || !MshcExtension->Initialized) {
        return STATUS_DEVICE_NOT_READY;
    }

    MSHC_LOG_ENTER(MshcExtension->LogHandle, MshcExtension, "()");

    if (Request->Type == SdRequestTypeCommandNoTransfer) {
        MSHC_LOG_INFO(
            MshcExtension->LogHandle,
            MshcExtension,
            "Type:%!REQUESTTYPE! %s%d(0x%08X)",
            Request->Type,
            (Request->Command.Class == SdCommandClassApp ? "ACMD" : "CMD"),
            Request->Command.Index,
            Request->Command.Argument);
    } else {
        MSHC_LOG_INFO(
            MshcExtension->LogHandle,
            MshcExtension,
            "Type:%!REQUESTTYPE! %s%d(0x%08X) %s %s(Blocks:%lu, Length:%lu)",
            Request->Type,
            (Request->Command.Class == SdCommandClassApp ? "ACMD" : "CMD"),
            Request->Command.Index,
            Request->Command.Argument,
            Request->Command.TransferMethod == SdTransferMethodSgDma ? "DMA" : "PIO",
            (Request->Command.TransferDirection == SdTransferDirectionRead ? "Read" : "Write"),
            Request->Command.BlockCount,
            Request->Command.Length);
    }

    if (MshcExtension->IsSdio &&
        ((Request->Type == SdRequestTypeCommandNoTransfer) ||
         (Request->Type == SdRequestTypeCommandWithTransfer))) {
        InterlockedIncrement(&MshcExtension->Diag.Commands);
        MshcExtension->Diag.LastCmd = Request->Command.Index;
        MshcExtension->Diag.LastArg = Request->Command.Argument;
        switch (Request->Command.Index) {
        case SDCMD_IO_SEND_OP_COND:
            InterlockedIncrement(&MshcExtension->Diag.Cmd5Count);
            break;
        case SDCMD_IO_RW_DIRECT:
            InterlockedIncrement(&MshcExtension->Diag.Cmd52Count);
            break;
        case SDCMD_IO_RW_EXTENDED:
            InterlockedIncrement(&MshcExtension->Diag.Cmd53Count);
            break;
        }
    }

    //
    // A request that is not the miniport's own local one came from sdport:
    // it is the one SdPortCompleteRequest may be given back.
    //
    if (Request != MshcExtension->LocalRequest) {
        //
        // For the watchdog: which request, when, and its number, written
        // before the request becomes the one sdport is owed.
        //
        if (Request->Command.Index == 0) {
            InterlockedIncrement(&MshcExtension->ErrLog.CardResets);
            MshcErrLogAdd(MshcExtension, 3, 0, Request->Command.Argument, 0);
        }

        if (MshcExtension->Watchdog.Mode != 0) {
            InterlockedExchange64(&MshcExtension->Watchdog.IssueTime, (LONG64)KeQueryInterruptTime());
            InterlockedExchangePointer(
                (PVOID volatile *)&MshcExtension->Watchdog.Request, Request);
            InterlockedIncrement(&MshcExtension->Watchdog.Seq);
        }

        InterlockedExchangePointer(
            (PVOID volatile *)&MshcExtension->SdportRequest, Request);
    }

    //
    // Acquire the outstanding request.
    //
    if (InterlockedExchangePointer(
        (PVOID volatile *)&MshcExtension->OutstandingRequest, Request) != NULL) {
        MSHC_LOG_WARN(MshcExtension->LogHandle, MshcExtension, "Aborted previous request.");
    }

    //
    // Dispatch the request based off of the request type.
    //
    switch (Request->Type) {
    case SdRequestTypeCommandNoTransfer:
    case SdRequestTypeCommandWithTransfer:
        Status = MshcSendCommand(MshcExtension, Request);
        break;

    case SdRequestTypeStartTransfer:
        Status = MshcStartTransfer(MshcExtension, Request);
        break;

    default:
        Status = STATUS_NOT_SUPPORTED;
        break;
    }

    MSHC_LOG_EXIT(MshcExtension->LogHandle, MshcExtension, "%!STATUS!", Status);
    return Status;
}

_Use_decl_annotations_
VOID
MshcSlotGetResponse(
    _In_ PVOID PrivateExtension,
    _In_ PSDPORT_COMMAND Command,
    _Out_ PVOID ResponseBuffer
    )
{
    PMSHC_EXTENSION MshcExtension;
    ULONG LongResponseBuffer[4];
    PULONG Response;

    MshcExtension = (PMSHC_EXTENSION)PrivateExtension;

    if (MshcExtension->Shutdown || !MshcExtension->Initialized) {
        return;
    }

    MSHC_LOG_ENTER(MshcExtension->LogHandle, MshcExtension, "()");

    MSHC_LOG_INFO(
        MshcExtension->LogHandle,
        MshcExtension,
        "%s%d(0x%08X)",
        (Command->Class == SdCommandClassApp ? "ACMD" : "CMD"),
        Command->Index,
        Command->Argument);

    Response = (PULONG)ResponseBuffer;
    *(PULONG)(ResponseBuffer) = 0;

    switch (Command->ResponseType) {
    case SdResponseTypeR1:
    case SdResponseTypeR3:
    case SdResponseTypeR4:
    case SdResponseTypeR5:
    case SdResponseTypeR6:
    case SdResponseTypeR1B:
    case SdResponseTypeR5B:
        Response[0] = MshcReadRegister(MshcExtension, MSHC_RESP0);

        MSHC_LOG_INFO(
            MshcExtension->LogHandle,
            MshcExtension,
            "RESP[0]: 0x%08X",
            Response[0]);
        break;

    case SdResponseTypeR2:
        LongResponseBuffer[0] = MshcReadRegister(MshcExtension, MSHC_RESP0);
        LongResponseBuffer[1] = MshcReadRegister(MshcExtension, MSHC_RESP1);
        LongResponseBuffer[2] = MshcReadRegister(MshcExtension, MSHC_RESP2);
        LongResponseBuffer[3] = MshcReadRegister(MshcExtension, MSHC_RESP3);

        //
        // Right shift the response one byte to discard the CRC + end bit,
        // since sdport does not expect them.
        //
        RtlCopyMemory(
            ResponseBuffer,
            (UCHAR*)(LongResponseBuffer) + 1,
            sizeof(LongResponseBuffer) - 1);

        MSHC_LOG_INFO(
            MshcExtension->LogHandle,
            MshcExtension,
            "RESP[0-3]: 0x%08X, 0x%08X, 0x%08X, 0x%08X",
            LongResponseBuffer[0],
            LongResponseBuffer[1],
            LongResponseBuffer[2],
            LongResponseBuffer[3]);
        break;

    case SdResponseTypeNone:
        break;

    default:
        NT_ASSERTMSG("Invalid response type!", FALSE);
    }

    if (Command->Index == SDCMD_SEND_RELATIVE_ADDR) {
        MshcExtension->CardRca = Response[0] >> 16;
    }

    if (MshcExtension->IsSdio) {
        MshcExtension->Diag.LastResp0 = Response[0];
        if (Command->Index == SDCMD_IO_SEND_OP_COND) {
            MshcExtension->Diag.Cmd5Resp = Response[0];
        } else if (Command->Index == SDCMD_SEND_RELATIVE_ADDR) {
            MshcExtension->Diag.Cmd3Rca = Response[0] >> 16;
        }
        MshcSdioDiagKick(MshcExtension);
    }

    MSHC_LOG_EXIT(MshcExtension->LogHandle, MshcExtension, "()");
}

_Use_decl_annotations_
VOID
MshcSlotToggleEvents(
    _In_ PVOID PrivateExtension,
    _In_ ULONG EventMask,
    _In_ BOOLEAN Enable
    )
{
    ULONG Intsts;
    ULONG Idsts;

    PMSHC_EXTENSION MshcExtension;

    MshcExtension = (PMSHC_EXTENSION)PrivateExtension;

    if (MshcExtension->Shutdown || !MshcExtension->Initialized) {
        return;
    }

    MSHC_LOG_ENTER(
        MshcExtension->LogHandle,
        MshcExtension,
        "EventMask:%08X, Enable:%!bool!",
        EventMask,
        Enable);

    MshcConvertStandardEventsToIntStatus(EventMask, 0xFFFF, &Intsts, &Idsts);

    //
    // We only care about HTO in the context of CMD11.
    // During PIO transfers, it's merely an indicator of the driver not
    // handling the FIFO in time (CPU busy doing something else?), i.e.
    // we should continue normal operation and not treat it as an error.
    //
    Intsts |= MSHC_INT_HTO;

    if (MshcExtension->PlatformInfo->Capabilities.BrokenCd ||
        MshcExtension->PlatformInfo->Capabilities.NonRemovable) {
        Intsts &= ~MSHC_INT_CD;
    }

    //
    // sdport calls ToggleEvents at DIRQL (from its ISR, and through
    // KeSynchronizeExecution), so only count here; no breadcrumb update,
    // which queues a work item.
    //
    if (MshcExtension->IsSdio && (EventMask & SDPORT_EVENT_CARD_INTERRUPT)) {
        Intsts |= MSHC_INT_SDIO_RK;
        InterlockedIncrement(Enable ? &MshcExtension->Diag.CardIntEnables
                                    : &MshcExtension->Diag.CardIntDisables);
    }

    if (Enable) {
        MshcEnableInterrupts(MshcExtension, Intsts, Idsts);
    } else {
        MshcDisableInterrupts(MshcExtension, Intsts, Idsts);
    }

    MSHC_LOG_EXIT(MshcExtension->LogHandle, MshcExtension, "()");
}

_Use_decl_annotations_
VOID
MshcSlotClearEvents(
    _In_ PVOID PrivateExtension,
    _In_ ULONG EventMask
    )
{
    ULONG Intsts;
    ULONG Idsts;
    PMSHC_EXTENSION MshcExtension;

    MshcExtension = (PMSHC_EXTENSION)PrivateExtension;

    if (MshcExtension->Shutdown || !MshcExtension->Initialized) {
        return;
    }

    MSHC_LOG_ENTER(
        MshcExtension->LogHandle,
        MshcExtension,
        "EventMask:0x%08X",
        EventMask);

    MshcConvertStandardEventsToIntStatus(EventMask, 0xFFFF, &Intsts, &Idsts);

    if (MshcExtension->IsSdio && (EventMask & SDPORT_EVENT_CARD_INTERRUPT)) {
        Intsts |= MSHC_INT_SDIO_RK;
    }

    MshcAcknowledgeInterrupts(MshcExtension, Intsts, Idsts);

    MSHC_LOG_EXIT(MshcExtension->LogHandle, MshcExtension, "()");
}

_Use_decl_annotations_
VOID
MshcRequestDpc(
    _In_ PVOID PrivateExtension,
    _Inout_ PSDPORT_REQUEST Request,
    _In_ ULONG Events,
    _In_ ULONG Errors
    )
{
    PMSHC_EXTENSION MshcExtension;

    MshcExtension = (PMSHC_EXTENSION)PrivateExtension;

    if (MshcExtension->Shutdown || !MshcExtension->Initialized) {
        return;
    }

    //
    // Record the events first, even when the request asks for none yet:
    // DTO can come in on another CPU while MshcStartPioTransfer is still
    // reading the FIFO, before it adds CARD_RW_END to RequiredEvents.
    // Returning without recording it (9.99.0.10 and before) lost the DTO
    // and left the request waiting forever: D: hung in CMD6 while being
    // set up again after its idle power-down.  MshcSendCommand clears these
    // for every new command, so nothing carries over.
    //
    if ((Events != 0) || (Errors != 0)) {
        InterlockedOr((PLONG)&MshcExtension->CurrentEvents, Events);
        InterlockedOr((PLONG)&MshcExtension->CurrentErrors, Errors);
    }

    //
    // WORKAROUND:
    // This can occur when we're delaying request completion in a thread.
    //
    if (((Events == 0) && (Errors == 0)) || (Request->RequiredEvents == 0)) {
        return;
    }

    MSHC_LOG_ENTER(MshcExtension->LogHandle, MshcExtension, "()");

    MSHC_LOG_INFO(
        MshcExtension->LogHandle,
        MshcExtension,
        "RequiredEvents:0x%08X Events:0x%08X Errors:0x%08X",
        Request->RequiredEvents,
        Events,
        Errors);

    //
    // Save current events, since we may not be waiting for them
    // at this stage, but we may be on the next phase of the command processing.
    // For instance with short data read requests, the transfer is probably
    // completed by the time the command is done.
    // In that case if we wait for those events after they've already arrived,
    // we will fail with timeout.  (Recorded above.)
    //

    //
    // Check for out of sequence call?
    // SDPORT does not maintain a request state, so we may get a request that
    // has not been issued yet!
    //
    if (InterlockedExchangePointer(
        (PVOID volatile *)&MshcExtension->OutstandingRequest,
        MshcExtension->OutstandingRequest) == NULL) {
        MSHC_LOG_WARN(MshcExtension->LogHandle, MshcExtension, "Out of sequence request! Ignoring.");
        goto Exit;
    }

    //
    // Clear the request's required events if they have completed.
    //
    InterlockedAnd((PLONG)&Request->RequiredEvents, ~(LONG)Events);

    //
    // If there are errors, we need to fail whatever outstanding request
    // was on the bus. Otherwise, the request succeeded.
    //
    Errors = InterlockedCompareExchange((PLONG)&MshcExtension->CurrentErrors, 0, 0);
    if (Errors) {
        //
        // Wait for CMD/DTO interrupt after timeout before completing the request.
        //
        if (((Errors & SDPORT_ERROR_CMD_TIMEOUT) && !(Events & SDPORT_EVENT_CARD_RESPONSE)) ||
            ((Errors & SDPORT_ERROR_DATA_TIMEOUT) && !(Events & SDPORT_EVENT_CARD_RW_END))) {
            goto Exit;
        }

        if (MshcExtension->TuningPerformed &&
            (Errors & SDPORT_ERROR_DATA_CRC_ERROR)) {
            MshcExtension->DataCrcErrorsSinceLastTuning++;
        }

        Request->RequiredEvents = 0;
        InterlockedAnd((PLONG)&MshcExtension->CurrentEvents, 0);

        Request->Status = MshcConvertStandardErrorToStatus(Errors);
        InterlockedAnd((PLONG)&MshcExtension->CurrentErrors, 0);

        MshcCompleteRequest(MshcExtension, Request, Request->Status);

    } else if (Request->RequiredEvents == 0) {
        if (Request->Status != STATUS_MORE_PROCESSING_REQUIRED) {
            Request->Status = STATUS_SUCCESS;
        }

        MshcCompleteRequest(MshcExtension, Request, Request->Status);
    }

Exit:
    MSHC_LOG_EXIT(MshcExtension->LogHandle, MshcExtension, "()");
}

_Use_decl_annotations_
VOID
MshcSaveContext(
    _In_ PVOID PrivateExtension
    )
{
    PMSHC_EXTENSION MshcExtension;

    MshcExtension = (PMSHC_EXTENSION)PrivateExtension;

    MSHC_LOG_ENTER(MshcExtension->LogHandle, MshcExtension, "()");
    MSHC_LOG_EXIT(MshcExtension->LogHandle, MshcExtension, "()");
}

_Use_decl_annotations_
VOID
MshcRestoreContext(
    _In_ PVOID PrivateExtension
    )
{
    PMSHC_EXTENSION MshcExtension;

    MshcExtension = (PMSHC_EXTENSION)PrivateExtension;

    MSHC_LOG_ENTER(MshcExtension->LogHandle, MshcExtension, "()");
    MSHC_LOG_EXIT(MshcExtension->LogHandle, MshcExtension, "()");
}

_Use_decl_annotations_
NTSTATUS
MshcPoFxPowerControlCallback(
    _In_ PSD_MINIPORT Miniport,
    _In_ LPCGUID PowerControlCode,
    _In_reads_bytes_opt_(InputBufferSize) PVOID InputBuffer,
    _In_ SIZE_T InputBufferSize,
    _Out_writes_bytes_opt_(OutputBufferSize) PVOID OutputBuffer,
    _In_ SIZE_T OutputBufferSize,
    _Out_opt_ PSIZE_T BytesReturned
    )
{
    UNREFERENCED_PARAMETER(Miniport);
    UNREFERENCED_PARAMETER(PowerControlCode);
    UNREFERENCED_PARAMETER(InputBuffer);
    UNREFERENCED_PARAMETER(InputBufferSize);
    UNREFERENCED_PARAMETER(OutputBuffer);
    UNREFERENCED_PARAMETER(OutputBufferSize);
    UNREFERENCED_PARAMETER(BytesReturned);

    MSHC_LOG_ENTER(DriverLogHandle, NULL, "()");
    MSHC_LOG_EXIT(DriverLogHandle, NULL, "()");

    return STATUS_NOT_IMPLEMENTED;
}

_Use_decl_annotations_
VOID
MshcCleanup(
    _In_ PSD_MINIPORT Miniport
    )
{
    LARGE_INTEGER Delay;
    ULONG Waits;

    MSHC_LOG_ENTER(DriverLogHandle, NULL, "()");

    //
    // sdport calls Cleanup first in SdhostFdoFreeDeviceResources and
    // disconnects the controller and card-detect interrupts only after it
    // returns, so the ISR (and whatever sdport still has queued) can run
    // after this.  Stop every callback and quiet the controller before
    // anything is freed.
    //
    for (ULONG Index = 0; Index < Miniport->SlotCount; Index++) {
        PMSHC_EXTENSION MshcExtension =
            (PMSHC_EXTENSION)Miniport->SlotExtensionList[Index]->PrivateExtension;

        InterlockedExchange(&MshcExtension->Shutdown, 1);

        MshcWatchdogStop(MshcExtension);

        if (MshcExtension->BaseAddress != NULL) {
            MshcWriteRegister(MshcExtension, MSHC_INTMASK, 0);
            MshcWriteRegister(MshcExtension, MSHC_IDINTEN, 0);
            MshcEnableGlobalInterrupt(MshcExtension, FALSE);
            MshcAcknowledgeInterrupts(MshcExtension, MSHC_INT_ALL, MSHC_IDINT_ALL);
        }
    }

    if (!gCrashdumpMode) {
        //
        // A watchdog DPC already queued runs to its end before anything
        // below is freed.
        //
        KeFlushQueuedDpcs();
        ExAcquireFastMutex(&gPlatformInfoListLock);
    }

    //
    // Take the next link before freeing the entry: reading Entry->Flink of a
    // freed entry walked freed pool.
    //
    for (PLIST_ENTRY Entry = gPlatformInfoList->Flink, Next;
         Entry != gPlatformInfoList;
         Entry = Next) {

        PMSHC_PLATFORM_INFO_LIST_ENTRY PlatformInfoEntry =
            CONTAINING_RECORD(Entry, MSHC_PLATFORM_INFO_LIST_ENTRY, ListEntry);

        Next = Entry->Flink;

        if (PlatformInfoEntry->MiniportFdo != Miniport->ConfigurationInfo.DeviceObject) {
            continue;
        }

        RemoveEntryList(Entry);
        ExFreePoolWithTag(PlatformInfoEntry, MSHC_ALLOC_TAG);
    }

    if (!gCrashdumpMode) {
        ExReleaseFastMutex(&gPlatformInfoListLock);
    }

    for (ULONG Index = 0; Index < Miniport->SlotCount; Index++) {
        PMSHC_EXTENSION MshcExtension =
            (PMSHC_EXTENSION)Miniport->SlotExtensionList[Index]->PrivateExtension;

        //
        // A busy work item still queued or running keeps its work item: free
        // it only once it is idle, and leak it rather than free it under a
        // running worker.
        //
        if (MshcExtension->CompleteRequestBusyWorkItem != NULL) {
            Delay.QuadPart = -10LL * 10000LL;
            for (Waits = 0; Waits < 200; Waits++) {
                if (InterlockedCompareExchange(&MshcExtension->BusyWorkerActive, 0, 0) == 0) {
                    break;
                }
                (VOID)KeDelayExecutionThread(KernelMode, FALSE, &Delay);
            }

            if (InterlockedCompareExchange(&MshcExtension->BusyWorkerActive, 0, 0) == 0) {
                IoFreeWorkItem(MshcExtension->CompleteRequestBusyWorkItem);
            }
            MshcExtension->CompleteRequestBusyWorkItem = NULL;
        }

        MshcSdioDiagCleanup(MshcExtension);

        MshcBusStateCleanup(MshcExtension);

        MshcRockchipCleanup(MshcExtension);

        if (!gCrashdumpMode) {
            MshcLogCleanup(MshcExtension);
        }
    }

    //
    // WPP is torn down in MshcDriverUnload, not here.  Doing it when the last
    // controller went away left a driver image that was still loaded (a
    // device restart, or the other controller starting later) logging
    // through a dead WPP context.
    //
}

//
// Bus operation routines
//

_Use_decl_annotations_
NTSTATUS
MshcResetHost(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ SDPORT_RESET_TYPE ResetType
    )
{
    NTSTATUS Status;
    PSDPORT_REQUEST Request;
    ULONG ResetMask;

    Request = (PSDPORT_REQUEST)InterlockedExchangePointer(
        (PVOID volatile *)&MshcExtension->OutstandingRequest, NULL);
    if (Request != NULL) {
        MSHC_LOG_WARN(MshcExtension->LogHandle, MshcExtension, "Aborted outstanding request.");
    }

    InterlockedIncrement(&MshcExtension->ErrLog.HostResets);
    MshcErrLogAdd(
        MshcExtension,
        2,
        (Request != NULL) ? Request->Command.Index : 0xFFFFFFFF,
        (Request != NULL) ? Request->Command.Argument : 0,
        (ULONG)ResetType);
    MshcBusStateKick(MshcExtension);

    //
    // sdport resets the host after a failed or timed-out request, and it may
    // have ended that request itself (its own timer).  Whatever was on the
    // bus is not to be completed to sdport after this.
    //
    InterlockedExchangePointer((PVOID volatile *)&MshcExtension->SdportRequest, NULL);

    //
    // Nor is its descriptor table to be waited for.
    //
    InterlockedExchangePointer((PVOID volatile *)&MshcExtension->IdmacLastDes0, NULL);

    //
    // Better reset everything no matter the requested type, just in case.
    //
    ResetMask = MSHC_CTRL_CONTROLLER_RESET | MSHC_CTRL_FIFO_RESET;
    if (MshcExtension->Capabilities.Supported.ScatterGatherDma) {
        ResetMask |= MSHC_CTRL_DMA_RESET;
    }

    switch (ResetType) {
    case SdResetTypeAll:
        break;

    case SdResetTypeCmd:
        //
        // Return early in case of a failed data transfer.
        // SdResetTypeCmd is requested with interrupts masked off, which
        // means we can't issue any local commands, such as stop transmission
        // or retuning.
        //
        // sdport will call again with SdResetTypeDat (after unmasking interrupts)
        // and we will do the entire reset sequence there.
        //
        if ((Request != NULL) &&
            (Request->Command.TransferType != SdTransferTypeNone) &&
            (Request->Command.TransferType != SdTransferTypeUndefined)) {
            return STATUS_SUCCESS;
        }
        break;

    case SdResetTypeDat:
        //
        // End any pending transfer so the controller and card FSM
        // can gracefully return to idle before a reset.
        // This is sometimes needed even for single-block transfers
        // (e.g. during tuning).
        //
        MshcSendStopCommand(MshcExtension);
        break;

    default:
        NT_ASSERTMSG("Invalid reset type!", FALSE);
        return STATUS_INVALID_PARAMETER;
    }

    if (ResetMask) {
        Status = MshcResetWait(MshcExtension, ResetMask);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }

        // Clock registers need to be synced after a controller reset.
        if (ResetMask & MSHC_CTRL_CONTROLLER_RESET) {
            MshcCiuUpdateClock(MshcExtension, 0);
        }

        if (ResetMask & MSHC_CTRL_DMA_RESET) {
            MshcWriteRegister(MshcExtension, MSHC_BMOD, MSHC_BMOD_SWR);

            ULONG Ctrl = MshcReadRegister(MshcExtension, MSHC_CTRL);
            Ctrl &= ~MSHC_CTRL_USE_INTERNAL_DMAC;
            MshcWriteRegister(MshcExtension, MSHC_CTRL, Ctrl);
        }
    }

    if (ResetType == SdResetTypeAll) {
        //
        // WORKAROUND:
        // In crashdump mode, sdport will switch to an UHS-I mode
        // without issuing CMD11 or touching the signaling voltage.
        // Don't attempt to reset the voltage here either and hope
        // for the best...
        //
        if (!gCrashdumpMode) {
            //
            // Reset voltages.
            // We don't trust sdport to always do it when needed.
            //
            MshcSetVoltage(MshcExtension, SdBusVoltageOff);
            MshcSetSignalingVoltage(MshcExtension, SdSignalingVoltage33);
        }

        // Disable clock
        MshcSetClock(MshcExtension, 0);

        // Reset bus width
        MshcSetBusWidth(MshcExtension, SdBusWidth1Bit);

        // Mask all interrupts, sdport will toggle them as needed.
        MshcDisableInterrupts(MshcExtension, MSHC_INT_ALL, MSHC_IDINT_ALL);

        // Global interrupt enable
        MshcWriteRegister(MshcExtension, MSHC_CTRL, MSHC_CTRL_INT_ENABLE);

        // Set the max HW timeout for bus operations.
        MshcWriteRegister(MshcExtension, MSHC_TMOUT, 0xffffffff);
    }

    // Acknowledge any pending interrupts.
    MshcAcknowledgeInterrupts(MshcExtension, MSHC_INT_ALL, MSHC_IDINT_ALL);

    //
    // Perform retuning if the data CRC error threshold has been reached.
    // This might happen due to changes in temperature over time.
    //
    if ((ResetType == SdResetTypeDat) &&
        MshcExtension->TuningPerformed &&
        (MshcExtension->DataCrcErrorsSinceLastTuning >= MSHC_DCRC_ERROR_RETUNING_THRESHOLD)) {
        MSHC_LOG_WARN(
            MshcExtension->LogHandle,
            MshcExtension,
            "Too many data CRC errors! Retuning...");

        MshcExecuteTuning(MshcExtension);
    }

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS
MshcSetVoltage(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ SDPORT_BUS_VOLTAGE Voltage
    )
{
    NTSTATUS Status;
    PMSHC_PLATFORM_OPERATIONS PlatformOperations;
    ULONG Pwren;

    Status = STATUS_SUCCESS;
    PlatformOperations = MshcExtension->PlatformOperations;

    //
    // Set the internal regulator first.
    //
    Pwren = MshcReadRegister(MshcExtension, MSHC_PWREN);

    switch (Voltage) {
    case SdBusVoltage33:
        Pwren |= MSHC_PWREN_POWER_ENABLE(MshcExtension->SlotId);
        MshcExtension->CardInitialized = FALSE;
        break;

    case SdBusVoltageOff:
        Pwren &= ~MSHC_PWREN_POWER_ENABLE(MshcExtension->SlotId);
        break;

    default:
        NT_ASSERTMSG("Voltage profile invalid!", FALSE);
        return STATUS_INVALID_PARAMETER;
    }

    //
    // Some controllers have an external regulator.
    //
    if (PlatformOperations->SetVoltage != NULL) {
        Status = PlatformOperations->SetVoltage(MshcExtension, Voltage);
    }

    MshcExtension->CardPowerControlSupported = NT_SUCCESS(Status);

    //
    // Wait 10ms for regulator to stabilize.
    //
    SdPortWait(10000);

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS
MshcSetClock(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ ULONG FrequencyKhz
    )
{
    NTSTATUS Status;
    PMSHC_PLATFORM_OPERATIONS PlatformOperations;
    PMSHC_PLATFORM_CAPABILITIES PlatformCapabilities;
    ULONG Clkena;
    ULONG Divisor = 0;

    PlatformOperations = MshcExtension->PlatformOperations;
    PlatformCapabilities = &MshcExtension->PlatformInfo->Capabilities;

    Clkena = MshcReadRegister(MshcExtension, MSHC_CLKENA);
    Clkena &= ~MSHC_CLKENA_CCLK_ENABLE(MshcExtension->SlotId);
    Clkena &= ~MSHC_CLKENA_CCLK_LOW_POWER(MshcExtension->SlotId);
    MshcWriteRegister(MshcExtension, MSHC_CLKENA, Clkena);

    //
    // These are also slot specific but we don't know how
    // they may be wired, so assume there's only one divider source.
    //
    MshcWriteRegister(MshcExtension, MSHC_CLKSRC, 0);
    MshcWriteRegister(MshcExtension, MSHC_CLKDIV, 0);

    Status = MshcCiuUpdateClock(MshcExtension, 0);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    if (FrequencyKhz > 0) {
        //
        // WORKAROUND:
        // sdport, go home, you're drunk...
        //
        if (gCrashdumpMode) {
            ULONG CorrectFrequencyKhz = FrequencyKhz;

            switch (MshcExtension->BusSpeed) {
            case SdBusSpeedNormal:
                CorrectFrequencyKhz = 25000;
                break;
            case SdBusSpeedHigh:
            case SdBusSpeedDDR50:
                CorrectFrequencyKhz = 50000;
                break;
            case SdBusSpeedSDR50:
                CorrectFrequencyKhz = 100000;
                break;
            }

            if (CorrectFrequencyKhz != FrequencyKhz) {
                MSHC_LOG_WARN(
                    MshcExtension->LogHandle,
                    MshcExtension,
                    "CorrectFrequencyKhz: %u",
                    CorrectFrequencyKhz);

                FrequencyKhz = CorrectFrequencyKhz;
            }
        }

        if ((MshcExtension->MaxClockKhz != 0) && (FrequencyKhz > MshcExtension->MaxClockKhz)) {
            FrequencyKhz = MshcExtension->MaxClockKhz;
        }

        if ((PlatformCapabilities->MaxFrequency != 0) &&
            (PlatformCapabilities->MaxFrequency / 1000 < FrequencyKhz)) {
            FrequencyKhz = PlatformCapabilities->MaxFrequency / 1000;

            MSHC_LOG_INFO(
                MshcExtension->LogHandle,
                MshcExtension,
                "Maximum frequency: %u",
                FrequencyKhz);
        }

        if (PlatformOperations->SetClock != NULL) {
            Status = PlatformOperations->SetClock(MshcExtension, FrequencyKhz);
            if (!NT_SUCCESS(Status)) {
                return Status;
            }
        }

        if (FrequencyKhz != MshcExtension->Capabilities.BaseClockFrequencyKhz) {
            Divisor = DIV_CEIL(
                MshcExtension->Capabilities.BaseClockFrequencyKhz,
                FrequencyKhz * 2);
        }

        MshcWriteRegister(MshcExtension, MSHC_CLKDIV, Divisor);

        Status = MshcCiuUpdateClock(MshcExtension, 0);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }

        Clkena |= MSHC_CLKENA_CCLK_ENABLE(MshcExtension->SlotId);

        //
        // Clock auto-gating stops the card clock while the bus is idle, and
        // a 4-bit SDIO card can only signal its interrupt on DAT1 while the
        // clock runs (mainline dw_mci_enable_sdio_irq clears LOW_PWR for the
        // same reason).  Keep it for the SD slot only.
        //
        if (!MshcExtension->IsSdio) {
            Clkena |= MSHC_CLKENA_CCLK_LOW_POWER(MshcExtension->SlotId);
        }
        MshcWriteRegister(MshcExtension, MSHC_CLKENA, Clkena);

        Status = MshcCiuUpdateClock(MshcExtension, 0);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
    }

    MshcExtension->BusFrequencyKhz = FrequencyKhz;
    MshcExtension->Diag.ClockKhz = FrequencyKhz;

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS
MshcSetBusWidth(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ SDPORT_BUS_WIDTH Width
    )
{
    ULONG CtypeWidth;
    ULONG Ctype;

    switch (Width) {
    case SdBusWidth1Bit:
        CtypeWidth = MSHC_CTYPE_CARD_WIDTH_1;
        break;

    case SdBusWidth4Bit:
        CtypeWidth = MSHC_CTYPE_CARD_WIDTH_4;
        break;

    case SdBusWidth8Bit:
        CtypeWidth = MSHC_CTYPE_CARD_WIDTH_8;
        break;

    default:
        NT_ASSERTMSG("Provided bus width is invalid!", FALSE);
        return STATUS_INVALID_PARAMETER;
    }

    Ctype = MshcReadRegister(MshcExtension, MSHC_CTYPE);
    Ctype &= ~(MSHC_CTYPE_CARD_WIDTH_MASK << MshcExtension->SlotId);
    Ctype |= CtypeWidth << MshcExtension->SlotId;
    MshcWriteRegister(MshcExtension, MSHC_CTYPE, Ctype);

    MshcExtension->BusWidth = Width;

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS
MshcSetBusSpeed(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ SDPORT_BUS_SPEED Speed
    )
{
    ULONG UhsReg;

    UhsReg = MshcReadRegister(MshcExtension, MSHC_UHS_REG);

    switch (Speed) {
    case SdBusSpeedNormal:
    case SdBusSpeedHigh:
    case SdBusSpeedSDR12:
    case SdBusSpeedSDR25:
    case SdBusSpeedSDR50:
    case SdBusSpeedSDR104:
    case SdBusSpeedHS200:
        UhsReg &= ~MSHC_UHS_REG_DDR_REG(MshcExtension->SlotId);
        break;

    case SdBusSpeedDDR50:
    case SdBusSpeedHS400:
        UhsReg |= MSHC_UHS_REG_DDR_REG(MshcExtension->SlotId);
        break;

    default:
        NT_ASSERTMSG("Invalid speed mode selected!", FALSE);
        return STATUS_INVALID_PARAMETER;
        break;
    }

    MshcWriteRegister(MshcExtension, MSHC_UHS_REG, UhsReg);

    MshcExtension->BusSpeed = Speed;

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS
MshcSetSignalingVoltage(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ SDPORT_SIGNALING_VOLTAGE Voltage
    )
{
    NTSTATUS Status;
    PMSHC_PLATFORM_OPERATIONS PlatformOperations;
    BOOLEAN Switch18v;
    ULONG Clkena;
    ULONG UhsReg;
    ULONG Rintsts;

    switch (Voltage) {
    case SdSignalingVoltage33:
        //
        // The card should've been power cycled for its signaling level to
        // return to 3.3V. If the platform does not support power control and the
        // card was already initialized at 1.8V, it's unsafe to change voltage here.
        // Stay at the current level, since sdport will not switch to 1.8V again
        // if the card responds with S18A = 0 to ACMD41.
        //
        if ((MshcExtension->SignalingVoltage == SdSignalingVoltage18) &&
            !MshcExtension->CardPowerControlSupported) {
            //
            // Issue SEND_STATUS. If it fails, the card was either removed
            // or isn't actually initialized yet (RCA won't match -> timeout).
            // We will allow the voltage switch only in this case.
            //
            ULONG StatusRegister = 0;
            Status = MshcSendStatusCommand(MshcExtension, &StatusRegister);
            if (NT_SUCCESS(Status)) {
                MSHC_LOG_WARN(
                    MshcExtension->LogHandle,
                    MshcExtension,
                    "Not changing signaling for current card - power control unsupported!");
                return STATUS_SUCCESS;
            }
        }
        Switch18v = FALSE;
        break;

    case SdSignalingVoltage18:
        Switch18v = TRUE;
        break;

    default:
        NT_ASSERTMSG("Invalid signaling voltage!", FALSE);
        return STATUS_INVALID_PARAMETER;
    }

    Status = STATUS_SUCCESS;
    PlatformOperations = MshcExtension->PlatformOperations;

    if (Switch18v) {
        //
        // Temporarily disable all interrupts, we're checking
        // the status below.
        //
        MshcEnableGlobalInterrupt(MshcExtension, FALSE);

        //
        // Disable clock.
        //
        Clkena = MshcReadRegister(MshcExtension, MSHC_CLKENA);
        Clkena &= ~MSHC_CLKENA_CCLK_ENABLE(MshcExtension->SlotId);
        MshcWriteRegister(MshcExtension, MSHC_CLKENA, Clkena);
        MshcCiuUpdateClock(MshcExtension, MSHC_CMD_VOLT_SWITCH);
    }

    //
    // Set the internal regulator first.
    //
    UhsReg = MshcReadRegister(MshcExtension, MSHC_UHS_REG);
    if (Switch18v) {
        UhsReg |= MSHC_UHS_REG_VOLT_REG(MshcExtension->SlotId);
    } else {
        UhsReg &= ~MSHC_UHS_REG_VOLT_REG(MshcExtension->SlotId);
    }
    MshcWriteRegister(MshcExtension, MSHC_UHS_REG, UhsReg);

    //
    // Some controllers have an external regulator.
    //
    if (PlatformOperations->SetSignalingVoltage != NULL) {
        Status = PlatformOperations->SetSignalingVoltage(MshcExtension, Voltage);
    }

    if (Switch18v) {
        if (NT_SUCCESS(Status)) {
            //
            // Wait 10ms for regulator to stabilize.
            // Databook recommends 5ms.
            //
            SdPortWait(10000);

            //
            // Enable clock.
            //
            Clkena = MshcReadRegister(MshcExtension, MSHC_CLKENA);
            Clkena |= MSHC_CLKENA_CCLK_ENABLE(MshcExtension->SlotId);
            MshcWriteRegister(MshcExtension, MSHC_CLKENA, Clkena);
            MshcCiuUpdateClock(MshcExtension, MSHC_CMD_VOLT_SWITCH);

            //
            // Wait 2ms for card to toggle CMD & DAT lines.
            // Databook recommends 1 ms.
            //
            SdPortWait(2000);

            //
            // Check if switching was successful.
            //
            Rintsts = MshcReadRegister(MshcExtension, MSHC_RINTSTS);

            if ((Rintsts & (MSHC_INT_HTO | MSHC_INT_CMD)) !=
                (MSHC_INT_HTO | MSHC_INT_CMD)) {
                Status = STATUS_IO_DEVICE_ERROR;
            }

            //
            // Acknowledge interrupts.
            //
            MshcWriteRegister(MshcExtension, MSHC_RINTSTS, Rintsts);
        }

        //
        // Enable interrupts back.
        //
        MshcEnableGlobalInterrupt(MshcExtension, TRUE);
    }

    if (NT_SUCCESS(Status)) {
        MshcExtension->SignalingVoltage = Voltage;

        //
        // The card answered the voltage switch: it now stays at 1.8 V
        // until it loses power (rockchip_ops.cpp, RkCardAt18).
        //
        if (Voltage == SdSignalingVoltage18) {
            MshcExtension->RkCardAt18 = TRUE;
        }
    }

    return Status;
}

_Use_decl_annotations_
NTSTATUS
MshcExecuteTuning(
    _In_ PMSHC_EXTENSION MshcExtension
    )
{
    NTSTATUS Status;
    PMSHC_PLATFORM_OPERATIONS PlatformOperations;

    Status = STATUS_NOT_IMPLEMENTED;
    PlatformOperations = MshcExtension->PlatformOperations;

    MshcExtension->TuningPerformed = FALSE;
    MshcExtension->DataCrcErrorsSinceLastTuning = 0;
    MshcExtension->Bus.TuningResult = MSHC_TUNING_RESULT_NONE;     // diagnostic only

    if (PlatformOperations->ExecuteTuning != NULL) {
        Status = PlatformOperations->ExecuteTuning(MshcExtension);
    }

    MshcExtension->TuningPerformed = NT_SUCCESS(Status);

    //
    // Diagnostic only (BusState record).
    //
    InterlockedIncrement(&MshcExtension->Bus.TuningRuns);
    MshcExtension->Bus.TuningStatus = (ULONG)Status;
    if (!NT_SUCCESS(Status)) {
        InterlockedIncrement(&MshcExtension->Bus.TuningFailures);
        if (MshcExtension->Bus.TuningResult != MSHC_TUNING_RESULT_ALL_BAD) {
            MshcExtension->Bus.TuningResult = MSHC_TUNING_RESULT_FAILED;
        }
    }

    return Status;
}

//
// Interrupt helper routines
//

_Use_decl_annotations_
VOID
MshcEnableGlobalInterrupt(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ BOOLEAN Enable
    )
{
    ULONG Ctrl;

    Ctrl = MshcReadRegister(MshcExtension, MSHC_CTRL);
    if (Enable) {
        Ctrl |= MSHC_CTRL_INT_ENABLE;
    } else {
        Ctrl &= ~MSHC_CTRL_INT_ENABLE;
    }
    MshcWriteRegister(MshcExtension, MSHC_CTRL, Ctrl);
}

_Use_decl_annotations_
VOID
MshcEnableInterrupts(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ ULONG Intsts,
    _In_ ULONG Idsts
    )
{
    ULONG Intmask;

    Intmask = MshcReadRegister(MshcExtension, MSHC_INTMASK);
    Intmask |= Intsts;
    MshcWriteRegister(MshcExtension, MSHC_INTMASK, Intmask);

    if (Idsts) {
        Intmask = MshcReadRegister(MshcExtension, MSHC_IDINTEN);
        Intmask |= Idsts;
        MshcWriteRegister(MshcExtension, MSHC_IDINTEN, Intmask);
    }
}

_Use_decl_annotations_
VOID
MshcDisableInterrupts(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ ULONG Intsts,
    _In_ ULONG Idsts
    )
{
    ULONG Intmask;

    Intmask = MshcReadRegister(MshcExtension, MSHC_INTMASK);
    Intmask &= ~Intsts;
    MshcWriteRegister(MshcExtension, MSHC_INTMASK, Intmask);

    if (Idsts) {
        Intmask = MshcReadRegister(MshcExtension, MSHC_IDINTEN);
        Intmask &= ~Idsts;
        MshcWriteRegister(MshcExtension, MSHC_IDINTEN, Intmask);
    }
}

_Use_decl_annotations_
VOID
MshcAcknowledgeInterrupts(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ ULONG Intsts,
    _In_ ULONG Idsts
    )
{
    MshcWriteRegister(MshcExtension, MSHC_RINTSTS, Intsts);

    if (Idsts) {
        MshcWriteRegister(MshcExtension, MSHC_IDSTS, Idsts);
    }
}

_Use_decl_annotations_
VOID
MshcConvertIntStatusToStandardEvents(
    _In_ ULONG Intsts,
    _In_ ULONG Idsts,
    _Out_ PULONG Events,
    _Out_ PULONG Errors
    )
{
    *Events = 0;
    *Errors = 0;

    if (Intsts & (MSHC_INT_CMD)) {
        *Events |= SDPORT_EVENT_CARD_RESPONSE;
    }
    if (Intsts & MSHC_INT_DTO) {
        *Events |= SDPORT_EVENT_CARD_RW_END;
    }
    if (Intsts & MSHC_INT_TXDR) {
        *Events |= SDPORT_EVENT_BUFFER_EMPTY;
    }
    if (Intsts & MSHC_INT_RXDR) {
        *Events |= SDPORT_EVENT_BUFFER_FULL;
    }
    if (Intsts & MSHC_INT_CD) {
        *Events |= SDPORT_EVENT_CARD_CHANGE;
    }

    if (Idsts & (MSHC_IDINT_NIS | MSHC_IDINT_TI | MSHC_IDINT_RI)) {
        *Events |= SDPORT_EVENT_DMA_COMPLETE;
    }

    if ((Intsts & MSHC_INT_ERROR) || (Idsts & MSHC_IDINT_AIS)) {
        *Events |= SDPORT_EVENT_ERROR;

        if (Intsts & MSHC_INT_RTO) {
            *Errors |= SDPORT_ERROR_CMD_TIMEOUT;
        }
        if (Intsts & MSHC_INT_RCRC) {
            *Errors |= SDPORT_ERROR_CMD_CRC_ERROR;
        }
        if (Intsts & MSHC_INT_RE) {
            *Errors |= SDPORT_ERROR_CMD_END_BIT_ERROR;
            *Errors |= SDPORT_ERROR_CMD_INDEX_ERROR;
        }
        if (Intsts & MSHC_INT_DRTO) {
            *Errors |= SDPORT_ERROR_DATA_TIMEOUT;
        }
        if (Intsts & MSHC_INT_DCRC) {
            *Errors |= SDPORT_ERROR_DATA_CRC_ERROR;
        }
        if (Intsts & MSHC_INT_EBE) {
            *Errors |= SDPORT_ERROR_DATA_END_BIT_ERROR;
        }
        if (Intsts & (MSHC_INT_SBE |
                      MSHC_INT_HLE |
                      MSHC_INT_FRUN)) {
            *Errors |= SDPORT_GENERIC_IO_ERROR;
        }

        if (Idsts & (MSHC_IDINT_AIS | MSHC_IDINT_CES | MSHC_IDINT_DUI | MSHC_IDINT_FBE)) {
            *Errors |= SDPORT_ERROR_ADMA_ERROR;
        }
    }
}

_Use_decl_annotations_
VOID
MshcConvertStandardEventsToIntStatus(
    _In_ ULONG Events,
    _In_ ULONG Errors,
    _Out_ PULONG Intsts,
    _Out_ PULONG Idsts
    )
{
    *Intsts = 0;
    *Idsts = 0;

    if (Events & SDPORT_EVENT_CARD_RESPONSE) {
        *Intsts |= MSHC_INT_CMD;
    }
    if (Events & SDPORT_EVENT_CARD_RW_END) {
        *Intsts |= MSHC_INT_DTO;
    }
    if (Events & SDPORT_EVENT_BUFFER_EMPTY) {
        *Intsts |= MSHC_INT_TXDR;
    }
    if (Events & SDPORT_EVENT_BUFFER_FULL) {
        *Intsts |= MSHC_INT_RXDR;
    }
    if (Events & SDPORT_EVENT_CARD_CHANGE) {
        *Intsts |= MSHC_INT_CD;
    }

    if (Events & SDPORT_EVENT_DMA_COMPLETE) {
        *Idsts |= (MSHC_IDINT_NIS | MSHC_IDINT_TI | MSHC_IDINT_RI);
    }

    if (Events & SDPORT_EVENT_ERROR) {
        *Intsts |= MSHC_INT_ERROR;

        if (Errors & SDPORT_ERROR_CMD_TIMEOUT) {
            *Intsts |= MSHC_INT_RTO;
        }
        if (Errors & SDPORT_ERROR_CMD_CRC_ERROR) {
            *Intsts |= MSHC_INT_RCRC;
        }
        if (Errors & (SDPORT_ERROR_CMD_END_BIT_ERROR | SDPORT_ERROR_CMD_INDEX_ERROR)) {
            *Intsts |= MSHC_INT_RE;
        }
        if (Errors & SDPORT_ERROR_DATA_TIMEOUT) {
            *Intsts |= MSHC_INT_DRTO;
        }
        if (Errors & SDPORT_ERROR_DATA_CRC_ERROR) {
            *Intsts |= MSHC_INT_DCRC;
        }
        if (Errors & SDPORT_ERROR_DATA_END_BIT_ERROR) {
            *Intsts |= MSHC_INT_EBE;
        }
        if (Errors & SDPORT_GENERIC_IO_ERROR) {
            *Intsts |= (MSHC_INT_SBE |
                        MSHC_INT_HLE |
                        MSHC_INT_FRUN);
        }

        //
        // IDMAC errors are IDSTS/IDINTEN bits.  They used to land in the
        // RINTSTS/INTMASK value, where AIS, NIS, CES, DUI and FBE are DRTO,
        // RTO, RXDR, TXDR and CMD: enabling the error events unmasked the
        // FIFO data request interrupts, and clearing them cleared CMD done.
        //
        if (Errors & SDPORT_ERROR_ADMA_ERROR) {
            *Idsts |= (MSHC_IDINT_AIS | MSHC_IDINT_CES | MSHC_IDINT_DUI | MSHC_IDINT_FBE);
        }
    }
}

_Use_decl_annotations_
NTSTATUS
MshcConvertStandardErrorToStatus(
    _In_ ULONG Error
    )
{
    if (Error == 0) {
        return STATUS_SUCCESS;
    }

    if (Error & (SDPORT_ERROR_CMD_TIMEOUT | SDPORT_ERROR_DATA_TIMEOUT)) {
        return STATUS_IO_TIMEOUT;
    }

    if (Error & (SDPORT_ERROR_CMD_CRC_ERROR | SDPORT_ERROR_DATA_CRC_ERROR)) {
        return STATUS_CRC_ERROR;
    }

    if (Error & (SDPORT_ERROR_CMD_END_BIT_ERROR | SDPORT_ERROR_DATA_END_BIT_ERROR)) {
        return STATUS_DEVICE_DATA_ERROR;
    }

    if (Error & SDPORT_ERROR_CMD_INDEX_ERROR) {
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    if (Error & SDPORT_ERROR_BUS_POWER_ERROR) {
        return STATUS_DEVICE_POWER_FAILURE;
    }

    return STATUS_IO_DEVICE_ERROR;
}

//
// Request helper routines
//

_Use_decl_annotations_
NTSTATUS
MshcSendCommand(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ PSDPORT_REQUEST Request
    )
{
    PSDPORT_COMMAND Command;
    ULONG Cmd;
    NTSTATUS Status;

    //
    // Initialize transfer parameters if this command is a data command.
    //
    Command = &Request->Command;

    //
    // Time from the last DMA completion to this command: non-data commands
    // count as being in the gap, the next data command ends it.
    //
    if (MshcExtension->Xfer.LastDmaCompleteTick != 0) {
        if ((Command->TransferType == SdTransferTypeNone) ||
            (Command->TransferType == SdTransferTypeUndefined)) {
            InterlockedIncrement(&MshcExtension->Xfer.CommandsInGaps);
        } else {
            LONG64 Gap = KeQueryPerformanceCounter(NULL).QuadPart -
                         MshcExtension->Xfer.LastDmaCompleteTick;
            LONG64 Ms = (MshcExtension->Xfer.TickFrequency > 0) ?
                        Gap * 1000 / MshcExtension->Xfer.TickFrequency : 0;
            ULONG Bucket = (Ms < 1) ? 0 : (Ms < 10) ? 1 : (Ms < 50) ? 2 : (Ms < 200) ? 3 : 4;

            MshcExtension->Xfer.LastDmaCompleteTick = 0;
            InterlockedAdd64(&MshcExtension->Xfer.GapTicks, Gap);
            if (Gap > MshcExtension->Xfer.GapMaxTicks) {
                MshcExtension->Xfer.GapMaxTicks = Gap;
            }
            InterlockedIncrement(&MshcExtension->Xfer.Gaps);
            InterlockedIncrement(&MshcExtension->Xfer.GapBuckets[Bucket]);
        }
    }

    if ((Command->TransferType != SdTransferTypeNone) &&
        (Command->TransferType != SdTransferTypeUndefined)) {

        Status = MshcBuildTransfer(MshcExtension, Request);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }

        if (Command->TransferMethod == SdTransferMethodSgDma) {
            LONG Length = (LONG)MIN(Command->Length, (ULONG)MAXLONG);

            InterlockedIncrement(&MshcExtension->Xfer.DmaRequests);
            InterlockedAdd64(&MshcExtension->Xfer.DmaBytes, Command->Length);
            if (Length > MshcExtension->Xfer.MaxDmaLength) {
                MshcExtension->Xfer.MaxDmaLength = Length;
            }
            InterlockedExchange64(&MshcExtension->Xfer.DtoTick, 0);
            MshcExtension->Xfer.DmaIssueTick = KeQueryPerformanceCounter(NULL).QuadPart;
        } else {
            InterlockedIncrement(&MshcExtension->Xfer.PioRequests);
            InterlockedAdd64(&MshcExtension->Xfer.PioBytes, Command->Length);
        }
    }

    //
    // Set the command parameters based off the given request.
    //
    Cmd = (Command->Index << MSHC_CMD_INDEX_SHIFT) & MSHC_CMD_INDEX_MASK;
    Cmd |= MSHC_CMD_START_CMD;

    switch (Command->ResponseType) {
    case SdResponseTypeNone:
        break;

    case SdResponseTypeR1:
    case SdResponseTypeR5:
    case SdResponseTypeR6:
    case SdResponseTypeR1B:
    case SdResponseTypeR5B:
        Cmd |= MSHC_CMD_RESPONSE_EXPECT |
               MSHC_CMD_CHECK_RESPONSE_CRC;
        break;

    case SdResponseTypeR2:
        Cmd |= MSHC_CMD_RESPONSE_EXPECT |
               MSHC_CMD_CHECK_RESPONSE_CRC |
               MSHC_CMD_RESPONSE_LENGTH;
        break;

    case SdResponseTypeR3:
    case SdResponseTypeR4:
        Cmd |= MSHC_CMD_RESPONSE_EXPECT;
        break;

    default:
        NT_ASSERTMSG("Invalid response type!", FALSE);
        return STATUS_INVALID_PARAMETER;
    }

    if (Command->Index == SDCMD_GO_IDLE_STATE ||
        Command->Index == SDCMD_STOP_TRANSMISSION ||
        Command->Index == SDCMD_GO_INACTIVE_STATE) {
        Cmd |= MSHC_CMD_STOP_ABORT_CMD;
    }

    //
    // CMD52 is an abort only when it writes the CCCR ABORT register (0x06)
    // of function 0, which is the only case mainline dw_mmc flags
    // (dw_mci_prepare_command).  On the SD slot keep the old behaviour, which
    // flagged every CMD52; no SD memory card sends one.
    //
    if (Command->Index == SDCMD_IO_RW_DIRECT) {
        if (!MshcExtension->IsSdio ||
            ((Command->Argument & 0x80000000UL) != 0 &&
             ((Command->Argument >> 28) & 0x7) == 0 &&
             ((Command->Argument >> 9) & 0x1FFFF) == 0x06)) {
            Cmd |= MSHC_CMD_STOP_ABORT_CMD;
        }
    }

    if (Command->Index == SDCMD_VOLTAGE_SWITCH) {
        Cmd |= MSHC_CMD_VOLT_SWITCH;

        //
        // Disable clock auto-gating since it can interfere with
        // the voltage switch. It will be enabled back in a later
        // call to MshcSetClock().
        //
        ULONG Clkena = MshcReadRegister(MshcExtension, MSHC_CLKENA);
        Clkena &= ~MSHC_CLKENA_CCLK_LOW_POWER(MshcExtension->SlotId);
        MshcWriteRegister(MshcExtension, MSHC_CLKENA, Clkena);
        MshcCiuUpdateClock(MshcExtension, 0);
    }

    if (Request->Command.TransferType != SdTransferTypeNone &&
        Request->Command.TransferType != SdTransferTypeUndefined) {
        Cmd |= MSHC_CMD_DATA_EXPECTED;
        Cmd |= MSHC_CMD_WAIT_PRVDATA_COMPLETE;

        if (Request->Command.TransferDirection == SdTransferDirectionWrite) {
            Cmd |= MSHC_CMD_WR;
        }

        if (Request->Command.UseAutoCmd12 &&
            Request->Command.TransferType == SdTransferTypeMultiBlock) {
            Cmd |= MSHC_CMD_SEND_AUTO_STOP;
        }
    }

    Cmd |= MSHC_CMD_USE_HOLD_REG;

    if (!MshcExtension->CardInitialized) {
        Cmd |= MSHC_CMD_SEND_INITIALIZATION;
        MshcExtension->CardInitialized = TRUE;
    }

    //
    // Set the bitmask for the required events that will fire after
    // writing to the command register. Depending on the response
    // type or whether the command involves data transfer, we will need
    // to wait on a number of different events.
    //
    InterlockedAnd((PLONG)&MshcExtension->CurrentEvents, 0);
    InterlockedAnd((PLONG)&MshcExtension->CurrentErrors, 0);

    Request->RequiredEvents = SDPORT_EVENT_CARD_RESPONSE;

    if (Request->Command.TransferMethod == SdTransferMethodSgDma) {
        Request->RequiredEvents |= SDPORT_EVENT_CARD_RW_END;

    } else if (Request->Command.TransferMethod == SdTransferMethodPio) {
        if (Request->Command.TransferDirection == SdTransferDirectionRead) {
            Request->RequiredEvents |= SDPORT_EVENT_BUFFER_FULL;
        } else {
            Request->RequiredEvents |= SDPORT_EVENT_BUFFER_EMPTY;
        }

        MshcEnableInterrupts(MshcExtension, MSHC_INT_RXDR | MSHC_INT_TXDR, 0);
    }

    //
    // Issue the command.
    //
    MshcWriteRegister(MshcExtension, MSHC_CMDARG, Command->Argument);
    MshcWriteRegister(MshcExtension, MSHC_CMD, Cmd);

    return STATUS_PENDING;
}

_Use_decl_annotations_
NTSTATUS
MshcSetTransferMode(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ PSDPORT_REQUEST Request
    )
{
    USHORT BlockCount;
    USHORT BlockSize;
    ULONG Fifoth;

    NT_ASSERT(Request->Command.TransferMethod != SdTransferMethodUndefined);

    NT_ASSERT(
        (Request->Command.TransferDirection == SdTransferDirectionRead) ||
        (Request->Command.TransferDirection == SdTransferDirectionWrite));

    // Transfer length must be FIFO word aligned for now.
    NT_ASSERT(Request->Command.Length % sizeof(ULONG) == 0);

    BlockCount = Request->Command.BlockCount;
    BlockSize = Request->Command.BlockSize;

    MshcWriteRegister(MshcExtension, MSHC_BLKSIZ, BlockSize);
    MshcWriteRegister(MshcExtension, MSHC_BYTCNT, BlockCount * BlockSize);

    //
    // Write the FIFO watermarks and the DMA burst size the Build routine
    // chose (MshcBuildPioTransfer, MshcBuildDmaTransfer).
    //
    Fifoth = MshcExtension->Fifoth;
    MshcWriteRegister(MshcExtension, MSHC_FIFOTH, Fifoth);

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS
MshcBuildTransfer(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ PSDPORT_REQUEST Request
    )
{
    NTSTATUS Status;

    NT_ASSERT(Request->Command.TransferType != SdTransferTypeNone);

    NT_ASSERT(Request->Command.TransferMethod != SdTransferMethodUndefined);

    MshcExtension->CurrentTransferRemainingLength = Request->Command.Length;

    switch (Request->Command.TransferMethod) {
    case SdTransferMethodPio:
        Status = MshcBuildPioTransfer(MshcExtension, Request);
        break;

    case SdTransferMethodSgDma:
        Status = MshcBuildDmaTransfer(MshcExtension, Request);
        break;

    default:
        Status = STATUS_NOT_SUPPORTED;
        break;
    }

    return Status;
}

_Use_decl_annotations_
NTSTATUS
MshcStartTransfer(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ PSDPORT_REQUEST Request
    )
{
    NTSTATUS Status;

    NT_ASSERT(Request->Command.TransferType != SdTransferTypeNone);

    switch (Request->Command.TransferMethod) {
    case SdTransferMethodPio:
        Status = MshcStartPioTransfer(MshcExtension, Request);
        break;

    case SdTransferMethodSgDma:
        Status = MshcStartDmaTransfer(MshcExtension, Request);
        break;

    default:
        Status = STATUS_NOT_SUPPORTED;
        break;
    }

    return Status;
}

_Use_decl_annotations_
NTSTATUS
MshcBuildPioTransfer(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ PSDPORT_REQUEST Request
    )
{
    //
    // If the transfer length is less than the optimal FIFO threshold, then
    // use that as the threshold so we still get a Data Request interrupt.
    //
    MshcExtension->FifoThreshold = MIN(
        Request->Command.Length / sizeof(ULONG),
        MSHC_OPTIMAL_FIFO_THRESHOLD(MshcExtension->PlatformInfo->Capabilities.FifoDepth));

    MshcExtension->FifoDmaBurstSize = 0; // don't care
    MshcExtension->Fifoth =
        ((MshcExtension->FifoDmaBurstSize << MSHC_FIFOTH_DMA_MULTIPLE_TRANSACTION_SIZE_SHIFT) & MSHC_FIFOTH_DMA_MULTIPLE_TRANSACTION_SIZE_MASK) |
        (((MshcExtension->FifoThreshold - 1) << MSHC_FIFOTH_RX_WMARK_SHIFT) & MSHC_FIFOTH_RX_WMARK_MASK) |
        ((MshcExtension->FifoThreshold << MSHC_FIFOTH_TX_WMARK_SHIFT) & MSHC_FIFOTH_TX_WMARK_MASK);
    MshcExtension->IdmacLastDes0 = NULL;

    //
    // Disable IDMAC
    //
    ULONG Ctrl = MshcReadRegister(MshcExtension, MSHC_CTRL);
    if (Ctrl & MSHC_CTRL_USE_INTERNAL_DMAC) {
        Ctrl &= ~MSHC_CTRL_USE_INTERNAL_DMAC;
        MshcWriteRegister(MshcExtension, MSHC_CTRL, Ctrl);
        MshcWriteRegister(MshcExtension, MSHC_BMOD, 0);
    }

    return MshcSetTransferMode(MshcExtension, Request);
}

_Use_decl_annotations_
NTSTATUS
MshcBuildDmaTransfer(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ PSDPORT_REQUEST Request
    )
{
    NTSTATUS Status;
    ULONG Ctrl;
    ULONG Bmod;
    ULONG Intmask;

    MshcExtension->IdmacLastDes0 = NULL;

    if ((Request->Command.ScatterGatherList == NULL) ||
        (Request->Command.DmaVirtualAddress == NULL)) {
        return STATUS_INVALID_PARAMETER;
    }

    //
    // The FIFO data request interrupts belong to PIO; the IDMAC drains the
    // FIFO itself (mainline dw_mci_submit_data_dma masks them too).
    //
    Intmask = MshcReadRegister(MshcExtension, MSHC_INTMASK);
    Intmask &= ~(MSHC_INT_RXDR | MSHC_INT_TXDR);
    MshcWriteRegister(MshcExtension, MSHC_INTMASK, Intmask);

    MshcExtension->FifoThreshold =
        MSHC_OPTIMAL_FIFO_THRESHOLD(MshcExtension->PlatformInfo->Capabilities.FifoDepth);
    MshcExtension->FifoDmaBurstSize = 0;
    MshcExtension->Fifoth = MshcIdmacFifoth(
        MshcExtension->PlatformInfo->Capabilities.FifoDepth,
        Request->Command.BlockSize);

    Status = MshcSetTransferMode(MshcExtension, Request);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    //
    // Reset the DMA interface and the IDMAC before every transfer, as
    // mainline dw_mci_idmac_start_dma does: the previous transfer may have
    // been PIO, or one that ended in an error.  Both bits clear themselves.
    //
    Status = MshcResetWait(MshcExtension, MSHC_CTRL_DMA_RESET);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Bmod = MshcReadRegister(MshcExtension, MSHC_BMOD);
    MshcWriteRegister(MshcExtension, MSHC_BMOD, Bmod | MSHC_BMOD_SWR);

    //
    // Build the descriptor table in sdport's common buffer.
    //
    Status = MshcCreateIdmacDescriptorTable(MshcExtension, Request);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    //
    // The table is in uncached memory and the IDMAC reads it as soon as it
    // is enabled: make every descriptor write visible before the register
    // writes that start it (mainline: wmb() before DBADDR/BMOD).
    //
    KeMemoryBarrier();
#if defined(_M_ARM64)
    __dsb(_ARM64_BARRIER_SY);
#endif

    MshcWriteRegister(MshcExtension, MSHC_IDSTS, MSHC_IDINT_ALL);
    MshcWriteRegister(
        MshcExtension,
        MSHC_DBADDR,
        Request->Command.DmaPhysicalAddress.LowPart);

    //
    // Select the IDMAC, then enable it with fixed bursts, then poll demand
    // so it fetches the first descriptor.
    //
    Ctrl = MshcReadRegister(MshcExtension, MSHC_CTRL);
    Ctrl |= MSHC_CTRL_USE_INTERNAL_DMAC;
    MshcWriteRegister(MshcExtension, MSHC_CTRL, Ctrl);

    Bmod = MshcReadRegister(MshcExtension, MSHC_BMOD);
    Bmod |= MSHC_BMOD_DE | MSHC_BMOD_FB;
    MshcWriteRegister(MshcExtension, MSHC_BMOD, Bmod);

    MshcWriteRegister(MshcExtension, MSHC_PLDMND, 1);

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS
MshcStartPioTransfer(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ PSDPORT_REQUEST Request
    )
{
    ULONG CurrentEvents;
    ULONG SubTransferLength;

    NT_ASSERT((Request->Command.TransferDirection == SdTransferDirectionRead) ||
              (Request->Command.TransferDirection == SdTransferDirectionWrite));

    CurrentEvents = InterlockedAnd((PLONG)&MshcExtension->CurrentEvents, 0);

    //
    // PIO transfers are paced by RX/TX Data Request interrupts, which signal when
    // there are a minimum of FifoThreshold words to read or free space to write
    // respectively.
    //
    SubTransferLength = MshcExtension->FifoThreshold * sizeof(ULONG);

    if (Request->Command.TransferDirection == SdTransferDirectionRead) {
        MshcReadDataPort(
            MshcExtension,
            (PULONG)Request->Command.DataBuffer,
            MshcExtension->FifoThreshold);
    } else  {
        MshcWriteDataPort(
            MshcExtension,
            (PULONG)Request->Command.DataBuffer,
            MshcExtension->FifoThreshold);
    }

    //
    // We have to acknowledge Data Request interrupts right after the transfer,
    // even though this should also happen in the ISR. Otherwise the FIFO may start
    // misbehaving.
    //
    if (!gCrashdumpMode) {
        MshcAcknowledgeInterrupts(MshcExtension, MSHC_INT_RXDR | MSHC_INT_TXDR, 0);
    }

    MshcExtension->CurrentTransferRemainingLength -= SubTransferLength;

    if (MshcExtension->CurrentTransferRemainingLength > 0) {
        Request->Command.DataBuffer += SubTransferLength;
        if (Request->Command.TransferDirection == SdTransferDirectionRead) {
            Request->RequiredEvents |= SDPORT_EVENT_BUFFER_FULL;

        } else {
            Request->RequiredEvents |= SDPORT_EVENT_BUFFER_EMPTY;
        }

        Request->Status = STATUS_MORE_PROCESSING_REQUIRED;

        //
        // We've disabled these in the ISR. Enable them back to chain the transfer.
        //
        MshcEnableInterrupts(MshcExtension, MSHC_INT_RXDR | MSHC_INT_TXDR, 0);

    } else {
        Request->Status = STATUS_SUCCESS;

        if ((CurrentEvents & SDPORT_EVENT_CARD_RW_END) == 0) {
            InterlockedOr((PLONG)&Request->RequiredEvents, SDPORT_EVENT_CARD_RW_END);

            //
            // A DTO that came in since CurrentEvents was taken above found no
            // CARD_RW_END asked for, so MshcRequestDpc only recorded it.
            // Take it now.  (If the DPC sees the request ask for it first, it
            // completes the request itself; MshcCompleteRequest completes a
            // request to sdport only once.)
            //
            if (InterlockedAnd((PLONG)&MshcExtension->CurrentEvents,
                               ~(LONG)SDPORT_EVENT_CARD_RW_END) & SDPORT_EVENT_CARD_RW_END) {
                InterlockedAnd((PLONG)&Request->RequiredEvents, ~(LONG)SDPORT_EVENT_CARD_RW_END);
                CurrentEvents |= SDPORT_EVENT_CARD_RW_END;
                InterlockedIncrement(&MshcExtension->Watchdog.LateDtos);
            }
        }

        if ((CurrentEvents & SDPORT_EVENT_CARD_RW_END) != 0) {
            MshcCompleteRequest(MshcExtension, Request, Request->Status);
        }
    }

    return STATUS_PENDING;
}

_Use_decl_annotations_
NTSTATUS
MshcStartDmaTransfer(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ PSDPORT_REQUEST Request
    )
{
    MshcExtension->CurrentTransferRemainingLength = 0;

    Request->Status = STATUS_SUCCESS;
    MshcCompleteRequest(MshcExtension, Request, Request->Status);

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID
MshcCompleteRequest(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ PSDPORT_REQUEST Request,
    _In_ NTSTATUS Status
    )
{
    volatile ULONG *LastDes0;

    //
    // A DMA transfer is over for the CPU only once the IDMAC has closed its
    // last descriptor.  DTO says the card side is done; on a read the IDMAC
    // may still be writing the FIFO's last words to memory (mainline waits
    // for RI/TI as well as DTO for the same reason).  The descriptor is in
    // uncached common buffer, so its OWN bit is the IDMAC's own word on it.
    // FIFO depth at bus speed is a few microseconds at most.
    //
    LastDes0 = (volatile ULONG *)InterlockedExchangePointer(
        (PVOID volatile *)&MshcExtension->IdmacLastDes0, NULL);
    if ((LastDes0 != NULL) && (Status == STATUS_SUCCESS) &&
        (Request->Command.TransferMethod == SdTransferMethodSgDma)) {
        ULONG Waits;

        for (Waits = 0; Waits < 1000; Waits++) {
            if ((*LastDes0 & MSHC_IDMAC_DES0_OWN) == 0) {
                break;
            }
            KeStallExecutionProcessor(1);
        }

        if (Waits != 0) {
            InterlockedIncrement(&MshcExtension->Xfer.OwnWaits);
        }

        if ((*LastDes0 & MSHC_IDMAC_DES0_OWN) != 0) {
            InterlockedIncrement(&MshcExtension->Xfer.OwnTimeouts);
            MSHC_LOG_ERROR(
                MshcExtension->LogHandle,
                MshcExtension,
                "IDMAC did not close the last descriptor (DES0:0x%08lx IDSTS:0x%08lx)",
                *LastDes0,
                MshcReadRegister(MshcExtension, MSHC_IDSTS));
            Status = STATUS_IO_DEVICE_ERROR;
        }
    }

    Request->Status = Status;

    if (!NT_SUCCESS(Status) && (Request != MshcExtension->LocalRequest)) {
        InterlockedIncrement(&MshcExtension->ErrLog.RequestErrors);
        MshcErrLogAdd(MshcExtension, 1, Request->Command.Index, Request->Command.Argument, (ULONG)Status);
        MshcBusStateKick(MshcExtension);
    }

    //
    // Busy signal may still be asserted after R1b and R5b commands
    // or write transfers. We have to wait for it to be deasserted before
    // being able to issue a new command.
    //
    // In case of writes, it consistently takes over 500 us for deassertion.
    // Queue a work item so we don't block this long at DISPATCH_LEVEL.
    //
    if ((Status == STATUS_SUCCESS) && (Request->RequiredEvents == 0) &&
        ((Request->Command.ResponseType == SdResponseTypeR1B) ||
         (Request->Command.ResponseType == SdResponseTypeR5B) ||
         (Request->Command.TransferDirection == SdTransferDirectionWrite))) {
        if (MshcIsDataBusy(MshcExtension)) {
            //
            // The work item takes the request it was queued for, not
            // whatever OutstandingRequest is by the time it runs.  A local
            // request waits here instead: it lives on a stack that may be
            // gone before a work item gets to it.
            //
            if ((MshcExtension->CompleteRequestBusyWorkItem != NULL) &&
                (KeGetCurrentIrql() == DISPATCH_LEVEL) &&
                (Request != MshcExtension->LocalRequest) &&
                (InterlockedCompareExchangePointer(
                    (PVOID volatile *)&MshcExtension->BusyRequest, Request, NULL) == NULL)) {
                InterlockedIncrement(&MshcExtension->BusyWorkerActive);
                IoQueueWorkItem(
                    MshcExtension->CompleteRequestBusyWorkItem,
                    MshcCompleteRequestBusyWorker,
                    CriticalWorkQueue,
                    MshcExtension);
            } else {
                MshcCompleteRequestAfterBusy(MshcExtension, Request);
            }
            return;
        }
    }

    if ((Request->Type == SdRequestTypeCommandWithTransfer) &&
        (Request->Status != STATUS_MORE_PROCESSING_REQUIRED)) {
        if (!NT_SUCCESS(Request->Status)) {
            InterlockedIncrement(&MshcExtension->Xfer.DataErrors);
        } else if ((Request->Command.TransferMethod == SdTransferMethodSgDma) &&
                   (MshcExtension->Xfer.DmaIssueTick != 0)) {
            LONG64 Now = KeQueryPerformanceCounter(NULL).QuadPart;
            LONG64 Dto = InterlockedExchange64(&MshcExtension->Xfer.DtoTick, 0);

            InterlockedAdd64(&MshcExtension->Xfer.DmaTicks, Now - MshcExtension->Xfer.DmaIssueTick);
            if (Dto != 0) {
                InterlockedAdd64(&MshcExtension->Xfer.IssueToDtoTicks, Dto - MshcExtension->Xfer.DmaIssueTick);
                InterlockedAdd64(&MshcExtension->Xfer.DtoToCompleteTicks, Now - Dto);
            }
            MshcExtension->Xfer.DmaIssueTick = 0;
            MshcExtension->Xfer.LastDmaCompleteTick = Now;
        }
        MshcSdioDiagKick(MshcExtension);
    }

    if (Request->Type == SdRequestTypeCommandNoTransfer) {
        MSHC_LOG_INFO(
            MshcExtension->LogHandle,
            MshcExtension,
            "Type:%!REQUESTTYPE! %s%d(0x%08X) %!STATUS!",
            Request->Type,
            (Request->Command.Class == SdCommandClassApp ? "ACMD" : "CMD"),
            Request->Command.Index,
            Request->Command.Argument,
            Status);
    } else {
        MSHC_LOG_INFO(
            MshcExtension->LogHandle,
            MshcExtension,
            "Type:%!REQUESTTYPE! %s%d(0x%08X) %s %s(Blocks:%lu, Length:%lu) %!STATUS!",
            Request->Type,
            (Request->Command.Class == SdCommandClassApp ? "ACMD" : "CMD"),
            Request->Command.Index,
            Request->Command.Argument,
            Request->Command.TransferMethod == SdTransferMethodSgDma ? "DMA" : "PIO",
            (Request->Command.TransferDirection == SdTransferDirectionRead ? "Read" : "Write"),
            Request->Command.BlockCount,
            Request->Command.Length,
            Status);
    }

    //
    // Release the outstanding request if it completed successfully.
    // Otherwise keep it around, because sdport will call ResetHost
    // and we need to know what kind of request failed there.
    //
    if ((Request->Status == STATUS_SUCCESS) ||
        (Request->Status == STATUS_MORE_PROCESSING_REQUIRED))
        if ((PSDPORT_REQUEST)InterlockedExchangePointer(
            (PVOID volatile *)&MshcExtension->OutstandingRequest, NULL) != Request) {
            NT_ASSERTMSG("Request mismatch", FALSE);
        }

    //
    // WORKAROUND:
    // If the card was removed, complete the request with failure
    // to avoid a crash in sdport.
    //
    if (!MshcIsCardInserted(MshcExtension)) {
        Request->Status = STATUS_IO_DEVICE_ERROR;

        MSHC_LOG_WARN(
            MshcExtension->LogHandle,
            MshcExtension,
            "Card removed - failing outstanding request!");
    }

    //
    // A local request ends here: MshcIssueRequestSynchronously is polling
    // for LocalRequestPending to drop.
    //
    if (Request == MshcExtension->LocalRequest) {
        InterlockedExchange(&MshcExtension->LocalRequestPending, 0);
        return;
    }

    //
    // Anything else goes back to sdport only if it is the request sdport
    // gave us and has not had back.  sdport finds the slot through a field
    // past the public SDPORT_REQUEST and completes the request in a DPC, so
    // a pointer it does not own, or one it owns but already had back, ends
    // in a read through a bogus slot (0xD1 in SdhostCompleteRequest).
    //
    if ((Request != NULL) &&
        (InterlockedCompareExchangePointer(
            (PVOID volatile *)&MshcExtension->SdportRequest, NULL, Request) == Request)) {
        SdPortCompleteRequest(Request, Request->Status);
        return;
    }

    InterlockedIncrement(&MshcExtension->Diag.RefusedCompletions);
    MshcExtension->Diag.LastRefusedCmd = (Request != NULL) ? Request->Command.Index : 0xFFFFFFFF;
    MshcExtension->Diag.LastRefusedStatus = (Request != NULL) ? (ULONG)Request->Status : 0;
    MSHC_LOG_ERROR(
        MshcExtension->LogHandle,
        MshcExtension,
        "Refusing to complete request 0x%p to sdport: not the one it issued",
        Request);
}

_Use_decl_annotations_
VOID
MshcCompleteRequestBusyWorker(
    _In_opt_ PDEVICE_OBJECT DeviceObject,
    _In_ PVOID Context
    )
{
    UNREFERENCED_PARAMETER(DeviceObject);

    PMSHC_EXTENSION MshcExtension;
    PSDPORT_REQUEST Request;

    MshcExtension = (PMSHC_EXTENSION)Context;

    Request = (PSDPORT_REQUEST)InterlockedExchangePointer(
        (PVOID volatile *)&MshcExtension->BusyRequest, NULL);
    if ((Request != NULL) && !MshcExtension->Shutdown) {
        MshcCompleteRequestAfterBusy(MshcExtension, Request);
    }

    //
    // Last touch of the extension: MshcCleanup waits for this before it
    // frees the work item.
    //
    InterlockedDecrement(&MshcExtension->BusyWorkerActive);
}

_Use_decl_annotations_
VOID
MshcCompleteRequestAfterBusy(
    PMSHC_EXTENSION MshcExtension,
    PSDPORT_REQUEST Request
    )
{
    NTSTATUS Status;

    Status = MshcWaitDataIdle(MshcExtension);

    //
    // Busy is over (or timed out), so this cannot loop back here: either
    // the status is now an error or the data line reads idle.
    //
    if (NT_SUCCESS(Status) && MshcIsDataBusy(MshcExtension)) {
        Status = STATUS_IO_TIMEOUT;
    }

    MshcCompleteRequest(MshcExtension, Request, Status);
}

_Use_decl_annotations_
NTSTATUS
MshcCreateIdmacDescriptorTable(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ PSDPORT_REQUEST Request
    )
{
    MSHC_IDMAC_BUILDER Builder;
    PSCATTER_GATHER_LIST SgList;
    ULONG Index;
    int Result;

    SgList = Request->Command.ScatterGatherList;

    MshcIdmacBegin(
        &Builder,
        (PMSHC_IDMAC_DESCRIPTOR)Request->Command.DmaVirtualAddress,
        (MSHC_U64)Request->Command.DmaPhysicalAddress.QuadPart,
        MshcIdmacCapacityFor(Request->Command.Length));

    for (Index = 0; Index < SgList->NumberOfElements; Index++) {
        (VOID)MshcIdmacAppend(
            &Builder,
            (MSHC_U64)SgList->Elements[Index].Address.QuadPart,
            SgList->Elements[Index].Length);
    }

    Result = MshcIdmacFinish(&Builder);

    //
    // The list must describe exactly the transfer the controller is told
    // about (BYTCNT), or the IDMAC runs out of descriptors or the card of
    // data.
    //
    if ((Result == MSHC_IDMAC_OK) && (Builder.Bytes != Request->Command.Length)) {
        Result = MSHC_IDMAC_E_LENGTH;
    }

    if (Result != MSHC_IDMAC_OK) {
        InterlockedIncrement(&MshcExtension->Xfer.BuildErrors);
        MshcExtension->Xfer.LastBuildError = (ULONG)Result;
        MSHC_LOG_ERROR(
            MshcExtension->LogHandle,
            MshcExtension,
            "IDMAC table refused: error %d, %lu elements, %lu bytes",
            Result,
            SgList->NumberOfElements,
            Request->Command.Length);
        return STATUS_INVALID_PARAMETER;
    }

    if ((LONG)SgList->NumberOfElements > MshcExtension->Xfer.MaxSgElements) {
        MshcExtension->Xfer.MaxSgElements = (LONG)SgList->NumberOfElements;
    }
    if ((LONG)Builder.Count > MshcExtension->Xfer.MaxDescriptors) {
        MshcExtension->Xfer.MaxDescriptors = (LONG)Builder.Count;
    }

    MshcExtension->IdmacLastDes0 =
        (volatile ULONG *)&Builder.Table[Builder.Count - 1].Des0;

    MSHC_LOG_TRACE(
        MshcExtension->LogHandle,
        MshcExtension,
        "PhysicalAddress:0x%p, VirtualAddress:0x%p, Count:%lu",
        (PVOID)(Request->Command.DmaPhysicalAddress.LowPart),
        Request->Command.DmaVirtualAddress,
        Builder.Count);

    return STATUS_SUCCESS;
}

//
// Retire a local request before the stack frame it lives in goes away:
// nothing may refer to it after this returns.  OutstandingRequest is kept on
// an error completion (for ResetHost) and on a timeout nothing completed it
// at all, so drop it here if it is still this request; then wait for any
// LocalRequestDpc that already picked it up.
//
static
VOID
MshcEndLocalRequest(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ PSDPORT_REQUEST Request
    )
{
    ULONG Waits;

    InterlockedExchange(&MshcExtension->LocalRequestPending, 0);
    InterlockedExchangePointer((PVOID volatile *)&MshcExtension->LocalRequest, NULL);
    InterlockedCompareExchangePointer(
        (PVOID volatile *)&MshcExtension->OutstandingRequest, NULL, Request);

    if (!gCrashdumpMode) {
        (VOID)KeRemoveQueueDpc(&MshcExtension->LocalRequestDpc);

        for (Waits = 0; Waits < 100000; Waits++) {
            if (InterlockedCompareExchange(&MshcExtension->LocalDpcActive, 0, 0) == 0) {
                break;
            }
            SdPortWait(1);
        }
    }
}

_Use_decl_annotations_
NTSTATUS
MshcIssueRequestSynchronously(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ PSDPORT_REQUEST Request,
    _In_ ULONG TimeoutUs,
    _In_ BOOLEAN ErrorRecovery
    )
{
    NTSTATUS Status;
    ULONG Retry;

    const ULONG PollWaitUs = 10;

    //
    // Mark the request as local before it can complete, so that
    // MshcCompleteRequest ends it here and never hands it to sdport.
    //
    InterlockedExchangePointer((PVOID volatile *)&MshcExtension->LocalRequest, Request);
    InterlockedExchange(&MshcExtension->LocalRequestPending, 1);

    Status = MshcSlotIssueRequest(MshcExtension, Request);
    if (Status != STATUS_PENDING) {
        Request->Status = Status;
        MshcEndLocalRequest(MshcExtension, Request);
        return Status;
    }

    for (Retry = DIV_CEIL(TimeoutUs, PollWaitUs);
         (Retry > 0) || (TimeoutUs == 0);
         Retry--) {
        if (gCrashdumpMode) {
            //
            // Interrupts are disabled in crashdump mode.
            //
            ULONG Events = 0;
            ULONG Errors = 0;
            BOOLEAN CardChange = FALSE;
            BOOLEAN SdioInterrupt = FALSE;
            BOOLEAN Tuning = FALSE;
            BOOLEAN Handled = FALSE;

            Handled = MshcSlotInterrupt(
                        MshcExtension,
                        &Events,
                        &Errors,
                        &CardChange,
                        &SdioInterrupt,
                        &Tuning);
            if (Handled) {
                MshcRequestDpc(MshcExtension, Request, Events, Errors);
            }
        }

        if (!MshcExtension->LocalRequestPending) {
            break;
        }

        SdPortWait(PollWaitUs);
    }

    if ((TimeoutUs != 0) && (Retry == 0)) {
        MSHC_LOG_ERROR(MshcExtension->LogHandle, MshcExtension, "Timeout");
        Request->Status = STATUS_IO_TIMEOUT;
        InterlockedIncrement(&MshcExtension->Diag.LocalTimeouts);
    }

    //
    // The request ends now whatever state it is in.  The error recovery
    // below issues local commands of its own, so it comes after this.
    //
    MshcEndLocalRequest(MshcExtension, Request);

    if (ErrorRecovery && !NT_SUCCESS(Request->Status)) {
        SDPORT_BUS_OPERATION BusOperation;
        BusOperation.Type = SdResetHost;

        BusOperation.Parameters.ResetType = SdResetTypeCmd;
        MshcSlotIssueBusOperation(MshcExtension, &BusOperation);

        if ((Request->Command.TransferType != SdTransferTypeNone) &&
            (Request->Command.TransferType != SdTransferTypeUndefined)) {
            BusOperation.Parameters.ResetType = SdResetTypeDat;
            MshcSlotIssueBusOperation(MshcExtension, &BusOperation);
        }
    }

    return Request->Status;
}

_Use_decl_annotations_
VOID
MshcLocalRequestDpc(
    _In_ PKDPC Dpc,
    _In_ PVOID DeferredContext,
    _In_ PVOID SystemArgument1,
    _In_ PVOID SystemArgument2
    )
{
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);

    PSDPORT_REQUEST Request;
    ULONG Events;
    ULONG Errors;

    PMSHC_EXTENSION MshcExtension = (PMSHC_EXTENSION)DeferredContext;

    //
    // Count this run before looking at the local request, so that
    // MshcEndLocalRequest, which clears the pointer first and then waits for
    // the count, cannot return while the request is in use here.
    //
    InterlockedIncrement(&MshcExtension->LocalDpcActive);

    Request = (PSDPORT_REQUEST)InterlockedCompareExchangePointer(
        (PVOID volatile*)&MshcExtension->LocalRequest, NULL, NULL);

    //
    // Only the local request on the bus.  This DPC is queued from the ISR
    // while a local command is pending, and can run after it has ended,
    // when OutstandingRequest is gone or belongs to sdport again.
    //
    if ((Request != NULL) &&
        InterlockedCompareExchange(&MshcExtension->LocalRequestPending, 0, 0) &&
        (InterlockedCompareExchangePointer(
            (PVOID volatile*)&MshcExtension->OutstandingRequest, NULL, NULL) == Request)) {

        Events = InterlockedCompareExchange((PLONG)&MshcExtension->CurrentEvents, 0, 0);
        Errors = InterlockedCompareExchange((PLONG)&MshcExtension->CurrentErrors, 0, 0);

        MshcRequestDpc(DeferredContext, Request, Events, Errors);
    } else {
        InterlockedIncrement(&MshcExtension->Diag.StaleLocalDpcs);
    }

    InterlockedDecrement(&MshcExtension->LocalDpcActive);
}

//
// Local command routines
//

_Use_decl_annotations_
NTSTATUS
MshcSendStopCommand(
    _In_ PMSHC_EXTENSION MshcExtension
    )
{
    SDPORT_REQUEST Request;

    RtlZeroMemory(&Request, sizeof(Request));

    Request.Command.Index = SDCMD_STOP_TRANSMISSION;
    Request.Command.Class = SdCommandClassStandard;
    Request.Command.ResponseType = SdResponseTypeR1B;
    Request.Command.TransferType = SdTransferTypeNone;
    Request.Command.Argument = 0;

    //
    // Send the command.
    // Don't request error recovery since this function
    // is already called as part of the reset sequence.
    //
    Request.Type = SdRequestTypeCommandNoTransfer;

    return MshcIssueRequestSynchronously(MshcExtension, &Request, 1000000, FALSE);
}

_Use_decl_annotations_
NTSTATUS
MshcSendStatusCommand(
    _In_ PMSHC_EXTENSION MshcExtension,
    _Out_ PULONG StatusRegister
    )
{
    NTSTATUS Status;
    SDPORT_REQUEST Request;

    RtlZeroMemory(&Request, sizeof(Request));

    Request.Command.Index = SDCMD_SEND_STATUS;
    Request.Command.Class = SdCommandClassStandard;
    Request.Command.ResponseType = SdResponseTypeR1;
    Request.Command.TransferType = SdTransferTypeNone;
    Request.Command.Argument = MshcExtension->CardRca << 16;

    //
    // Send the command.
    //
    Request.Type = SdRequestTypeCommandNoTransfer;

    Status = MshcIssueRequestSynchronously(MshcExtension, &Request, 50000, TRUE);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    MshcSlotGetResponse(MshcExtension, &Request.Command, StatusRegister);

    return Status;
}

_Use_decl_annotations_
NTSTATUS
MshcSendTuningCommand(
    _In_ PMSHC_EXTENSION MshcExtension
    )
{
    static const UCHAR TuningBlock4BitPattern[] = {
        0xff, 0x0f, 0xff, 0x00, 0xff, 0xcc, 0xc3, 0xcc,
        0xc3, 0x3c, 0xcc, 0xff, 0xfe, 0xff, 0xfe, 0xef,
        0xff, 0xdf, 0xff, 0xdd, 0xff, 0xfb, 0xff, 0xfb,
        0xbf, 0xff, 0x7f, 0xff, 0x77, 0xf7, 0xbd, 0xef,
        0xff, 0xf0, 0xff, 0xf0, 0x0f, 0xfc, 0xcc, 0x3c,
        0xcc, 0x33, 0xcc, 0xcf, 0xff, 0xef, 0xff, 0xee,
        0xff, 0xfd, 0xff, 0xfd, 0xdf, 0xff, 0xbf, 0xff,
        0xbb, 0xff, 0xf7, 0xff, 0xf7, 0x7f, 0x7b, 0xde
    };

    static const UCHAR TuningBlock8BitPattern[] = {
        0xff, 0xff, 0x00, 0xff, 0xff, 0xff, 0x00, 0x00,
        0xff, 0xff, 0xcc, 0xcc, 0xcc, 0x33, 0xcc, 0xcc,
        0xcc, 0x33, 0x33, 0xcc, 0xcc, 0xcc, 0xff, 0xff,
        0xff, 0xee, 0xff, 0xff, 0xff, 0xee, 0xee, 0xff,
        0xff, 0xff, 0xdd, 0xff, 0xff, 0xff, 0xdd, 0xdd,
        0xff, 0xff, 0xff, 0xbb, 0xff, 0xff, 0xff, 0xbb,
        0xbb, 0xff, 0xff, 0xff, 0x77, 0xff, 0xff, 0xff,
        0x77, 0x77, 0xff, 0x77, 0xbb, 0xdd, 0xee, 0xff,
        0xff, 0xff, 0xff, 0x00, 0xff, 0xff, 0xff, 0x00,
        0x00, 0xff, 0xff, 0xcc, 0xcc, 0xcc, 0x33, 0xcc,
        0xcc, 0xcc, 0x33, 0x33, 0xcc, 0xcc, 0xcc, 0xff,
        0xff, 0xff, 0xee, 0xff, 0xff, 0xff, 0xee, 0xee,
        0xff, 0xff, 0xff, 0xdd, 0xff, 0xff, 0xff, 0xdd,
        0xdd, 0xff, 0xff, 0xff, 0xbb, 0xff, 0xff, 0xff,
        0xbb, 0xbb, 0xff, 0xff, 0xff, 0x77, 0xff, 0xff,
        0xff, 0x77, 0x77, 0xff, 0x77, 0xbb, 0xdd, 0xee
    };

    NTSTATUS Status;
    SDPORT_REQUEST Request;
    UCHAR DataBuffer[128];
    PUCHAR TuningBlockPattern;

    RtlZeroMemory(&Request, sizeof(Request));
    RtlZeroMemory(&DataBuffer, sizeof(DataBuffer));

    switch (MshcExtension->BusSpeed) {
    case SdBusSpeedSDR50:
    case SdBusSpeedSDR104:
        Request.Command.Index = SDCMD_SEND_TUNING_BLOCK;
        break;
    case SdBusSpeedHS200:
    case SdBusSpeedHS400:
        Request.Command.Index = SDCMD_EMMC_SEND_TUNING_BLOCK;
        break;
    default:
        NT_ASSERTMSG("Unexpected bus speed!", FALSE);
        return STATUS_INVALID_PARAMETER;
    }
    Request.Command.Class = SdCommandClassStandard;
    Request.Command.ResponseType = SdResponseTypeR1;
    Request.Command.TransferType = SdTransferTypeSingleBlock;
    Request.Command.TransferDirection = SdTransferDirectionRead;
    Request.Command.TransferMethod = SdTransferMethodPio;
    Request.Command.Argument = 0;

    if (MshcExtension->BusWidth == SdBusWidth8Bit) {
        TuningBlockPattern = (PUCHAR)TuningBlock8BitPattern;
        Request.Command.BlockSize = 128;
    }
    else {
        TuningBlockPattern = (PUCHAR)TuningBlock4BitPattern;
        Request.Command.BlockSize = 64;
    }
    Request.Command.BlockCount = 1;
    Request.Command.Length = Request.Command.BlockSize * Request.Command.BlockCount;
    Request.Command.DataBuffer = DataBuffer;

    //
    // Send the command
    //
    Request.Type = SdRequestTypeCommandWithTransfer;

    Status = MshcIssueRequestSynchronously(MshcExtension, &Request, 1000000, TRUE);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    //
    // Perform the block transfer
    //
    Request.Type = SdRequestTypeStartTransfer;

    do {
        Status = MshcIssueRequestSynchronously(MshcExtension, &Request, 1000000, TRUE);
    } while (Status == STATUS_MORE_PROCESSING_REQUIRED);

    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    //
    // Ensure the tuning block matches the pattern
    //
    if (!RtlEqualMemory(Request.Command.DataBuffer, TuningBlockPattern, Request.Command.Length)) {
        return STATUS_IO_DEVICE_ERROR;
    }

    return STATUS_SUCCESS;
}

//
// General utility routines
//

_Use_decl_annotations_
VOID
MshcReadDataPort(
    _In_ PMSHC_EXTENSION MshcExtension,
    _Out_writes_all_(Length) PULONG Buffer,
    _In_ ULONG Length
    )
{
    MshcReadRegisterBufferUlong(MshcExtension, MSHC_FIFO_BASE, Buffer, Length);
}

_Use_decl_annotations_
VOID
MshcWriteDataPort(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_reads_(Length) PULONG Buffer,
    _In_ ULONG Length
    )
{
    MshcWriteRegisterBufferUlong(MshcExtension, MSHC_FIFO_BASE, Buffer, Length);
}

_Use_decl_annotations_
NTSTATUS
MshcResetWait(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ ULONG Mask
    )
{
    ULONG Ctrl;
    ULONG Retry;

    Ctrl = MshcReadRegister(MshcExtension, MSHC_CTRL);
    Ctrl |= Mask;
    MshcWriteRegister(MshcExtension, MSHC_CTRL, Ctrl);

    for (Retry = 300; Retry > 0; Retry--) {
        Ctrl = MshcReadRegister(MshcExtension, MSHC_CTRL);
        if ((Ctrl & Mask) == 0) {
            return STATUS_SUCCESS;
        }
        SdPortWait(1);
    }

    MSHC_LOG_ERROR(MshcExtension->LogHandle, MshcExtension, "Timeout (CTRL:%lx)", Ctrl);
    return STATUS_IO_TIMEOUT;
}

_Use_decl_annotations_
BOOLEAN
MshcIsDataBusy(
    _In_ PMSHC_EXTENSION MshcExtension
    )
{
    return (MshcReadRegister(MshcExtension, MSHC_STATUS) & MSHC_STATUS_DATA_BUSY) != 0;
}

_Use_decl_annotations_
NTSTATUS
MshcWaitDataIdle(
    _In_ PMSHC_EXTENSION MshcExtension
    )
{
    ULONG Status;
    ULONG Retry;

    for (Retry = 100000; Retry > 0; Retry--) {
        Status = MshcReadRegister(MshcExtension, MSHC_STATUS);
        if ((Status & MSHC_STATUS_DATA_BUSY) == 0) {
            return STATUS_SUCCESS;
        }
        SdPortWait(1);
    }

    MSHC_LOG_ERROR(MshcExtension->LogHandle, MshcExtension, "Timeout (STATUS:%lx)", Status);
    return STATUS_IO_TIMEOUT;
}

_Use_decl_annotations_
NTSTATUS
MshcCiuUpdateClock(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ ULONG Flags
    )
{
    ULONG Cmd;
    ULONG Retry;

    // Busy is expected during voltage switch.
    if ((Flags & MSHC_CMD_VOLT_SWITCH) == 0) {
        MshcWaitDataIdle(MshcExtension);
    }

    MshcWriteRegister(MshcExtension, MSHC_CMDARG, 0);

    Cmd = MSHC_CMD_WAIT_PRVDATA_COMPLETE |
          MSHC_CMD_UPDATE_CLOCK_REGS_ONLY |
          MSHC_CMD_START_CMD |
          Flags;

    MshcWriteRegister(MshcExtension, MSHC_CMD, Cmd);

    for (Retry = 200000; Retry > 0; Retry--) {
        Cmd = MshcReadRegister(MshcExtension, MSHC_CMD);
        if ((Cmd & MSHC_CMD_START_CMD) == 0) {
            return STATUS_SUCCESS;
        }
        SdPortWait(1);
    }

    MSHC_LOG_ERROR(MshcExtension->LogHandle, MshcExtension, "Timeout (CMD:%lx)", Cmd);
    return STATUS_IO_TIMEOUT;
}

_Use_decl_annotations_
BOOLEAN
MshcIsCardInserted(
    _In_ PMSHC_EXTENSION MshcExtension
    )
{
    ULONG Cdetect;

    if (MshcExtension->PlatformInfo->Capabilities.BrokenCd ||
        MshcExtension->PlatformInfo->Capabilities.NonRemovable) {
        return TRUE;
    }

    Cdetect = MshcReadRegister(MshcExtension, MSHC_CDETECT);

    return (Cdetect & MSHC_CDETECT_CARD_DETECT_N(MshcExtension->SlotId)) == 0;
}

_Use_decl_annotations_
BOOLEAN
MshcIsCardWriteProtected(
    _In_ PMSHC_EXTENSION MshcExtension
    )
{
    ULONG Wrtprt;

    Wrtprt = MshcReadRegister(MshcExtension, MSHC_WRTPRT);

    return (Wrtprt & MSHC_WRTPRT_WRITE_PROTECT(MshcExtension->SlotId)) != 0;
}

_Use_decl_annotations_
NTSTATUS
MshcQueryAcpiPlatformCapabilities(
    _In_ PDEVICE_OBJECT Pdo,
    _Out_ PMSHC_PLATFORM_CAPABILITIES Capabilities
    )
{
    NTSTATUS Status;
    PACPI_EVAL_OUTPUT_BUFFER OutputBuffer = nullptr;
    const ACPI_METHOD_ARGUMENT UNALIGNED* Properties = nullptr;

    Status = AcpiQueryDsd(Pdo, &OutputBuffer);
    if (!NT_SUCCESS(Status)) {
        MSHC_LOG_ERROR(
            DriverLogHandle,
            NULL,
            "AcpiQueryDsd() failed. Status: %!STATUS!",
            Status);
        goto Cleanup;
    }

    Status = AcpiParseDsdAsDeviceProperties(OutputBuffer, &Properties);
    if (!NT_SUCCESS(Status)) {
        MSHC_LOG_ERROR(
            DriverLogHandle,
            NULL,
            "AcpiParseDsdAsDeviceProperties() failed. Status: %!STATUS!",
            Status);
        goto Cleanup;
    }

    AcpiDevicePropertiesQueryIntegerValue(Properties, "clock-frequency", &Capabilities->ClockFrequency);
    AcpiDevicePropertiesQueryIntegerValue(Properties, "max-frequency", &Capabilities->MaxFrequency);
    AcpiDevicePropertiesQueryIntegerValue(Properties, "fifo-depth", &Capabilities->FifoDepth);
    AcpiDevicePropertiesQueryIntegerValue(Properties, "bus-width", &Capabilities->BusWidth);
    Status = AcpiDevicePropertiesQueryIntegerValue(Properties, "cap-sd-highspeed", &Capabilities->SupportHighSpeed);
    if (!NT_SUCCESS(Status)) {
        AcpiDevicePropertiesQueryIntegerValue(Properties, "cap-mmc-highspeed", &Capabilities->SupportHighSpeed);
    }
    AcpiDevicePropertiesQueryIntegerValue(Properties, "sd-uhs-ddr50", &Capabilities->SupportDdr50);
    AcpiDevicePropertiesQueryIntegerValue(Properties, "sd-uhs-sdr50", &Capabilities->SupportSdr50);
    AcpiDevicePropertiesQueryIntegerValue(Properties, "sd-uhs-sdr104", &Capabilities->SupportSdr104);
    AcpiDevicePropertiesQueryIntegerValue(Properties, "mmc-hs200-1_8v", &Capabilities->SupportHs200);
    AcpiDevicePropertiesQueryIntegerValue(Properties, "no-1-8-v", &Capabilities->No18vRegulator);
    AcpiDevicePropertiesQueryIntegerValue(Properties, "broken-cd", &Capabilities->BrokenCd);
    AcpiDevicePropertiesQueryIntegerValue(Properties, "non-removable", &Capabilities->NonRemovable);
    AcpiDevicePropertiesQueryIntegerValue(Properties, "cap-sdio-irq", &Capabilities->CapSdioIrq);
    AcpiDevicePropertiesQueryIntegerValue(Properties, "rockchip,vqmmc-rk806-pldo", &Capabilities->VqmmcRk806Pldo);
    AcpiDevicePropertiesQueryIntegerValue(Properties, "rockchip,vqmmc-rk806-i2c-base", &Capabilities->VqmmcRk806I2cBase);
    AcpiDevicePropertiesQueryIntegerValue(Properties, "rockchip,vqmmc-rk806-i2c-addr", &Capabilities->VqmmcRk806I2cAddr);
    AcpiDevicePropertiesQueryIntegerValue(Properties, "rockchip,vqmmc-gpio-reg", &Capabilities->VqmmcGpioReg);
    AcpiDevicePropertiesQueryIntegerValue(Properties, "rockchip,vqmmc-gpio-bit", &Capabilities->VqmmcGpioBit);
    AcpiDevicePropertiesQueryIntegerValue(Properties, "rockchip,vqmmc-gpio-3v3-level", &Capabilities->VqmmcGpio3v3Level);
    AcpiDevicePropertiesQueryIntegerValue(Properties, "no-sdio", &Capabilities->NoSdio);

    Status = STATUS_SUCCESS;

Cleanup:

    if (OutputBuffer != nullptr) {
        ExFreePoolWithTag(OutputBuffer, ACPI_TAG_EVAL_OUTPUT_BUFFER);
    }

    return Status;
}

_Use_decl_annotations_
MSHC_PLATFORM_TYPE
MshcGetPlatformType(
    _In_ PDEVICE_OBJECT Pdo
    )
{
    NTSTATUS Status;
    HANDLE Key = NULL;
    UNICODE_STRING ValueName = RTL_CONSTANT_STRING(L"PlatformType");
    ULONG Value;
    MSHC_PLATFORM_TYPE PlatformType = MshcPlatformUnknown;

    Status = IoOpenDeviceRegistryKey(Pdo, PLUGPLAY_REGKEY_DEVICE, KEY_READ, &Key);
    if (!NT_SUCCESS(Status)) {
        goto Cleanup;
    }

    Status = RegKeyQueryUlongValue(Key, &ValueName, &Value);
    if (!NT_SUCCESS(Status)) {
        goto Cleanup;
    }

    PlatformType = (MSHC_PLATFORM_TYPE)Value;

Cleanup:
    if (Key != NULL) {
        ZwClose(Key);
    }

    return PlatformType;
}

_Use_decl_annotations_
PMSHC_PLATFORM_DRIVER_DATA
MshcGetPlatformDriverData(
    _In_ MSHC_PLATFORM_TYPE PlatformType
    )
{
    for (ULONG Index = 0; Index < ARRAYSIZE(SupportedPlatforms); Index++) {
        if (PlatformType == SupportedPlatforms[Index].Info.Type) {
            return &SupportedPlatforms[Index];
        }
    }

    return NULL;
}

_Use_decl_annotations_
NTSTATUS
MshcMiniportInitialize(
    _In_ PSD_MINIPORT Miniport
    )
{
    NTSTATUS Status;
    PMSHC_PLATFORM_INFO_LIST_ENTRY Entry = NULL;
    PDEVICE_OBJECT Pdo;
    MSHC_PLATFORM_TYPE PlatformType;
    PMSHC_PLATFORM_DRIVER_DATA PlatformDriverData;

    Entry = (PMSHC_PLATFORM_INFO_LIST_ENTRY)ExAllocatePoolZero(
        NonPagedPoolNx,
        sizeof(MSHC_PLATFORM_INFO_LIST_ENTRY),
        MSHC_ALLOC_TAG);

    if (Entry == NULL) {
        Status = STATUS_INSUFFICIENT_RESOURCES;
        MSHC_LOG_ERROR(DriverLogHandle, NULL, "Failed to allocate list entry!");
        goto Exit;
    }

    Entry->MiniportFdo = (PDEVICE_OBJECT)Miniport->ConfigurationInfo.DeviceObject;

    Pdo = Entry->MiniportFdo->DeviceObjectExtension->AttachedTo;

    PlatformType = MshcGetPlatformType(Pdo);
    MSHC_LOG_INFO(
        DriverLogHandle,
        NULL,
        "Platform type: %!PLATFORMTYPE!",
        PlatformType);

    PlatformDriverData = MshcGetPlatformDriverData(PlatformType);
    if (PlatformDriverData == NULL) {
        Status = STATUS_NOT_SUPPORTED;
        MSHC_LOG_ERROR(DriverLogHandle, NULL, "Failed to get platform driver data!");
        goto Exit;
    }

    RtlCopyMemory(&Entry->PlatformInfo, &PlatformDriverData->Info, sizeof(MSHC_PLATFORM_INFO));

    //
    // The ACPI HID says which SoC this is (rk_mshc_soc.h). One the table
    // does not name is refused here, before the slot is set up.
    //
    {
        WCHAR Ids[RK_SOC_HWID_CHARS];
        ULONG IdChars;
        int Hid;

        Status = RkSocQueryHardwareIds(Entry->MiniportFdo, Ids, &IdChars);
        Hid = NT_SUCCESS(Status) ?
            RkSocMatchHid((const RK_SOC_WCHAR *)Ids, IdChars, RkMshcSocHids,
                          (unsigned int)RK_MSHC_SOC_HID_COUNT) : -1;
        if (Hid < 0) {
            WCHAR Text[160];

            (VOID)RtlStringCchPrintfW(Text, ARRAYSIZE(Text),
                L"dwcmshc: not started: hardware ID %ws (0x%08X) names no "
                L"SD/SDIO controller this driver knows, so the SoC is unknown",
                NT_SUCCESS(Status) ? Ids : L"?", Status);
            RkSocLogRefusal(Entry->MiniportFdo, STATUS_NOT_SUPPORTED, Text);
            Status = STATUS_NOT_SUPPORTED;
            goto Exit;
        }
        Entry->PlatformInfo.RkHid = (ULONG)Hid;
        MSHC_LOG_INFO(DriverLogHandle, NULL, "HID %s", RkMshcSocHids[Hid]);
    }

    Status = MshcQueryAcpiPlatformCapabilities(Pdo, &Entry->PlatformInfo.Capabilities);
    if (!NT_SUCCESS(Status)) {
        Status = STATUS_ACPI_INVALID_DATA;
        goto Exit;
    }

    if ((Entry->PlatformInfo.Capabilities.ClockFrequency == 0) &&
        (PlatformDriverData->Operations.SetClock == NULL)) {
        Status = STATUS_ACPI_INVALID_DATA;
        MSHC_LOG_ERROR(DriverLogHandle, NULL, "Missing platform clock info!");
        goto Exit;
    }

    ExAcquireFastMutex(&gPlatformInfoListLock);
    InsertTailList(gPlatformInfoList, &Entry->ListEntry);
    ExReleaseFastMutex(&gPlatformInfoListLock);

Exit:
    if (!NT_SUCCESS(Status) && (Entry != NULL)) {
        ExFreePoolWithTag(Entry, MSHC_ALLOC_TAG);
    }

    return Status;
}

_Use_decl_annotations_
VOID
MshcLogInit(
    PMSHC_EXTENSION MshcExtension
    )
{
    //
    // After WPP is enabled for the driver, WPP creates a default IFR log.
    // The buffer size of the default log to which WPP prints is 4096 bytes.
    // For a debug build, the buffer is 24576 bytes.
    //
    RECORDER_LOG_CREATE_PARAMS recorderLogCreateParams;
    RECORDER_LOG_CREATE_PARAMS_INIT(&recorderLogCreateParams, nullptr);

    //
    // NOTE: Actual log size may be adjusted down by WPP.
    //
    recorderLogCreateParams.TotalBufferSize = MSHC_RECORDER_TOTAL_BUFFER_SIZE;
    recorderLogCreateParams.ErrorPartitionSize = MSHC_RECORDER_ERROR_PARTITION_SIZE;
    RtlStringCchPrintfA(recorderLogCreateParams.LogIdentifier,
        sizeof(recorderLogCreateParams.LogIdentifier),
        MSHC_RECORDER_LOG_ID,
        (ULONG)(ULONG_PTR)MshcExtension->PhysicalAddress);

    NTSTATUS status = WppRecorderLogCreate(
        &recorderLogCreateParams,
        &MshcExtension->LogHandle);
    if (!NT_SUCCESS(status)) {
        NT_ASSERTMSG("Unable to create trace log recorder - default log will be used instead", FALSE);
        MshcExtension->LogHandle = WppRecorderLogGetDefault();
    }
}

_Use_decl_annotations_
VOID
MshcLogCleanup(
    PMSHC_EXTENSION MshcExtension
    )
{
    RECORDER_LOG LogHandle = MshcExtension->LogHandle;
    RECORDER_LOG DefaultLog = WppRecorderLogGetDefault();

    //
    // Anything that still logs for this slot after Cleanup (sdport keeps the
    // interrupt connected a little longer) goes to the driver's default log,
    // which lives until MshcDriverUnload.  The default log is never deleted
    // here: MshcLogInit falls back to it when it cannot create one.
    //
    MshcExtension->LogHandle = DefaultLog;

    if ((LogHandle != NULL) && (LogHandle != DefaultLog)) {
        WppRecorderLogDelete(LogHandle);
    }
}

_Use_decl_annotations_
NTSTATUS
RegKeyQueryUlongValue(
    _In_ HANDLE Key,
    _In_ PUNICODE_STRING ValueName,
    _Out_ PULONG Value
    )
{
    NTSTATUS Status;
    UCHAR Buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    ULONG ResultLength;

    Status = ZwQueryValueKey(
        Key,
        ValueName,
        KeyValuePartialInformation,
        Buffer,
        sizeof(Buffer),
        &ResultLength);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    *Value = *((PULONG)&((PKEY_VALUE_PARTIAL_INFORMATION)Buffer)->Data);

    return Status;
}
