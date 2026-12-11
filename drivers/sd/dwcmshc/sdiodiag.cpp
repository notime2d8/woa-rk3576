/*++

Copyright (c) 2026 Jiaxing Hu <gahing@gahingwoo.com>

SPDX-License-Identifier: GPL-2.0-only

Module Name:

    sdiodiag.cpp

Abstract:

    Registry breadcrumbs.

    The RK3576 SDIO controller (sdio: mmc@2a320000) records the Wi-Fi
    bring-up counters (docs/WIFI.md, W2) and the transfer counters in

        HKLM\SYSTEM\CurrentControlSet\Services\dwcmshc\SdioDiag

    and flushes the key after each update, so the values survive a hang or a
    bugcheck on a full Windows install.  The SD slot records the bus setup
    and the transfer counters (DMA or PIO, request sizes, time on the
    controller) in

        HKLM\SYSTEM\CurrentControlSet\Services\dwcmshc\SdDiag

    at most once a second and without the flush, so a benchmark pays a few
    registry writes a second and no hive flushes.

    Off by default.  Each update dirties the SYSTEM hive, and on the SD slot
    Windows boots from, writing the hive back is card I/O that queues the
    next update, so the hive never settles.  The keys are written only when

        HKLM\SYSTEM\CurrentControlSet\Services\dwcmshc\Parameters\RegistryDiag

    is a non-zero REG_DWORD when the driver starts.  Without it no work item
    is allocated and nothing here touches the registry.

    The counters are updated from the request, response, interrupt and
    bus-operation paths, at any IRQL up to DIRQL for the interlocked ones.
    Updates are queued only at DISPATCH_LEVEL or below (MshcSdioDiagKick
    refuses above it).  At most one work item is in flight, and it waits
    before taking its snapshot, so a burst of commands costs one write.

    The live bus state (9.99.0.4) is separate and on by default: after a
    bus operation (clock, width, speed mode, signalling voltage, tuning,
    reset) a second work item writes what the bus is running at to

        HKLM\SYSTEM\CurrentControlSet\Services\dwcmshc\BusState\<base>

    where <base> is the controller's address (2A310000 for TF1).  sdport
    issues bus operations only while it sets a card up, so this costs a few
    registry writes per card initialisation and none during I/O.  It is off
    when Parameters\BusStateDiag is a REG_DWORD of 0.  The same values go
    into the RegistryDiag keys when those are on.

Environment:

    Kernel mode only.

--*/

#include "precomp.h"
#pragma hdrstop

#include "trace.h"

#include "dwcmshc.h"
#include "driver_version.h"

#define SDIO_DIAG_KEY_PATH  L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Services\\dwcmshc\\SdioDiag"
#define SD_DIAG_KEY_PATH    L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Services\\dwcmshc\\SdDiag"

//
// The SD slot whose vqmmc this driver sets (UHS-I test mode) records into its
// own key, with the vqmmc values added, so the second SD slot can't overwrite
// it.
//
#define SD_UHS_DIAG_KEY_PATH L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Services\\dwcmshc\\SdUhsDiag"
#define SD_UHS_DIAG2_KEY_PATH L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Services\\dwcmshc\\SdUhsDiag2"

//
// The breadcrumbs are written only when this value is a non-zero REG_DWORD.
//
#define DIAG_PARAMETERS_KEY_PATH L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Services\\dwcmshc\\Parameters"
#define DIAG_ENABLE_VALUE_NAME   L"RegistryDiag"

//
// The live bus state: one subkey per controller under BUS_STATE_KEY_PATH,
// written unless BUS_STATE_ENABLE_VALUE_NAME is a REG_DWORD of 0.
//
#define BUS_STATE_KEY_PATH          L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Services\\dwcmshc\\BusState"
#define BUS_STATE_ENABLE_VALUE_NAME L"BusStateDiag"
#define BUS_STATE_VERSION           1
#define BUS_STATE_DELAY_MS          500

//
// Bumped whenever the set of values changes, so a reading can be matched to
// the build that wrote it.
//
#define SDIO_DIAG_VERSION   6

static
ULONG64
SdioDiagTicksToUs(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ LONG64 Ticks
    )
{
    LONG64 Frequency = MshcExtension->Xfer.TickFrequency;

    if ((Frequency <= 0) || (Ticks <= 0)) {
        return 0;
    }
    return (ULONG64)(Ticks / Frequency) * 1000000ULL +
           (ULONG64)(Ticks % Frequency) * 1000000ULL / (ULONG64)Frequency;
}

static
VOID
SdioDiagSetQword(
    _In_ HANDLE Key,
    _In_ PCWSTR Name,
    _In_ ULONG64 Value
    )
{
    UNICODE_STRING ValueName;

    RtlInitUnicodeString(&ValueName, Name);
    (VOID)ZwSetValueKey(Key, &ValueName, 0, REG_QWORD, &Value, sizeof(Value));
}

static
VOID
SdioDiagSetDword(
    _In_ HANDLE Key,
    _In_ PCWSTR Name,
    _In_ ULONG Value
    )
{
    UNICODE_STRING ValueName;

    RtlInitUnicodeString(&ValueName, Name);
    (VOID)ZwSetValueKey(Key, &ValueName, 0, REG_DWORD, &Value, sizeof(Value));
}

static
VOID
SdioDiagSetString(
    _In_ HANDLE Key,
    _In_ PCWSTR Name,
    _In_ PCWSTR Value
    )
{
    UNICODE_STRING ValueName;
    UNICODE_STRING Text;

    RtlInitUnicodeString(&ValueName, Name);
    RtlInitUnicodeString(&Text, Value);
    (VOID)ZwSetValueKey(
        Key,
        &ValueName,
        0,
        REG_SZ,
        (PVOID)Value,
        (ULONG)Text.Length + sizeof(WCHAR));
}

//
// A short text being put together: appends are dropped once it is full, and
// it is always terminated.
//
typedef struct _DIAG_TEXT {
    WCHAR Buffer[96];
    ULONG Length;
} DIAG_TEXT;

static
VOID
DiagTextAppend(
    _Inout_ DIAG_TEXT *Text,
    _In_ PCWSTR String
    )
{
    while ((*String != L'\0') && (Text->Length < ARRAYSIZE(Text->Buffer) - 1)) {
        Text->Buffer[Text->Length++] = *String++;
    }
    Text->Buffer[Text->Length] = L'\0';
}

static
VOID
DiagTextAppendNumber(
    _Inout_ DIAG_TEXT *Text,
    _In_ ULONG Value,
    _In_ ULONG MinDigits
    )
{
    WCHAR Digits[11];
    ULONG Count = 0;

    do {
        Digits[Count++] = (WCHAR)(L'0' + (Value % 10));
        Value /= 10;
    } while ((Value != 0) && (Count < ARRAYSIZE(Digits) - 1));

    while ((Count < MinDigits) && (Count < ARRAYSIZE(Digits) - 1)) {
        Digits[Count++] = L'0';
    }

    while ((Count > 0) && (Text->Length < ARRAYSIZE(Text->Buffer) - 1)) {
        Text->Buffer[Text->Length++] = Digits[--Count];
    }
    Text->Buffer[Text->Length] = L'\0';
}

static
PCWSTR
DiagBusSpeedName(
    _In_ ULONG Speed
    )
{
    static const PCWSTR Names[] = {
        L"Undefined", L"Normal", L"High", L"SDR12", L"SDR25",
        L"SDR50", L"DDR50", L"SDR104", L"HS200", L"HS400"
    };

    return (Speed < ARRAYSIZE(Names)) ? Names[Speed] : L"Unknown";
}

static
PCWSTR
DiagBusOpName(
    _In_ ULONG Type
    )
{
    static const PCWSTR Names[] = {
        L"None", L"ResetHw", L"ResetHost", L"SetClock", L"SetVoltage",
        L"SetPower", L"SetBusWidth", L"SetBusSpeed", L"SetSignalingVoltage",
        L"SetDriveStrength", L"SetDriverType", L"SetPresetValue",
        L"SetBlockGapInterrupt", L"ExecuteTuning"
    };

    return (Type < ARRAYSIZE(Names)) ? Names[Type] : L"Unknown";
}

static
PCWSTR
DiagTuningResultName(
    _In_ ULONG Result
    )
{
    static const PCWSTR Names[] = {
        L"Not run", L"Tuned", L"All phases good, default phase", L"All phases bad", L"Failed"
    };

    return (Result < ARRAYSIZE(Names)) ? Names[Result] : L"Unknown";
}

//
// The bus as the last bus operation left it (MshcBusStateRecord in
// dwcmshc.cpp), into Key.  Reads the extension only, never the hardware.
// The fields are read without a lock while a bus operation may be changing
// them; that operation queues another write when it is done, so the last
// write is of a settled state.
//
static
VOID
SdioDiagWriteBus(
    _In_ HANDLE Key,
    _In_ PMSHC_EXTENSION MshcExtension
    )
{
    DIAG_TEXT Text;
    LARGE_INTEGER Now;
    ULONG64 Seconds;
    ULONG Days;
    ULONG SecondOfDay;
    ULONG Era;
    ULONG DayOfEra;
    ULONG YearOfEra;
    ULONG DayOfYear;
    ULONG MonthIndex;
    ULONG Year;
    ULONG Month;
    ULONG Day;
    ULONG Speed = (ULONG)MshcExtension->BusSpeed;
    ULONG Ctype = MshcExtension->Bus.Ctype;
    ULONG WidthBits;
    ULONG Selector = MshcExtension->RkVqmmcSelector;
    ULONG VoltBit = ((MshcExtension->Bus.UhsReg & MSHC_UHS_REG_VOLT_REG(MshcExtension->SlotId)) != 0) ? 1 : 0;
    ULONG DdrBit = ((MshcExtension->Bus.UhsReg & MSHC_UHS_REG_DDR_REG(MshcExtension->SlotId)) != 0) ? 1 : 0;
    ULONG Millivolts;
    ULONG ClockEnabled = ((MshcExtension->Bus.Clkena & MSHC_CLKENA_CCLK_ENABLE(MshcExtension->SlotId)) != 0) ? 1 : 0;
    ULONG TuningResult = MshcExtension->Bus.TuningResult;

    if ((Ctype & (MSHC_CTYPE_CARD_WIDTH_8 << MshcExtension->SlotId)) != 0) {
        WidthBits = 8;
    } else if ((Ctype & (MSHC_CTYPE_CARD_WIDTH_4 << MshcExtension->SlotId)) != 0) {
        WidthBits = 4;
    } else {
        WidthBits = 1;
    }

    //
    // The signalling level on the lines.  Where the driver sets vqmmc itself
    // (RK806 PLDO or GPIO switch) it is the selector last written and read
    // back, 500 mV + 12.5 mV a step.  Otherwise all there is to go by is the
    // controller's own 1.8 V bit.
    //
    if (Selector != 0) {
        Millivolts = (500000 + Selector * 12500) / 1000;
    } else {
        Millivolts = VoltBit ? 1800 : 3300;
    }

    SdioDiagSetDword(Key, L"BusStateVersion", BUS_STATE_VERSION);
    SdioDiagSetString(Key, L"DriverVersion", MSHC_DRIVER_VERSION_STRING);

    SdioDiagSetDword(Key, L"BusSpeedMode", Speed);
    SdioDiagSetString(Key, L"BusSpeedName", DiagBusSpeedName(Speed));
    SdioDiagSetDword(Key, L"BusSpeedRequested", MshcExtension->Bus.RequestedSpeed);

    SdioDiagSetDword(Key, L"ActualCardClockHz", MshcExtension->Bus.CardClockHz);
    SdioDiagSetDword(Key, L"CardClockEnabled", ClockEnabled);
    SdioDiagSetDword(Key, L"ClockSourceHz", MshcExtension->Bus.SourceHz);
    SdioDiagSetDword(Key, L"ClockSourceFromCru", MshcExtension->Bus.CruValid);
    SdioDiagSetDword(Key, L"CruClkSel", MshcExtension->Bus.CruClkSel);
    SdioDiagSetDword(Key, L"ControllerClkDiv", MshcExtension->Bus.Clkdiv);
    SdioDiagSetDword(Key, L"ControllerClkEna", MshcExtension->Bus.Clkena);
    SdioDiagSetDword(Key, L"ClockRequestedKhz", MshcExtension->Bus.RequestedClockKhz);
    SdioDiagSetDword(Key, L"ClockGrantedKhz", MshcExtension->BusFrequencyKhz);

    SdioDiagSetDword(Key, L"BusWidthBits", WidthBits);
    SdioDiagSetDword(Key, L"ControllerCtype", Ctype);

    SdioDiagSetDword(Key, L"SignalingMillivolts", Millivolts);
    SdioDiagSetString(Key, L"SignalingVoltageName", (Millivolts == 1800) ? L"1.8 V" : (Millivolts == 3300) ? L"3.3 V" : L"Other");
    SdioDiagSetDword(Key, L"SignalingFromVqmmc", (Selector != 0) ? 1 : 0);
    SdioDiagSetDword(Key, L"SignalingRequested", MshcExtension->Bus.RequestedVoltage);
    SdioDiagSetDword(Key, L"ControllerUhsReg", MshcExtension->Bus.UhsReg);
    SdioDiagSetDword(Key, L"Controller18VBit", VoltBit);
    SdioDiagSetDword(Key, L"ControllerDdrBit", DdrBit);
    SdioDiagSetDword(Key, L"CardAt18V", MshcExtension->RkCardAt18 ? 1 : 0);
    SdioDiagSetDword(Key, L"VqmmcSelector", Selector);
    SdioDiagSetDword(Key, L"VqmmcStartSelector", MshcExtension->RkVqmmcStartSelector);
    SdioDiagSetDword(Key, L"VqmmcErrors", (ULONG)MshcExtension->RkVqmmcErrors);
    SdioDiagSetDword(Key, L"VqmmcLastError", MshcExtension->RkVqmmcLastError);

    SdioDiagSetDword(Key, L"TuningPerformed", MshcExtension->TuningPerformed ? 1 : 0);
    SdioDiagSetDword(Key, L"TuningResult", TuningResult);
    SdioDiagSetString(Key, L"TuningResultName", DiagTuningResultName(TuningResult));
    SdioDiagSetDword(Key, L"TuningStatus", MshcExtension->Bus.TuningStatus);
    SdioDiagSetDword(Key, L"TuningPhase", MshcExtension->Bus.TuningPhase);
    SdioDiagSetDword(Key, L"TuningWindow", MshcExtension->Bus.TuningWindow);
    SdioDiagSetDword(Key, L"TuningRanges", MshcExtension->Bus.TuningRanges);
    SdioDiagSetDword(Key, L"TuningRuns", (ULONG)MshcExtension->Bus.TuningRuns);
    SdioDiagSetDword(Key, L"TuningFailures", (ULONG)MshcExtension->Bus.TuningFailures);
    SdioDiagSetDword(Key, L"DataCrcErrorsSinceTuning", MshcExtension->DataCrcErrorsSinceLastTuning);
    SdioDiagSetDword(Key, L"SamplePhase", MshcExtension->Bus.SamplePhase);
    SdioDiagSetDword(Key, L"DrivePhase", MshcExtension->Bus.DrivePhase);

    SdioDiagSetDword(Key, L"BusChanges", (ULONG)MshcExtension->Bus.Changes);
    SdioDiagSetDword(Key, L"BusOperations", (ULONG)MshcExtension->Diag.BusOps);
    SdioDiagSetDword(Key, L"BusOperationFailures", (ULONG)MshcExtension->Bus.Failures);
    SdioDiagSetDword(Key, L"ClockSets", (ULONG)MshcExtension->Bus.ClockSets);
    SdioDiagSetDword(Key, L"WidthSets", (ULONG)MshcExtension->Bus.WidthSets);
    SdioDiagSetDword(Key, L"SpeedSets", (ULONG)MshcExtension->Bus.SpeedSets);
    SdioDiagSetDword(Key, L"VoltageSwitches", (ULONG)MshcExtension->Bus.VoltageSwitches);
    SdioDiagSetDword(Key, L"LastOperation", MshcExtension->Bus.LastOpType);
    SdioDiagSetString(Key, L"LastOperationName", DiagBusOpName(MshcExtension->Bus.LastOpType));
    SdioDiagSetDword(Key, L"LastOperationStatus", MshcExtension->Bus.LastOpStatus);
    SdioDiagSetDword(Key, L"LastFailedOperation", MshcExtension->Bus.LastFailedOpType);
    SdioDiagSetDword(Key, L"LastFailedStatus", MshcExtension->Bus.LastFailedOpStatus);

    //
    // Error log (9.99.0.9).  The first write of a boot moves the ring the
    // previous boot left into PrevErrorRing, so a freeze that needed a
    // restart can still be read afterwards.
    //
    if (!MshcExtension->ErrLog.Carried) {
        struct {
            KEY_VALUE_PARTIAL_INFORMATION Info;
            UCHAR Room[sizeof(MshcExtension->ErrLog.Ring) + 16];
        } Old;
        UNICODE_STRING OldName;
        ULONG OldLength = 0;

        MshcExtension->ErrLog.Carried = TRUE;
        RtlInitUnicodeString(&OldName, L"ErrorRing");
        if (NT_SUCCESS(ZwQueryValueKey(Key, &OldName, KeyValuePartialInformation, &Old, sizeof(Old), &OldLength)) &&
            (Old.Info.Type == REG_BINARY) && (Old.Info.DataLength <= sizeof(Old.Info.Data) + sizeof(Old.Room))) {
            UNICODE_STRING PrevName;

            RtlInitUnicodeString(&PrevName, L"PrevErrorRing");
            (VOID)ZwSetValueKey(Key, &PrevName, 0, REG_BINARY, Old.Info.Data, Old.Info.DataLength);
            {
                UNICODE_STRING N;
                ULONG Count;

                RtlInitUnicodeString(&N, L"ErrorRingEntries");
                if (NT_SUCCESS(ZwQueryValueKey(Key, &N, KeyValuePartialInformation, &Old, sizeof(Old), &OldLength)) &&
                    (Old.Info.Type == REG_DWORD)) {
                    Count = *(ULONG UNALIGNED *)Old.Info.Data;
                    SdioDiagSetDword(Key, L"PrevErrorRingEntries", Count);
                }
            }
        }
    }
    {
        UNICODE_STRING RingName;

        RtlInitUnicodeString(&RingName, L"ErrorRing");
        (VOID)ZwSetValueKey(Key, &RingName, 0, REG_BINARY,
                            (PVOID)MshcExtension->ErrLog.Ring, sizeof(MshcExtension->ErrLog.Ring));
    }
    SdioDiagSetDword(Key, L"ErrorRingEntries", (ULONG)MshcExtension->ErrLog.Next);
    SdioDiagSetDword(Key, L"RequestErrors", (ULONG)MshcExtension->ErrLog.RequestErrors);
    SdioDiagSetDword(Key, L"HostResets", (ULONG)MshcExtension->ErrLog.HostResets);
    SdioDiagSetDword(Key, L"CardResets", (ULONG)MshcExtension->ErrLog.CardResets);
    SdioDiagSetDword(Key, L"MaxClockKhz", MshcExtension->MaxClockKhz);
    SdioDiagSetDword(Key, L"CdIrqs", (ULONG)MshcExtension->ErrLog.CdIrqs);
    SdioDiagSetDword(Key, L"CdGlitches", (ULONG)MshcExtension->ErrLog.CdGlitches);
    SdioDiagSetDword(Key, L"CdQueries", (ULONG)MshcExtension->ErrLog.CdQueries);
    SdioDiagSetDword(Key, L"CdAbsent", (ULONG)MshcExtension->ErrLog.CdAbsent);

    //
    // Request watchdog (9.99.0.7).
    //
    SdioDiagSetDword(Key, L"RequestWatchdog", MshcExtension->Watchdog.Mode);
    SdioDiagSetDword(Key, L"RequestWatchdogMs", MshcExtension->Watchdog.LimitMs);
    SdioDiagSetDword(Key, L"WatchdogFires", (ULONG)MshcExtension->Watchdog.Fires);
    SdioDiagSetDword(Key, L"WatchdogRecoveries", (ULONG)MshcExtension->Watchdog.Recoveries);
    SdioDiagSetDword(Key, L"WatchdogDtoRescues", (ULONG)MshcExtension->Watchdog.DtoRescues);
    SdioDiagSetDword(Key, L"LateDtos", (ULONG)MshcExtension->Watchdog.LateDtos);
    if (MshcExtension->Watchdog.Fires != 0) {
        SdioDiagSetQword(Key, L"WatchdogLastFileTime", (ULONG64)MshcExtension->Watchdog.LastTime);
        SdioDiagSetDword(Key, L"WatchdogLastCmd", MshcExtension->Watchdog.LastCmd);
        SdioDiagSetDword(Key, L"WatchdogLastArg", MshcExtension->Watchdog.LastArg);
        SdioDiagSetDword(Key, L"WatchdogLastBlocks", MshcExtension->Watchdog.LastBlocks);
        SdioDiagSetDword(Key, L"WatchdogLastType", MshcExtension->Watchdog.LastType);
        SdioDiagSetDword(Key, L"WatchdogLastMs", MshcExtension->Watchdog.LastMs);
        SdioDiagSetDword(Key, L"WatchdogLastEvents", MshcExtension->Watchdog.LastEvents);
        SdioDiagSetDword(Key, L"WatchdogLastErrors", MshcExtension->Watchdog.LastErrors);
        SdioDiagSetDword(Key, L"WatchdogLastRequired", MshcExtension->Watchdog.LastRequired);
        SdioDiagSetDword(Key, L"WatchdogLastRintsts", MshcExtension->Watchdog.LastRintsts);
        SdioDiagSetDword(Key, L"WatchdogLastStatus", MshcExtension->Watchdog.LastStatus);
        SdioDiagSetDword(Key, L"WatchdogLastIdsts", MshcExtension->Watchdog.LastIdsts);
        SdioDiagSetDword(Key, L"WatchdogLastCtrl", MshcExtension->Watchdog.LastCtrl);
        SdioDiagSetDword(Key, L"WatchdogLastTcbcnt", MshcExtension->Watchdog.LastTcbcnt);
        SdioDiagSetDword(Key, L"WatchdogLastTbbcnt", MshcExtension->Watchdog.LastTbbcnt);
        SdioDiagSetDword(Key, L"WatchdogLastRecovered", MshcExtension->Watchdog.LastRecovered);
    }

    //
    // One line to read: "SDR104, 148500000 Hz, 4-bit, 1.8 V, tuned at 137".
    //
    Text.Length = 0;
    Text.Buffer[0] = L'\0';
    DiagTextAppend(&Text, DiagBusSpeedName(Speed));
    DiagTextAppend(&Text, L", ");
    DiagTextAppendNumber(&Text, MshcExtension->Bus.CardClockHz, 1);
    DiagTextAppend(&Text, L" Hz, ");
    DiagTextAppendNumber(&Text, WidthBits, 1);
    DiagTextAppend(&Text, L"-bit, ");
    DiagTextAppendNumber(&Text, Millivolts / 1000, 1);
    DiagTextAppend(&Text, L".");
    DiagTextAppendNumber(&Text, (Millivolts % 1000) / 100, 1);
    DiagTextAppend(&Text, L" V, ");
    if (MshcExtension->TuningPerformed && (TuningResult == MSHC_TUNING_RESULT_WINDOW)) {
        DiagTextAppend(&Text, L"tuned at ");
        DiagTextAppendNumber(&Text, MshcExtension->Bus.TuningPhase, 1);
    } else if (MshcExtension->TuningPerformed) {
        DiagTextAppend(&Text, L"tuned");
    } else if (TuningResult != MSHC_TUNING_RESULT_NONE) {
        DiagTextAppend(&Text, L"tuning failed");
    } else {
        DiagTextAppend(&Text, L"not tuned");
    }
    SdioDiagSetString(Key, L"Summary", Text.Buffer);

    //
    // When: system time (a FILETIME, and as text in UTC) and seconds since
    // boot, so a reading can be told from one left by an earlier boot.
    //
    KeQuerySystemTime(&Now);
    SdioDiagSetQword(Key, L"UpdateFileTime", (ULONG64)Now.QuadPart);
    SdioDiagSetDword(Key, L"UpdateUptimeSeconds", (ULONG)(KeQueryInterruptTime() / 10000000ULL));

    Seconds = (ULONG64)Now.QuadPart / 10000000ULL;
    Days = (ULONG)(Seconds / 86400ULL);             // since January 1, 1601
    SecondOfDay = (ULONG)(Seconds % 86400ULL);

    //
    // Days to a date, with years counted from March 1, 0000 (1601-01-01 is
    // day 584694 of that count), 400-year eras of 146097 days.
    //
    Days += 584694;
    Era = Days / 146097;
    DayOfEra = Days - Era * 146097;
    YearOfEra = (DayOfEra - DayOfEra / 1460 + DayOfEra / 36524 - DayOfEra / 146096) / 365;
    DayOfYear = DayOfEra - (365 * YearOfEra + YearOfEra / 4 - YearOfEra / 100);
    MonthIndex = (5 * DayOfYear + 2) / 153;
    Day = DayOfYear - (153 * MonthIndex + 2) / 5 + 1;
    Month = (MonthIndex < 10) ? (MonthIndex + 3) : (MonthIndex - 9);
    Year = YearOfEra + Era * 400 + ((Month <= 2) ? 1 : 0);

    Text.Length = 0;
    Text.Buffer[0] = L'\0';
    DiagTextAppendNumber(&Text, Year, 4);
    DiagTextAppend(&Text, L"-");
    DiagTextAppendNumber(&Text, Month, 2);
    DiagTextAppend(&Text, L"-");
    DiagTextAppendNumber(&Text, Day, 2);
    DiagTextAppend(&Text, L" ");
    DiagTextAppendNumber(&Text, SecondOfDay / 3600, 2);
    DiagTextAppend(&Text, L":");
    DiagTextAppendNumber(&Text, (SecondOfDay % 3600) / 60, 2);
    DiagTextAppend(&Text, L":");
    DiagTextAppendNumber(&Text, SecondOfDay % 60, 2);
    DiagTextAppend(&Text, L" UTC");
    SdioDiagSetString(Key, L"UpdateTime", Text.Buffer);
}

static
VOID
SdioDiagWrite(
    _In_ PMSHC_EXTENSION MshcExtension
    )
{
    UNICODE_STRING KeyPath;
    OBJECT_ATTRIBUTES Attributes;
    HANDLE Key = NULL;
    NTSTATUS Status;

    RtlInitUnicodeString(
        &KeyPath,
        MshcExtension->IsSdio ? SDIO_DIAG_KEY_PATH :
        (MshcExtension->PlatformInfoCopy.Capabilities.VqmmcRk806Pldo != 0) ? SD_UHS_DIAG_KEY_PATH :
        (MshcExtension->PlatformInfoCopy.Capabilities.VqmmcGpioReg != 0) ? SD_UHS_DIAG2_KEY_PATH :
        SD_DIAG_KEY_PATH);

    InitializeObjectAttributes(
        &Attributes,
        &KeyPath,
        OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
        NULL,
        NULL);

    Status = ZwCreateKey(&Key, KEY_WRITE, &Attributes, 0, NULL, REG_OPTION_NON_VOLATILE, NULL);
    if (!NT_SUCCESS(Status)) {
        return;
    }

    SdioDiagSetDword(Key, L"Version", SDIO_DIAG_VERSION);
    SdioDiagSetDword(Key, L"PhysicalBase", (ULONG)(ULONG_PTR)MshcExtension->PhysicalAddress);
    SdioDiagSetDword(Key, L"CoreVersion", MshcExtension->CoreVersion);

    //
    // Both controllers: the bus and the data transfers.  BusSpeed and
    // BusWidth are SDPORT_BUS_SPEED / SDPORT_BUS_WIDTH values.
    //
    SdioDiagSetDword(Key, L"ClockKhz", MshcExtension->Diag.ClockKhz);
    SdioDiagSetDword(Key, L"CardClockHz", MshcExtension->RkCardClockHz);
    SdioDiagSetDword(Key, L"BusWidth", MshcExtension->Diag.BusWidth);
    SdioDiagSetDword(Key, L"BusSpeed", (ULONG)MshcExtension->BusSpeed);
    SdioDiagSetDword(Key, L"BusOps", (ULONG)MshcExtension->Diag.BusOps);
    SdioDiagSetDword(Key, L"DmaRequests", (ULONG)MshcExtension->Xfer.DmaRequests);
    SdioDiagSetQword(Key, L"DmaBytes", (ULONG64)MshcExtension->Xfer.DmaBytes);
    SdioDiagSetDword(Key, L"PioRequests", (ULONG)MshcExtension->Xfer.PioRequests);
    SdioDiagSetQword(Key, L"PioBytes", (ULONG64)MshcExtension->Xfer.PioBytes);
    SdioDiagSetDword(Key, L"MaxDmaLength", (ULONG)MshcExtension->Xfer.MaxDmaLength);
    SdioDiagSetDword(Key, L"MaxSgElements", (ULONG)MshcExtension->Xfer.MaxSgElements);
    SdioDiagSetDword(Key, L"MaxDescriptors", (ULONG)MshcExtension->Xfer.MaxDescriptors);
    SdioDiagSetDword(Key, L"BuildErrors", (ULONG)MshcExtension->Xfer.BuildErrors);
    SdioDiagSetDword(Key, L"LastBuildError", MshcExtension->Xfer.LastBuildError);
    SdioDiagSetDword(Key, L"IdmacErrors", (ULONG)MshcExtension->Xfer.IdmacErrors);
    SdioDiagSetDword(Key, L"LastIdmacIdsts", MshcExtension->Xfer.LastIdmacIdsts);
    SdioDiagSetDword(Key, L"OwnWaits", (ULONG)MshcExtension->Xfer.OwnWaits);
    SdioDiagSetDword(Key, L"OwnTimeouts", (ULONG)MshcExtension->Xfer.OwnTimeouts);
    SdioDiagSetDword(Key, L"XferErrors", (ULONG)MshcExtension->Xfer.DataErrors);
    SdioDiagSetQword(Key, L"DmaMicroseconds", SdioDiagTicksToUs(MshcExtension, MshcExtension->Xfer.DmaTicks));
    SdioDiagSetQword(Key, L"IssueToDtoMicroseconds", SdioDiagTicksToUs(MshcExtension, MshcExtension->Xfer.IssueToDtoTicks));
    SdioDiagSetQword(Key, L"DtoToCompleteMicroseconds", SdioDiagTicksToUs(MshcExtension, MshcExtension->Xfer.DtoToCompleteTicks));
    SdioDiagSetQword(Key, L"GapMicroseconds", SdioDiagTicksToUs(MshcExtension, MshcExtension->Xfer.GapTicks));
    SdioDiagSetQword(Key, L"GapMaxMicroseconds", SdioDiagTicksToUs(MshcExtension, MshcExtension->Xfer.GapMaxTicks));
    SdioDiagSetDword(Key, L"Gaps", (ULONG)MshcExtension->Xfer.Gaps);
    SdioDiagSetDword(Key, L"GapsUnder1ms", (ULONG)MshcExtension->Xfer.GapBuckets[0]);
    SdioDiagSetDword(Key, L"GapsUnder10ms", (ULONG)MshcExtension->Xfer.GapBuckets[1]);
    SdioDiagSetDword(Key, L"GapsUnder50ms", (ULONG)MshcExtension->Xfer.GapBuckets[2]);
    SdioDiagSetDword(Key, L"GapsUnder200ms", (ULONG)MshcExtension->Xfer.GapBuckets[3]);
    SdioDiagSetDword(Key, L"GapsLonger", (ULONG)MshcExtension->Xfer.GapBuckets[4]);
    SdioDiagSetDword(Key, L"CommandsInGaps", (ULONG)MshcExtension->Xfer.CommandsInGaps);
    SdioDiagSetDword(Key, L"Isrs", (ULONG)MshcExtension->Xfer.Isrs);

    //
    // Version 6: the live bus state too (ClockKhz above is what sdport was
    // granted and CardClockHz what the driver worked out when it set the
    // CRU divider; ActualCardClockHz is from the registers read back).
    //
    SdioDiagWriteBus(Key, MshcExtension);

    if (!MshcExtension->IsSdio) {
        if ((MshcExtension->PlatformInfoCopy.Capabilities.VqmmcRk806Pldo != 0) ||
            (MshcExtension->PlatformInfoCopy.Capabilities.VqmmcGpioReg != 0)) {
            SdioDiagSetDword(Key, L"SignalingVoltage", (ULONG)MshcExtension->SignalingVoltage);
            SdioDiagSetDword(Key, L"CardAt18V", MshcExtension->RkCardAt18 ? 1 : 0);
            SdioDiagSetDword(Key, L"VqmmcSelector", MshcExtension->RkVqmmcSelector);
            SdioDiagSetDword(Key, L"VqmmcStartSelector", MshcExtension->RkVqmmcStartSelector);
            SdioDiagSetDword(Key, L"VqmmcWrites", (ULONG)MshcExtension->RkVqmmcWrites);
            SdioDiagSetDword(Key, L"VqmmcErrors", (ULONG)MshcExtension->RkVqmmcErrors);
            SdioDiagSetDword(Key, L"VqmmcLastError", MshcExtension->RkVqmmcLastError);
            SdioDiagSetDword(Key, L"TuningPerformed", MshcExtension->TuningPerformed ? 1 : 0);
        }

        ZwClose(Key);
        return;
    }

    SdioDiagSetDword(Key, L"LastBusOpType", MshcExtension->Diag.LastBusOpType);
    SdioDiagSetDword(Key, L"CardDetectCalls", (ULONG)MshcExtension->Diag.CardDetectCalls);
    SdioDiagSetDword(Key, L"Commands", (ULONG)MshcExtension->Diag.Commands);
    SdioDiagSetDword(Key, L"Cmd5Count", (ULONG)MshcExtension->Diag.Cmd5Count);
    SdioDiagSetDword(Key, L"Cmd5Resp", MshcExtension->Diag.Cmd5Resp);
    SdioDiagSetDword(Key, L"Cmd3Rca", MshcExtension->Diag.Cmd3Rca);
    SdioDiagSetDword(Key, L"Cmd52Count", (ULONG)MshcExtension->Diag.Cmd52Count);
    SdioDiagSetDword(Key, L"Cmd53Count", (ULONG)MshcExtension->Diag.Cmd53Count);
    SdioDiagSetDword(Key, L"LastCmd", MshcExtension->Diag.LastCmd);
    SdioDiagSetDword(Key, L"LastArg", MshcExtension->Diag.LastArg);
    SdioDiagSetDword(Key, L"LastResp0", MshcExtension->Diag.LastResp0);
    SdioDiagSetDword(Key, L"CmdErrors", (ULONG)MshcExtension->Diag.CmdErrors);
    SdioDiagSetDword(Key, L"DataErrors", (ULONG)MshcExtension->Diag.DataErrors);
    SdioDiagSetDword(Key, L"LastErrorRintsts", MshcExtension->Diag.LastErrorRintsts);
    SdioDiagSetDword(Key, L"SdioInterrupts", (ULONG)MshcExtension->Diag.SdioInterrupts);
    SdioDiagSetDword(Key, L"CardIntEnables", (ULONG)MshcExtension->Diag.CardIntEnables);
    SdioDiagSetDword(Key, L"CardIntDisables", (ULONG)MshcExtension->Diag.CardIntDisables);
    SdioDiagSetDword(Key, L"RefusedCompletions", (ULONG)MshcExtension->Diag.RefusedCompletions);
    SdioDiagSetDword(Key, L"LastRefusedCmd", MshcExtension->Diag.LastRefusedCmd);
    SdioDiagSetDword(Key, L"LastRefusedStatus", MshcExtension->Diag.LastRefusedStatus);
    SdioDiagSetDword(Key, L"LocalTimeouts", (ULONG)MshcExtension->Diag.LocalTimeouts);
    SdioDiagSetDword(Key, L"StaleLocalDpcs", (ULONG)MshcExtension->Diag.StaleLocalDpcs);
    SdioDiagSetDword(Key, L"DeferredKicks", (ULONG)MshcExtension->Diag.DeferredKicks);

    (VOID)ZwFlushKey(Key);
    ZwClose(Key);
}

static
ULONG
SdioDiagReadParameter(
    _In_ PCWSTR Name,
    _In_ ULONG Default
    );

//
// For dwcmshc.cpp (the request watchdog's settings).
//
_Use_decl_annotations_
ULONG
MshcReadParameter(
    PCWSTR Name,
    ULONG Default
    )
{
    return SdioDiagReadParameter(Name, Default);
}

//
// A REG_DWORD under Parameters, or Default if it is missing or of another
// type.  Read only: this never creates or writes anything under Parameters.
//
static
ULONG
SdioDiagReadParameter(
    _In_ PCWSTR Name,
    _In_ ULONG Default
    )
{
    struct {
        KEY_VALUE_PARTIAL_INFORMATION Info;
        ULONG Room;
    } Value;
    UNICODE_STRING KeyPath;
    UNICODE_STRING ValueName;
    OBJECT_ATTRIBUTES Attributes;
    HANDLE Key = NULL;
    ULONG Length = 0;
    ULONG Data = Default;
    NTSTATUS Status;

    RtlInitUnicodeString(&KeyPath, DIAG_PARAMETERS_KEY_PATH);
    InitializeObjectAttributes(
        &Attributes,
        &KeyPath,
        OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
        NULL,
        NULL);

    Status = ZwOpenKey(&Key, KEY_READ, &Attributes);
    if (!NT_SUCCESS(Status)) {
        return Default;
    }

    RtlZeroMemory(&Value, sizeof(Value));
    RtlInitUnicodeString(&ValueName, Name);
    Status = ZwQueryValueKey(
        Key,
        &ValueName,
        KeyValuePartialInformation,
        &Value,
        sizeof(Value),
        &Length);

    if (NT_SUCCESS(Status) &&
        (Value.Info.Type == REG_DWORD) &&
        (Value.Info.DataLength == sizeof(ULONG))) {
        RtlCopyMemory(&Data, Value.Info.Data, sizeof(ULONG));
    }

    ZwClose(Key);
    return Data;
}

static
BOOLEAN
SdioDiagEnabled(
    VOID
    )
{
    return (SdioDiagReadParameter(DIAG_ENABLE_VALUE_NAME, 0) != 0) ? TRUE : FALSE;
}

static IO_WORKITEM_ROUTINE SdioDiagWorker;

static
VOID
SdioDiagWorker(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_opt_ PVOID Context
    )
{
    PMSHC_EXTENSION MshcExtension = (PMSHC_EXTENSION)Context;
    LARGE_INTEGER Delay;

    UNREFERENCED_PARAMETER(DeviceObject);

    if (MshcExtension == NULL) {
        return;
    }

    //
    // Coalesce: whatever happens in the next 200 ms (SDIO) or second (SD
    // slot) goes into this write.
    //
    Delay.QuadPart = (MshcExtension->IsSdio ? -200LL : -1000LL) * 10000LL;
    (VOID)KeDelayExecutionThread(KernelMode, FALSE, &Delay);

    //
    // Clear the flag before the snapshot, so an update that lands while the
    // registry is being written queues the next one instead of being lost.
    //
    InterlockedExchange(&MshcExtension->Diag.FlushPending, 0);

    SdioDiagWrite(MshcExtension);

    //
    // Last touch of the extension: cleanup waits for this before it frees
    // the work item.
    //
    InterlockedDecrement(&MshcExtension->Diag.WorkersActive);
}

_Use_decl_annotations_
VOID
MshcSdioDiagInit(
    PMSHC_EXTENSION MshcExtension,
    PDEVICE_OBJECT MiniportFdo
    )
{
    if (gCrashdumpMode || (MiniportFdo == NULL)) {
        return;
    }

    //
    // Off unless Parameters\RegistryDiag asks for it.  With no work item,
    // MshcSdioDiagKick and MshcSdioDiagCleanup do nothing.
    //
    MshcExtension->Diag.WorkItem = NULL;
    if (!SdioDiagEnabled()) {
        return;
    }

    MshcExtension->Diag.WorkItem = IoAllocateWorkItem(MiniportFdo);
    MshcExtension->Diag.FlushPending = 0;

    //
    // First write straight away: the key existing at all says the driver
    // bound the SDIO controller.
    //
    SdioDiagWrite(MshcExtension);
}

_Use_decl_annotations_
VOID
MshcSdioDiagKick(
    PMSHC_EXTENSION MshcExtension
    )
{
    if (gCrashdumpMode || (MshcExtension->Diag.WorkItem == NULL)) {
        return;
    }

    //
    // IoQueueWorkItem is DISPATCH_LEVEL at most.  sdport calls some
    // miniport callbacks (ToggleEvents, from its ISR and through
    // KeSynchronizeExecution) at DIRQL; the counters they bump are written
    // by the next update from a lower IRQL.
    //
    if (KeGetCurrentIrql() > DISPATCH_LEVEL) {
        InterlockedIncrement(&MshcExtension->Diag.DeferredKicks);
        return;
    }

    if (InterlockedCompareExchange(&MshcExtension->Diag.FlushPending, 1, 0) != 0) {
        return;
    }

    InterlockedIncrement(&MshcExtension->Diag.WorkersActive);
    IoQueueWorkItem(
        MshcExtension->Diag.WorkItem,
        SdioDiagWorker,
        DelayedWorkQueue,
        MshcExtension);
}

_Use_decl_annotations_
VOID
MshcSdioDiagCleanup(
    PMSHC_EXTENSION MshcExtension
    )
{
    PIO_WORKITEM WorkItem;
    LARGE_INTEGER Delay;
    ULONG Waits;

    WorkItem = MshcExtension->Diag.WorkItem;
    if (WorkItem == NULL) {
        return;
    }

    //
    // Stop new work items (sdport has stopped calling the miniport by now),
    // then wait for one already queued to finish: it sleeps a second at most, so two
    // seconds is plenty.  If it somehow has not, leak the work item rather
    // than free it under a running worker.
    //
    MshcExtension->Diag.WorkItem = NULL;
    Delay.QuadPart = -50LL * 10000LL;
    for (Waits = 0; Waits < 40; Waits++) {
        if (InterlockedCompareExchange(&MshcExtension->Diag.WorkersActive, 0, 0) == 0) {
            break;
        }
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &Delay);
    }

    SdioDiagWrite(MshcExtension);

    if (InterlockedCompareExchange(&MshcExtension->Diag.WorkersActive, 0, 0) == 0) {
        IoFreeWorkItem(WorkItem);
    }
}

//
// The live bus state record: BusState\<controller base>.
//

static
VOID
BusStateWrite(
    _In_ PMSHC_EXTENSION MshcExtension
    )
{
    static const WCHAR Hex[] = L"0123456789ABCDEF";
    UNICODE_STRING KeyPath;
    UNICODE_STRING SubKeyName;
    OBJECT_ATTRIBUTES Attributes;
    HANDLE Parent = NULL;
    HANDLE Key = NULL;
    WCHAR Name[9];
    ULONG Base = (ULONG)(ULONG_PTR)MshcExtension->PhysicalAddress;
    ULONG Index;
    NTSTATUS Status;

    RtlInitUnicodeString(&KeyPath, BUS_STATE_KEY_PATH);
    InitializeObjectAttributes(
        &Attributes,
        &KeyPath,
        OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
        NULL,
        NULL);

    Status = ZwCreateKey(&Parent, KEY_WRITE, &Attributes, 0, NULL, REG_OPTION_NON_VOLATILE, NULL);
    if (!NT_SUCCESS(Status)) {
        return;
    }

    for (Index = 0; Index < 8; Index++) {
        Name[Index] = Hex[(Base >> (28 - 4 * Index)) & 0xF];
    }
    Name[8] = L'\0';

    RtlInitUnicodeString(&SubKeyName, Name);
    InitializeObjectAttributes(
        &Attributes,
        &SubKeyName,
        OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
        Parent,
        NULL);

    Status = ZwCreateKey(&Key, KEY_WRITE, &Attributes, 0, NULL, REG_OPTION_NON_VOLATILE, NULL);
    ZwClose(Parent);
    if (!NT_SUCCESS(Status)) {
        return;
    }

    SdioDiagSetDword(Key, L"PhysicalBase", Base);
    SdioDiagSetDword(Key, L"Writes", (ULONG)InterlockedIncrement(&MshcExtension->Bus.Writes));
    SdioDiagWriteBus(Key, MshcExtension);

    //
    // No ZwFlushKey: the lazy writer takes it to the card with the rest of
    // the hive.
    //
    ZwClose(Key);
}

static IO_WORKITEM_ROUTINE BusStateWorker;

static
VOID
BusStateWorker(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_opt_ PVOID Context
    )
{
    PMSHC_EXTENSION MshcExtension = (PMSHC_EXTENSION)Context;
    LARGE_INTEGER Delay;

    UNREFERENCED_PARAMETER(DeviceObject);

    if (MshcExtension == NULL) {
        return;
    }

    //
    // Coalesce: sdport sets a card up with a run of bus operations, and one
    // write should cover the run.
    //
    Delay.QuadPart = -(LONGLONG)BUS_STATE_DELAY_MS * 10000LL;
    (VOID)KeDelayExecutionThread(KernelMode, FALSE, &Delay);

    //
    // Clear the flag before the snapshot, so a bus operation that ends while
    // the registry is being written queues the next write.
    //
    InterlockedExchange(&MshcExtension->Bus.WritePending, 0);

    if (InterlockedCompareExchange(&MshcExtension->Shutdown, 0, 0) == 0) {
        BusStateWrite(MshcExtension);
    }

    //
    // Last touch of the extension: cleanup waits for this before it frees
    // the work item.
    //
    InterlockedDecrement(&MshcExtension->Bus.WorkersActive);
}

_Use_decl_annotations_
VOID
MshcBusStateInit(
    PMSHC_EXTENSION MshcExtension,
    PDEVICE_OBJECT MiniportFdo
    )
{
    MshcExtension->Bus.WorkItem = NULL;
    MshcExtension->Bus.WritePending = 0;

    if (gCrashdumpMode || (MiniportFdo == NULL)) {
        return;
    }

    //
    // On unless Parameters\BusStateDiag is 0.  With no work item (off, or
    // the allocation failed) MshcBusStateRecord, MshcBusStateKick and
    // MshcBusStateCleanup do nothing.  Nothing is written here: the first
    // write follows the first bus operation.
    //
    if (SdioDiagReadParameter(BUS_STATE_ENABLE_VALUE_NAME, 1) == 0) {
        return;
    }

    MshcExtension->Bus.WorkItem = IoAllocateWorkItem(MiniportFdo);
}

_Use_decl_annotations_
VOID
MshcBusStateKick(
    PMSHC_EXTENSION MshcExtension
    )
{
    PIO_WORKITEM WorkItem = MshcExtension->Bus.WorkItem;

    if (gCrashdumpMode || (WorkItem == NULL)) {
        return;
    }

    //
    // IoQueueWorkItem is DISPATCH_LEVEL at most.  A bus operation above it
    // is left for the next one to report.
    //
    if (KeGetCurrentIrql() > DISPATCH_LEVEL) {
        return;
    }

    if (InterlockedCompareExchange(&MshcExtension->Bus.WritePending, 1, 0) != 0) {
        return;
    }

    InterlockedIncrement(&MshcExtension->Bus.WorkersActive);
    IoQueueWorkItem(
        WorkItem,
        BusStateWorker,
        DelayedWorkQueue,
        MshcExtension);
}

_Use_decl_annotations_
VOID
MshcBusStateCleanup(
    PMSHC_EXTENSION MshcExtension
    )
{
    PIO_WORKITEM WorkItem;
    LARGE_INTEGER Delay;
    ULONG Waits;

    WorkItem = MshcExtension->Bus.WorkItem;
    if (WorkItem == NULL) {
        return;
    }

    //
    // As MshcSdioDiagCleanup: no new work items, wait for one in flight (it
    // sleeps half a second, and skips its write once Shutdown is set), and
    // leak the work item rather than free it under a running worker.
    // Nothing is written from here.
    //
    MshcExtension->Bus.WorkItem = NULL;
    Delay.QuadPart = -50LL * 10000LL;
    for (Waits = 0; Waits < 40; Waits++) {
        if (InterlockedCompareExchange(&MshcExtension->Bus.WorkersActive, 0, 0) == 0) {
            break;
        }
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &Delay);
    }

    if (InterlockedCompareExchange(&MshcExtension->Bus.WorkersActive, 0, 0) == 0) {
        IoFreeWorkItem(WorkItem);
    }
}
