/*
 * driver.c - the RK806 power key as the Windows power button
 *
 * A KMDF function driver for ACPI\RKCP806B (\_SB.I2C1.PWRK, edk2-rk3576
 * PwrKey.asl, setup option "Power button (RK806)") with vhf.sys as its lower
 * filter. The board's power button is wired to the PMIC's PWRON pin; the
 * PMIC reports a press (PWRON_FALL) and a release (PWRON_RISE) in INT_STS0
 * and holds its INT line (GPIO0_A6) low until the status is written back.
 * The interrupt comes through GpioClx (rk3xgpio) as a passive-level ISR, so
 * the I2C read and acknowledge are done right in it, over SPB (rk3xi2c).
 *
 * A short press is reported as HID Generic Desktop / System Control / System
 * Power Down, which Windows' HID button handling treats as the power button
 * ("Power and sleep buttons" in Power Options decides what it does). The
 * PMIC's own long press, which cuts the power, is not affected.
 *
 * 1.0.0.12, long press: with "LongPressMs" in the device's Device Parameters
 * (default 2000, 0 = off) a press is no longer reported when the key goes
 * down but when it comes up again (press and release together, System Power
 * Down). A key still down after LongPressMs is reported once as System Sleep
 * instead, which Windows treats as the sleep button; set that button's action
 * to shut down (powercfg SBUTTONACTION 3) and a hold is a clean shutdown,
 * well before the PMIC's own cut. With LongPressMs = 0 the driver does what
 * 1.0.0.11 did: System Power Down when the key goes down.
 *
 * 1.0.0.14, hold to shut down: Windows ignores the sleep button while it has
 * no sleep state (powercfg /a lists none on the Vita Pro), so a hold now goes
 * to the VitaPowerKeyHold service first. The driver registers a device
 * interface (pwrkeyhold.h); the service keeps an IOCTL pending on it, and a
 * confirmed hold completes it, after which the service shuts Windows down
 * (InitiateShutdownW). With no IOCTL pending the hold is System Sleep, as
 * before. Taps are unchanged: System Power Down at release, so the power
 * button action (PBUTTONACTION, 4 = turn off the display) decides what a tap
 * does. The tap/hold decisions are in gesture.h, tested on a PC.
 *
 * 1.0.0.15, the key's level decides: on the Vita Pro 1.0.0.14 ended every
 * press, even a 5 s hold, as a tap about 0.1 s in, because INT_STS0 showed
 * PWRON_RISE while the key was still down (pk14-watch.txt, December 2). Now
 * every key interrupt also reads SYS_STS PWRON_STS (the key's level) and
 * PWRON_KEY (a bus check); a release edge with the key reading down is a
 * glitch and is ignored; while a press is younger than LongPressMs the timer
 * reads the level every 30 ms, and two "up" reads end the press as a tap
 * (gesture.h). The ISR now acknowledges only PWRON_FALL and PWRON_RISE, as
 * Linux (regmap-irq acks unmasked bits only) and the firmware's charge
 * screen do; 1.0.0.14 wrote back every bit it read, PWRON (bit 2), PWRON_LP
 * (bit 3) and INT_STS1 included. Other bits are cleared only when no key
 * bit is set, so a stray source cannot hold the line low. Every interrupt,
 * hold check, level change seen by the poll and decision goes into a ring of
 * the last 32 events in Device Parameters ("EventLog", REG_BINARY, PK_EVENT
 * below; "EventCount"), with the raw INT_STS0, INT_STS1, SYS_STS and
 * PWRON_KEY, so one test shows what the PMIC reports during a hold.
 *
 * The PMIC cuts the power itself after 8 s (PWRON_KEY 0x16 on the Vita Pro:
 * bits 5:4 = 01, 8 s; bit 6 = 0, power off).
 *
 * Registers (mainline Linux include/linux/mfd/rk808.h, drivers/mfd/
 * rk8xx-core.c rk806_irqs and rk806_pre_init_reg, drivers/input/misc/
 * rk805-pwrkey.c):
 *   0x5D SYS_STS    bit 7 PWRON_STS: the key's level, 1 = up (measured on
 *                   the Vita Pro: 0xC0 idle, 0x40 pressed)
 *   0x76 PWRON_KEY  bit 7 ON_TIME, 6 LP_ACT, 5:4 LP_OFF_TIME, 3:2 LP_TM_SEL,
 *                   1:0 DB_SEL (rk806-core.c fields); read only here
 *   0x77 INT_STS0   bit 0 PWRON_FALL (pressed), bit 1 PWRON_RISE (released),
 *                   bit 2 PWRON, bit 3 PWRON_LP (masked); write 1 to clear
 *   0x78 INT_MSK0   1 = masked
 *   0x79 INT_STS1, 0x7A INT_MSK1
 *   0x7B GPIO_INT_CONFIG  bit 1: INT polarity, 0 = active low
 * Nothing else in the PMIC is written. The firmware sets the same masks at
 * ExitBootServices (Rk806I2cPowerOffDxe); they are set again here because
 * the driver can start after a PMIC that has been reset since.
 *
 * Written from the register description above and the Microsoft VHF, SPB
 * and GpioClx documentation. No code is taken from the Linux drivers.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <ntddk.h>
#include <wdf.h>
#define RESHUB_USE_HELPER_ROUTINES
#include <reshub.h>
#include <spb.h>
#include <vhf.h>

#include "gesture.h"
#include "pwrkeyhold.h"

#define PK_POOL_TAG             'K68R'
#define PK_I2C_TIMEOUT_MS       100

#define RK806_INT_STS0          0x77
#define RK806_INT_MSK0          0x78
#define RK806_INT_STS1          0x79
#define RK806_INT_MSK1          0x7A
#define RK806_GPIO_INT_CONFIG   0x7B
#define RK806_INT_POL_H         0x02
#define RK806_PWRON_FALL        0x01
#define RK806_PWRON_RISE        0x02
#define RK806_KEY_EVENTS        (RK806_PWRON_FALL | RK806_PWRON_RISE)
#define RK806_SYS_STS           0x5D    /* bit 7 PWRON_STS: 1 = key up (measured on the Vita Pro: 0xC0 idle, 0x40 pressed) */
#define RK806_PWRON_STS         0x80
#define RK806_PWRON_KEY         0x76    /* bits 5:4 the PMIC's long-press time, bit 6 its action; read only, for the record */

#define PK_LONG_DEFAULT_MS      2000
#define PK_LONG_MIN_MS          300
#define PK_LONG_MAX_MS          5000    /* the PMIC cuts the power itself at 6 s at the
                                           shortest (PWRON_KEY bits 5:4; 8 s on the Vita Pro) */

/* Report values: the usage's index in the array field. */
#define PK_USAGE_NONE           0
#define PK_USAGE_POWER          1       /* System Power Down 0x81 */
#define PK_USAGE_SLEEP          2       /* System Sleep 0x82 */
#define PK_USAGE_WAKE           3       /* System Wake Up 0x83 */

/* "DisplayOffTap": what a short press does while the display is off. */
#define PK_TAP_POWER            0       /* System Power Down, as with the display on */
#define PK_TAP_WAKE             1       /* System Wake Up */
#define PK_TAP_PRESENT          2       /* no HID report; PoSetSystemState (display required, user present) */

/* GUID_CONSOLE_DISPLAY_STATE, 6fe69556-704a-47a0-8f24-c28d936fda47 (0 off, 1 on, 2 dimmed). */
static const GUID PkConsoleDisplayState =
    { 0x6fe69556, 0x704a, 0x47a0, { 0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47 } };

#define PK_REPORT_ID            1

/*
 * 1.0.0.15: the event ring in Device Parameters ("EventLog", REG_BINARY,
 * PK_LOG_ENTRIES of these, oldest at EventCount % PK_LOG_ENTRIES).
 * Dump-PowerKeyLog.ps1 in the package decodes it.
 */
#define PK_LOG_ENTRIES          32

#define PK_SRC_ISR_KEY          1       /* interrupt with PWRON_FALL / PWRON_RISE */
#define PK_SRC_ISR_OTHER        2       /* interrupt without a key bit */
#define PK_SRC_POLL             3       /* level read while a press is young (logged on a change or a decision) */
#define PK_SRC_CHECK            4       /* the hold check */
#define PK_SRC_SETUP            5       /* PMIC set up at D0 entry */
#define PK_SRC_ISR_FAIL         6       /* INT_STS0 could not be read or cleared */

#define PK_RD_STS0              0x01    /* INT_STS0 read */
#define PK_RD_STS1              0x02    /* INT_STS1 read */
#define PK_RD_SYS               0x04    /* SYS_STS read */
#define PK_RD_KEY               0x08    /* PWRON_KEY read */
#define PK_RD_SANE              0x10    /* PWRON_KEY read back as at start */
#define PK_RD_SYS2              0x20    /* the second SYS_STS read (hold check) */
#define PK_RD_ACK               0x40    /* the acknowledge write worked */
#define PK_RD_OTHER_ACK         0x80    /* non-key bits were written back (no key bit set) */

#pragma pack(push, 1)
typedef struct _PK_EVENT {
    ULONG   TimeMs;         /* ms since the driver started */
    USHORT  Seq;            /* event number, low 16 bits */
    USHORT  HeldMs;         /* ms on the press clock, 0 when idle; capped 65535 */
    UCHAR   Source;         /* PK_SRC_* */
    UCHAR   IntSts0;        /* INT_STS0 raw (setup: GPIO_INT_CONFIG as found) */
    UCHAR   IntSts1;        /* INT_STS1 raw (setup: INT_MSK0 read back) */
    UCHAR   SysSts;         /* SYS_STS (check: the first read) */
    UCHAR   PwronKey;       /* PWRON_KEY */
    UCHAR   Aux;            /* ISR: GapMs (capped 255); check: the second SYS_STS read;
                               setup: INT_MSK1 read back */
    UCHAR   StateBefore;    /* PK_IDLE 0, PK_DOWN 1, PK_LONG_SENT 2, PK_UNSURE 3 */
    UCHAR   StateAfter;
    UCHAR   Level;          /* PKG_LEVEL_*: 0 unknown, 1 up, 2 down */
    UCHAR   ReadFlags;      /* PK_RD_* */
    UCHAR   OpCount;
    UCHAR   Ops[5];         /* PKG_OP_* in order (first five) */
} PK_EVENT;
#pragma pack(pop)
C_ASSERT(sizeof(PK_EVENT) == 24);

#define PK_LOG(fmt, ...) \
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "rk806pwrkey: " fmt "\n", __VA_ARGS__)

typedef struct _PK_CONTEXT {
    WDFDEVICE       Device;
    WDFIOTARGET     SpbTarget;
    LARGE_INTEGER   SpbConnectionId;
    BOOLEAN         HaveSpb;
    WDFINTERRUPT    Interrupt;
    VHFHANDLE       Vhf;
    BOOLEAN         VhfStarted;
    UCHAR           UsageDown;      /* last HID state accepted by VHF */
    BOOLEAN         InD0;
    ULONG           Presses;
    ULONG           I2cErrors;
    WDFWAITLOCK     Lock;           /* serializes IRQ status, gesture state and VHF reports */
    WDFTIMER        Timer;          /* passive level */
    PVOID           DisplayNotify;
    ULONG           LongPressMs;    /* 0 = off */
    ULONG           DisplayOffTap;
    ULONG           State;
    ULONGLONG       DownTime;       /* KeQueryInterruptTime at the press */
    volatile LONG   DisplayOn;
    ULONG           ShortPresses;
    ULONG           LongPresses;
    ULONG           WakeTaps;
    ULONG           LostReleases;
    ULONG           LastHoldMs;
    ULONG           SubmitErrors;
    UCHAR           PwronKeyReg;
    BOOLEAN         PwronKeyKnown;  /* PwronKeyReg was read at D0 entry */
    WDFQUEUE        HoldQueue;      /* manual: the service's pending IOCTL_PK_WAIT_HOLD */
    ULONG           HoldsToService;
    ULONG           HoldsToSleepButton;
    ULONG           HoldChecksFailed;
    /* 1.0.0.15 */
    ULONGLONG       StartTime;      /* KeQueryInterruptTimePrecise at device add */
    PKG_PRESS       Press;          /* gesture.h's facts about the press in progress */
    ULONGLONG       LastDownTime;   /* last sane "down" read (or the press start) */
    ULONG           WindowGapMs;    /* longest gap between such reads since the last key interrupt */
    UCHAR           LastPollLevel;  /* PKG_LEVEL_* of the last poll, for logging changes only */
    ULONG           Interrupts;
    ULONG           GlitchRises;
    ULONG           GlitchFalls;
    ULONG           LevelReleases;
    ULONG           ClockRestarts;
    ULONG           Polls;
    ULONG           PollFailures;
    ULONG           OtherAcks;
    UCHAR           IntConfigReg;   /* GPIO_INT_CONFIG as found at D0 entry */
    UCHAR           IntMsk0Reg;     /* INT_MSK0 read back after setting it */
    UCHAR           SysStsAtStart;
    ULONG           EventCount;
    BOOLEAN         PreviousSaved;  /* the last driver start's ring is in EventLogPrevious */
    PK_EVENT        Log[PK_LOG_ENTRIES];
} PK_CONTEXT, *PPK_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PK_CONTEXT, PkGetContext)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD PkEvtDeviceAdd;
EVT_WDF_OBJECT_CONTEXT_CLEANUP PkEvtDeviceCleanup;
EVT_WDF_DEVICE_PREPARE_HARDWARE PkEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE PkEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY PkEvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT PkEvtD0Exit;
EVT_WDF_INTERRUPT_ISR PkEvtInterruptIsr;
EVT_WDF_TIMER PkEvtTimer;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL PkEvtIoDeviceControl;
POWER_SETTING_CALLBACK PkDisplayStateChanged;

/*
 * Generic Desktop / System Control, one 2-bit array field: 0 = nothing,
 * 1 = System Power Down, 2 = System Sleep, 3 = System Wake Up (the usual
 * keyboard power-key collection). 1.0.0.11 had System Power Down only.
 */
static const UCHAR PkReportDescriptor[] = {
    0x05, 0x01,             /* Usage Page (Generic Desktop) */
    0x09, 0x80,             /* Usage (System Control) */
    0xA1, 0x01,             /* Collection (Application) */
    0x85, PK_REPORT_ID,     /*   Report ID (1) */
    0x19, 0x81,             /*   Usage Minimum (System Power Down) */
    0x29, 0x83,             /*   Usage Maximum (System Wake Up) */
    0x15, 0x01,             /*   Logical Minimum (1) */
    0x25, 0x03,             /*   Logical Maximum (3) */
    0x75, 0x02,             /*   Report Size (2) */
    0x95, 0x01,             /*   Report Count (1) */
    0x81, 0x00,             /*   Input (Data, Array, Absolute) */
    0x75, 0x06,             /*   Report Size (6) */
    0x95, 0x01,             /*   Report Count (1) */
    0x81, 0x03,             /*   Input (Constant): padding */
    0xC0,                   /* End Collection */
};

/* ----------------------------------------------------------------- time */

static
ULONGLONG
PkNow(
    VOID
    )
{
    ULONG64 qpc;

    return KeQueryInterruptTimePrecise(&qpc);
}

/* 100 ns to ms, capped. */
static
ULONG
PkMs(
    _In_ ULONGLONG Since,
    _In_ ULONGLONG Now
    )
{
    ULONGLONG ms = Now > Since ? (Now - Since) / 10000 : 0;

    return ms > MAXULONG ? MAXULONG : (ULONG)ms;
}

/* ------------------------------------------------------------------ I2C */

static
NTSTATUS
PkRead(
    _In_ PPK_CONTEXT Ctx,
    _In_ UCHAR Reg,
    _Out_ PUCHAR Value
    )
{
    SPB_TRANSFER_LIST_AND_ENTRIES(2) seq;
    WDF_MEMORY_DESCRIPTOR in;
    WDF_REQUEST_SEND_OPTIONS opts;
    ULONG_PTR bytes = 0;
    NTSTATUS status;

    *Value = 0;
    SPB_TRANSFER_LIST_INIT(&seq.List, 2);
    seq.List.Transfers[0] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(
        SpbTransferDirectionToDevice, 0, &Reg, 1);
    seq.List.Transfers[1] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(
        SpbTransferDirectionFromDevice, 0, Value, 1);

    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&in, &seq, sizeof(seq));
    WDF_REQUEST_SEND_OPTIONS_INIT(&opts, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&opts, WDF_REL_TIMEOUT_IN_MS(PK_I2C_TIMEOUT_MS));

    status = WdfIoTargetSendIoctlSynchronously(Ctx->SpbTarget, NULL,
                                               IOCTL_SPB_EXECUTE_SEQUENCE,
                                               &in, NULL, &opts, &bytes);
    if (NT_SUCCESS(status) && bytes != 2) {
        status = STATUS_DEVICE_PROTOCOL_ERROR;
    }
    return status;
}

static
NTSTATUS
PkWrite(
    _In_ PPK_CONTEXT Ctx,
    _In_ UCHAR Reg,
    _In_ UCHAR Value
    )
{
    UCHAR buf[2];
    WDF_MEMORY_DESCRIPTOR mem;
    WDF_REQUEST_SEND_OPTIONS opts;
    ULONG_PTR bytes = 0;
    NTSTATUS status;

    buf[0] = Reg;
    buf[1] = Value;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&mem, buf, sizeof(buf));
    WDF_REQUEST_SEND_OPTIONS_INIT(&opts, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&opts, WDF_REL_TIMEOUT_IN_MS(PK_I2C_TIMEOUT_MS));

    status = WdfIoTargetSendWriteSynchronously(Ctx->SpbTarget, NULL, &mem,
                                               NULL, &opts, &bytes);
    if (NT_SUCCESS(status) && bytes != sizeof(buf)) {
        status = STATUS_DEVICE_PROTOCOL_ERROR;
    }
    return status;
}

/* ------------------------------------------------------------------ HID */

/* One report: Usage is PK_USAGE_*. */
static
NTSTATUS
PkSubmit(
    _In_ PPK_CONTEXT Ctx,
    _In_ UCHAR Usage
    )
{
    HID_XFER_PACKET packet;
    UCHAR report[2];
    NTSTATUS status;

    if (Ctx->Vhf == NULL || !Ctx->VhfStarted) {
        return STATUS_DEVICE_NOT_READY;
    }
    report[0] = PK_REPORT_ID;
    report[1] = Usage;
    packet.reportBuffer = report;
    packet.reportBufferLen = sizeof(report);
    packet.reportId = PK_REPORT_ID;
    status = VhfReadReportSubmit(Ctx->Vhf, &packet);
    if (NT_SUCCESS(status)) {
        Ctx->UsageDown = Usage;
    } else {
        Ctx->SubmitErrors++;
        PK_LOG("VhfReadReportSubmit(%u) failed 0x%08X", Usage, status);
    }
    return status;
}

/* A button pressed and let go. */
static
VOID
PkClick(
    _In_ PPK_CONTEXT Ctx,
    _In_ UCHAR Usage
    )
{
    if (Ctx->UsageDown != PK_USAGE_NONE &&
        !NT_SUCCESS(PkSubmit(Ctx, PK_USAGE_NONE))) {
        return;
    }
    if (NT_SUCCESS(PkSubmit(Ctx, Usage))) {
        (void)PkSubmit(Ctx, PK_USAGE_NONE);
    }
}

/* ---------------------------------------------------------- diagnostics */

static
VOID
PkSetDword(
    _In_ WDFKEY Key,
    _In_ PCWSTR Name,
    _In_ ULONG Value
    )
{
    UNICODE_STRING n;

    RtlInitUnicodeString(&n, Name);
    (VOID)WdfRegistryAssignULong(Key, &n, Value);
}

/* Counters into Device Parameters, PASSIVE_LEVEL. Read with reg query. */
static
VOID
PkRecord(
    _In_ PPK_CONTEXT Ctx
    )
{
    WDFKEY key;

    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(Ctx->Device, PLUGPLAY_REGKEY_DEVICE, KEY_WRITE,
                                             WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        return;
    }
    PkSetDword(key, L"ActiveLongPressMs", Ctx->LongPressMs);
    PkSetDword(key, L"ActiveDisplayOffTap", Ctx->DisplayOffTap);
    PkSetDword(key, L"Presses", Ctx->Presses);
    PkSetDword(key, L"ShortPresses", Ctx->ShortPresses);
    PkSetDword(key, L"LongPresses", Ctx->LongPresses);
    PkSetDword(key, L"WakeTaps", Ctx->WakeTaps);
    PkSetDword(key, L"LostReleases", Ctx->LostReleases);
    PkSetDword(key, L"LastHoldMs", Ctx->LastHoldMs);
    PkSetDword(key, L"I2cErrors", Ctx->I2cErrors);
    PkSetDword(key, L"SubmitErrors", Ctx->SubmitErrors);
    PkSetDword(key, L"PwronKeyReg", Ctx->PwronKeyReg);
    PkSetDword(key, L"DisplayOn", (ULONG)Ctx->DisplayOn);
    PkSetDword(key, L"HoldsToService", Ctx->HoldsToService);
    PkSetDword(key, L"HoldsToSleepButton", Ctx->HoldsToSleepButton);
    PkSetDword(key, L"HoldChecksFailed", Ctx->HoldChecksFailed);
    PkSetDword(key, L"Interrupts", Ctx->Interrupts);
    PkSetDword(key, L"GlitchRises", Ctx->GlitchRises);
    PkSetDword(key, L"GlitchFalls", Ctx->GlitchFalls);
    PkSetDword(key, L"LevelReleases", Ctx->LevelReleases);
    PkSetDword(key, L"ClockRestarts", Ctx->ClockRestarts);
    PkSetDword(key, L"Polls", Ctx->Polls);
    PkSetDword(key, L"PollFailures", Ctx->PollFailures);
    PkSetDword(key, L"OtherAcks", Ctx->OtherAcks);
    PkSetDword(key, L"IntConfigReg", Ctx->IntConfigReg);
    PkSetDword(key, L"IntMsk0Reg", Ctx->IntMsk0Reg);
    PkSetDword(key, L"SysStsAtStart", Ctx->SysStsAtStart);
    PkSetDword(key, L"DriverRevision", 15);
    PkSetDword(key, L"EventCount", Ctx->EventCount);
    {
        UNICODE_STRING n;

        RtlInitUnicodeString(&n, L"EventLog");
        (VOID)WdfRegistryAssignValue(key, &n, REG_BINARY, sizeof(Ctx->Log), Ctx->Log);
    }
    WdfRegistryClose(key);
}

/* One event into the ring (memory only; PkRecord writes it out). Lock held. */
static
PK_EVENT *
PkLogEvent(
    _In_ PPK_CONTEXT Ctx,
    _In_ UCHAR Source,
    _In_ ULONGLONG Now
    )
{
    PK_EVENT *e = &Ctx->Log[Ctx->EventCount % PK_LOG_ENTRIES];
    ULONG held = Ctx->State != PK_IDLE ? PkMs(Ctx->DownTime, Now) : 0;

    RtlZeroMemory(e, sizeof(*e));
    e->TimeMs = PkMs(Ctx->StartTime, Now);
    e->Seq = (USHORT)Ctx->EventCount;
    e->HeldMs = (USHORT)(held > 0xFFFF ? 0xFFFF : held);
    e->Source = Source;
    e->StateBefore = (UCHAR)Ctx->State;
    e->StateAfter = (UCHAR)Ctx->State;
    Ctx->EventCount++;
    return e;
}

/* The decision into an event: the steps and the state they left. */
static
VOID
PkLogResult(
    _Inout_ PK_EVENT *E,
    _In_ const PKG_RESULT *Result
    )
{
    ULONG i;

    E->StateAfter = (UCHAR)Result->NewState;
    E->OpCount = (UCHAR)Result->Count;
    for (i = 0; i < Result->Count && i < RTL_NUMBER_OF(E->Ops); i++) {
        E->Ops[i] = Result->Op[i];
    }
}

/*
 * Once per driver start, before the ring is first written: the ring and
 * counters the previous start left (a hold shuts Windows down, so its record
 * is read after the next boot) go to EventLogPrevious, EventCountPrevious,
 * LongPressesPrevious and ShortPressesPrevious.
 */
static
VOID
PkSavePrevious(
    _In_ PPK_CONTEXT Ctx
    )
{
    WDFKEY key;
    UNICODE_STRING n;
    UCHAR buf[sizeof(Ctx->Log)];
    ULONG length = 0, type = 0, v;
    static const PCWSTR names[][2] = {
        { L"EventCount", L"EventCountPrevious" },
        { L"LongPresses", L"LongPressesPrevious" },
        { L"ShortPresses", L"ShortPressesPrevious" },
        { L"HoldsToService", L"HoldsToServicePrevious" },
    };
    ULONG i;

    if (Ctx->PreviousSaved) {
        return;
    }
    Ctx->PreviousSaved = TRUE;
    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(Ctx->Device, PLUGPLAY_REGKEY_DEVICE, KEY_READ | KEY_WRITE,
                                             WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        return;
    }
    RtlInitUnicodeString(&n, L"EventLog");
    if (NT_SUCCESS(WdfRegistryQueryValue(key, &n, sizeof(buf), buf, &length, &type)) &&
        type == REG_BINARY && length == sizeof(buf)) {
        RtlInitUnicodeString(&n, L"EventLogPrevious");
        (VOID)WdfRegistryAssignValue(key, &n, REG_BINARY, length, buf);
        for (i = 0; i < RTL_NUMBER_OF(names); i++) {
            RtlInitUnicodeString(&n, names[i][0]);
            if (NT_SUCCESS(WdfRegistryQueryULong(key, &n, &v))) {
                PkSetDword(key, names[i][1], v);
            }
        }
    }
    WdfRegistryClose(key);
}

/* LongPressMs and DisplayOffTap from Device Parameters; defaults if absent. */
static
VOID
PkReadSettings(
    _In_ PPK_CONTEXT Ctx
    )
{
    WDFKEY key;
    UNICODE_STRING n;
    ULONG v;

    Ctx->LongPressMs = PK_LONG_DEFAULT_MS;
    Ctx->DisplayOffTap = PK_TAP_POWER;
    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(Ctx->Device, PLUGPLAY_REGKEY_DEVICE, KEY_READ,
                                             WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        return;
    }
    RtlInitUnicodeString(&n, L"LongPressMs");
    if (NT_SUCCESS(WdfRegistryQueryULong(key, &n, &v))) {
        if (v != 0 && v < PK_LONG_MIN_MS) {
            v = PK_LONG_MIN_MS;
        } else if (v > PK_LONG_MAX_MS) {
            v = PK_LONG_MAX_MS;
        }
        Ctx->LongPressMs = v;
    }
    RtlInitUnicodeString(&n, L"DisplayOffTap");
    if (NT_SUCCESS(WdfRegistryQueryULong(key, &n, &v)) && v <= PK_TAP_PRESENT) {
        Ctx->DisplayOffTap = v;
    }
    WdfRegistryClose(key);
}

NTSTATUS
PkDisplayStateChanged(
    _In_ LPCGUID SettingGuid,
    _In_reads_bytes_(ValueLength) PVOID Value,
    _In_ ULONG ValueLength,
    _Inout_opt_ PVOID Context
    )
{
    PPK_CONTEXT ctx = (PPK_CONTEXT)Context;

    UNREFERENCED_PARAMETER(SettingGuid);

    if (ctx != NULL && Value != NULL && ValueLength >= sizeof(ULONG)) {
        /* Dimmed counts as on. */
        InterlockedExchange(&ctx->DisplayOn, *(PULONG)Value != 0 ? 1 : 0);
    }
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------ long press */

static
ULONG
PkHeldMs(
    _In_ PPK_CONTEXT Ctx
    )
{
    return PkMs(Ctx->DownTime, PkNow());
}

/* A sane "down" read of the key (PkgSamePress's watch window). Lock held. */
static
VOID
PkNoteDown(
    _In_ PPK_CONTEXT Ctx,
    _In_ ULONGLONG Now
    )
{
    ULONG gap = PkMs(Ctx->LastDownTime, Now);

    if (gap > Ctx->WindowGapMs) {
        Ctx->WindowGapMs = gap;
    }
    Ctx->LastDownTime = Now;
}

/* The longest unwatched stretch since the last key interrupt, up to Now. */
static
ULONG
PkGapMs(
    _In_ PPK_CONTEXT Ctx,
    _In_ ULONGLONG Now
    )
{
    ULONG gap = PkMs(Ctx->LastDownTime, Now);

    return gap > Ctx->WindowGapMs ? gap : Ctx->WindowGapMs;
}

/*
 * A confirmed hold. Lock held, PASSIVE_LEVEL. Every IOCTL the service has
 * pending is completed (there is normally one); with none the hold is the
 * HID sleep button, as in 1.0.0.13. A hold is never kept for a service that
 * comes later: a shutdown long after the key was let go would be a surprise.
 */
static
VOID
PkHold(
    _In_ PPK_CONTEXT Ctx,
    _In_ ULONG HeldMs
    )
{
    WDFREQUEST request;
    PK_HOLD_EVENT *event;
    ULONG waiting = 0;
    NTSTATUS status;

    Ctx->LastHoldMs = HeldMs;
    Ctx->LongPresses++;
    while (Ctx->HoldQueue != NULL &&
           NT_SUCCESS(WdfIoQueueRetrieveNextRequest(Ctx->HoldQueue, &request))) {
        status = WdfRequestRetrieveOutputBuffer(request, sizeof(*event), (PVOID *)&event, NULL);
        if (!NT_SUCCESS(status)) {
            WdfRequestComplete(request, status);
            continue;
        }
        RtlZeroMemory(event, sizeof(*event));
        event->Size = sizeof(*event);
        event->Version = PK_HOLD_EVENT_VERSION;
        event->HeldMs = HeldMs;
        event->LongPressMs = Ctx->LongPressMs;
        event->Holds = Ctx->LongPresses;
        WdfRequestCompleteWithInformation(request, STATUS_SUCCESS, sizeof(*event));
        waiting++;
    }
    if (PkgRouteHold(waiting) == PKG_ROUTE_SERVICE) {
        Ctx->HoldsToService++;
    } else {
        Ctx->HoldsToSleepButton++;
        PkClick(Ctx, PK_USAGE_SLEEP);
    }
    PK_LOG("long press %u (%u ms): %u waiting request(s)%s", Ctx->LongPresses, HeldMs, waiting,
           waiting != 0 ? "" : ", System Sleep sent");
}

/* A press that ended before LongPressMs. Lock held. */
static
VOID
PkShortPress(
    _In_ PPK_CONTEXT Ctx
    )
{
    const BOOLEAN displayOn = InterlockedCompareExchange(&Ctx->DisplayOn, 0, 0) != 0;
    Ctx->LastHoldMs = PkHeldMs(Ctx);
    (VOID)WdfTimerStop(Ctx->Timer, FALSE);
    Ctx->ShortPresses++;
    if (!displayOn && Ctx->DisplayOffTap == PK_TAP_WAKE) {
        Ctx->WakeTaps++;
        PkClick(Ctx, PK_USAGE_WAKE);
    } else if (!displayOn && Ctx->DisplayOffTap == PK_TAP_PRESENT) {
        Ctx->WakeTaps++;
        PoSetSystemState(ES_DISPLAY_REQUIRED | ES_USER_PRESENT);
    } else {
        PkClick(Ctx, PK_USAGE_POWER);
    }
    PK_LOG("short press %u (%u ms, display %s)", Ctx->ShortPresses, Ctx->LastHoldMs,
           displayOn ? "on" : "off");
}

/* Carry out what gesture.h decided, in order. Lock held. */
static
VOID
PkRun(
    _In_ PPK_CONTEXT Ctx,
    _In_ const PKG_RESULT *Result,
    _In_ ULONG HeldMs
    )
{
    ULONG i;
    BOOLEAN record = FALSE;

    for (i = 0; i < Result->Count; i++) {
        switch (Result->Op[i]) {
        case PKG_OP_BEGIN_PRESS:
            Ctx->DownTime = PkNow();
            Ctx->Presses++;
            RtlZeroMemory(&Ctx->Press, sizeof(Ctx->Press));
            Ctx->LastDownTime = Ctx->DownTime;
            Ctx->WindowGapMs = 0;
            Ctx->LastPollLevel = PKG_LEVEL_DOWN;
            break;
        case PKG_OP_TAP:
            PkShortPress(Ctx);
            break;
        case PKG_OP_LOST_RELEASE:
            Ctx->LostReleases++;
            break;
        case PKG_OP_START_TIMER:
            /* Starting a timer that is already running sets it anew. */
            (VOID)WdfTimerStart(Ctx->Timer, WDF_REL_TIMEOUT_IN_MS(Result->TimerMs));
            break;
        case PKG_OP_STOP_TIMER:
            (VOID)WdfTimerStop(Ctx->Timer, FALSE);
            break;
        case PKG_OP_HOLD:
            PkHold(Ctx, HeldMs);
            break;
        case PKG_OP_RECORD:
            record = TRUE;      /* once, after the state is set */
            break;
        case PKG_OP_CHECK_FAILED:
            Ctx->HoldChecksFailed++;
            break;
        case PKG_OP_GLITCH_RISE:
            Ctx->GlitchRises++;
            Ctx->Press.GlitchRise = 1;
            break;
        case PKG_OP_GLITCH_FALL:
            Ctx->GlitchFalls++;
            Ctx->Press.GlitchRise = 0;
            break;
        case PKG_OP_UP_READ:
            Ctx->Press.UpReads++;
            break;
        case PKG_OP_RESTART_CLOCK:
            Ctx->DownTime = PkNow();
            Ctx->Press.UpReads = 0;
            Ctx->ClockRestarts++;
            break;
        case PKG_OP_LEVEL_RELEASE:
            Ctx->LevelReleases++;
            break;
        case PKG_OP_POLL_FAILED:
            Ctx->PollFailures++;
            break;
        default:
            break;
        }
    }
    Ctx->State = Result->NewState;
    if (record) {
        PkRecord(Ctx);
    }
}

/*
 * The timer, PASSIVE_LEVEL (a work item behind it), so the key can be read
 * over I2C. While the press is younger than LongPressMs it reads the key's
 * level every PKG_POLL_MS (PkgOnPoll); at LongPressMs it is the hold check: a
 * hold needs the key read down twice, no key edge waiting in INT_STS0
 * between the reads, and PWRON_KEY reading back what it read at start (a bus
 * that returns zeros would otherwise look like a key held down).
 */
VOID
PkEvtTimer(
    _In_ WDFTIMER Timer
    )
{
    PPK_CONTEXT ctx = PkGetContext((WDFDEVICE)WdfTimerGetParentObject(Timer));
    PKG_HOLD_CHECK check;
    PKG_RESULT result;
    UCHAR sts1 = 0, sts2 = 0, edges = 0, key = 0;
    ULONGLONG now;
    ULONG held;
    unsigned action;
    PK_EVENT *e;

    WdfWaitLockAcquire(ctx->Lock, NULL);
    now = PkNow();
    held = PkMs(ctx->DownTime, now);
    action = PkgTimerAction(ctx->InD0, ctx->State, held, ctx->LongPressMs);

    if (action == PKG_TIMER_POLL) {
        BOOLEAN sysOk, keyOk, sane;
        unsigned level;

        ctx->Polls++;
        sysOk = NT_SUCCESS(PkRead(ctx, RK806_SYS_STS, &sts1));
        keyOk = sysOk && NT_SUCCESS(PkRead(ctx, RK806_PWRON_KEY, &key));
        sane = keyOk && (!ctx->PwronKeyKnown || key == ctx->PwronKeyReg);
        level = PkgLevel(sysOk && keyOk, (sts1 & RK806_PWRON_STS) != 0, sane);
        if (level == PKG_LEVEL_DOWN) {
            PkNoteDown(ctx, now);
        }
        ctx->Press.GapMs = PkGapMs(ctx, now);
        result = PkgOnPoll(ctx->InD0, ctx->State, held, ctx->LongPressMs, level != PKG_LEVEL_UNKNOWN,
                           level == PKG_LEVEL_DOWN, &ctx->Press);
        /*
         * Logged when the level changes or something is decided, not every
         * 30 ms (a failed read is a decision of nothing: logged once, as a
         * change to "unknown", so a dead bus cannot flush the ring).
         */
        if (level != ctx->LastPollLevel || PkgDecides(&result)) {
            e = PkLogEvent(ctx, PK_SRC_POLL, now);
            e->SysSts = sts1;
            e->PwronKey = key;
            e->Level = (UCHAR)level;
            e->ReadFlags = (UCHAR)((sysOk ? PK_RD_SYS : 0) | (keyOk ? PK_RD_KEY : 0) | (sane ? PK_RD_SANE : 0));
            PkLogResult(e, &result);
            PkgAdd(&result, PKG_OP_RECORD);
        }
        ctx->LastPollLevel = (UCHAR)level;
        PkRun(ctx, &result, held);
        WdfWaitLockRelease(ctx->Lock);
        return;
    }

    RtlZeroMemory(&check, sizeof(check));
    if (action == PKG_TIMER_CHECK) {
        BOOLEAN ok1, okE, ok2, okK;

        ok1 = NT_SUCCESS(PkRead(ctx, RK806_SYS_STS, &sts1));
        okE = ok1 && NT_SUCCESS(PkRead(ctx, RK806_INT_STS0, &edges));
        ok2 = okE && NT_SUCCESS(PkRead(ctx, RK806_SYS_STS, &sts2));
        okK = ok2 && NT_SUCCESS(PkRead(ctx, RK806_PWRON_KEY, &key));
        check.ReadOk = okK;
        check.FirstDown = (sts1 & RK806_PWRON_STS) == 0;
        check.SecondDown = (sts2 & RK806_PWRON_STS) == 0;
        check.EdgesPending = (edges & RK806_KEY_EVENTS) != 0;
        check.BusSane = !ctx->PwronKeyKnown || key == ctx->PwronKeyReg;
        if (!check.ReadOk || !check.BusSane) {
            PK_LOG("cannot confirm the key at %u ms (PWRON_KEY 0x%02X, was 0x%02X)", held, key,
                   ctx->PwronKeyReg);
        } else if (check.FirstDown && check.SecondDown) {
            PkNoteDown(ctx, now);
        }
        result = PkgOnTimer(ctx->InD0, ctx->State, held, ctx->LongPressMs, PK_LONG_MAX_MS, &check);
        e = PkLogEvent(ctx, PK_SRC_CHECK, now);
        e->IntSts0 = edges;
        e->SysSts = sts1;
        e->Aux = sts2;
        e->PwronKey = key;
        e->Level = (UCHAR)(!check.ReadOk || !check.BusSane ? PKG_LEVEL_UNKNOWN :
                           check.FirstDown && check.SecondDown ? PKG_LEVEL_DOWN : PKG_LEVEL_UP);
        e->ReadFlags = (UCHAR)((ok1 ? PK_RD_SYS : 0) | (okE ? PK_RD_STS0 : 0) | (ok2 ? PK_RD_SYS2 : 0) |
                               (okK ? PK_RD_KEY : 0) | (okK && check.BusSane ? PK_RD_SANE : 0));
        PkLogResult(e, &result);
        PkgAdd(&result, PKG_OP_RECORD);
    } else {
        /* Idle, after a hold, given up, or a stale callback: nothing to read. */
        result = PkgOnTimer(ctx->InD0, ctx->State, held, ctx->LongPressMs, PK_LONG_MAX_MS, &check);
    }
    PkRun(ctx, &result, held);
    WdfWaitLockRelease(ctx->Lock);
}

/*
 * INT_STS0 with a key event. PASSIVE_LEVEL, from the ISR with Lock held.
 * E is this interrupt's log entry.
 */
static
VOID
PkKeyEvents(
    _In_ PPK_CONTEXT Ctx,
    _In_ UCHAR Sts0,
    _Inout_ PK_EVENT *E,
    _In_ ULONGLONG Now
    )
{
    BOOLEAN fall = (Sts0 & RK806_PWRON_FALL) != 0;
    BOOLEAN rise = (Sts0 & RK806_PWRON_RISE) != 0;
    unsigned level = PKG_LEVEL_UNKNOWN;
    PKG_RESULT result;
    UCHAR sts = 0, key = 0;
    BOOLEAN sysOk = FALSE, keyOk = FALSE, sane = FALSE;
    ULONG gap;

    if (Ctx->LongPressMs == 0) {
        /*
         * As 1.0.0.11. A short tap can deliver both edges in one read:
         * report the press and then the release, so that Windows still sees
         * the button.
         */
        if (fall && Ctx->UsageDown == PK_USAGE_NONE &&
            NT_SUCCESS(PkSubmit(Ctx, PK_USAGE_POWER))) {
            Ctx->Presses++;
        }
        if (rise && Ctx->UsageDown != PK_USAGE_NONE) {
            (void)PkSubmit(Ctx, PK_USAGE_NONE);
        }
        PkRecord(Ctx);
        return;
    }

    /* 1.0.0.15: the key's level on every key edge, with the bus check. */
    if (PkgNeedsLevel(fall, rise)) {
        sysOk = NT_SUCCESS(PkRead(Ctx, RK806_SYS_STS, &sts));
        keyOk = sysOk && NT_SUCCESS(PkRead(Ctx, RK806_PWRON_KEY, &key));
        sane = keyOk && (!Ctx->PwronKeyKnown || key == Ctx->PwronKeyReg);
        level = PkgLevel(sysOk && keyOk, (sts & RK806_PWRON_STS) != 0, sane);
    }
    gap = PkGapMs(Ctx, Now);
    Ctx->Press.GapMs = gap;
    result = PkgOnEdges(Ctx->State, fall, rise, level, Ctx->LongPressMs, &Ctx->Press);

    E->SysSts = sts;
    E->PwronKey = key;
    E->Aux = (UCHAR)(gap > 255 ? 255 : gap);
    E->Level = (UCHAR)level;
    E->ReadFlags |= (UCHAR)((sysOk ? PK_RD_SYS : 0) | (keyOk ? PK_RD_KEY : 0) | (sane ? PK_RD_SANE : 0));
    PkLogResult(E, &result);

    /* A new watch window: INT_STS0 was empty after this read. */
    Ctx->WindowGapMs = 0;
    if (level == PKG_LEVEL_DOWN) {
        Ctx->LastDownTime = Now;
    }
    PkgAdd(&result, PKG_OP_RECORD);     /* every key interrupt goes to the registry */
    PkRun(Ctx, &result, PkMs(Ctx->DownTime, Now));
}

/* ------------------------------------------------------------ interrupt */

/*
 * Active low, only the key's press and release unmasked, nothing pending.
 * Called at PASSIVE_LEVEL from D0Entry, before the interrupt is enabled.
 */
static
NTSTATUS
PkConfigurePmic(
    _In_ PPK_CONTEXT Ctx
    )
{
    UCHAR config;
    NTSTATUS status;

    status = PkRead(Ctx, RK806_GPIO_INT_CONFIG, &config);
    if (!NT_SUCCESS(status)) {
        PK_LOG("the RK806 does not answer at the I2C address in _CRS (0x%08X)", status);
        return status;
    }
    if (config & RK806_INT_POL_H) {
        status = PkWrite(Ctx, RK806_GPIO_INT_CONFIG, (UCHAR)(config & ~RK806_INT_POL_H));
        if (!NT_SUCCESS(status)) {
            return status;
        }
    }
    status = PkWrite(Ctx, RK806_INT_MSK0, (UCHAR)~RK806_KEY_EVENTS);
    if (NT_SUCCESS(status)) {
        status = PkWrite(Ctx, RK806_INT_MSK1, 0xFF);
    }
    /* Once, at start, everything pending (Linux acks the masked ones at init too). */
    if (NT_SUCCESS(status)) {
        status = PkWrite(Ctx, RK806_INT_STS0, 0xFF);
    }
    if (NT_SUCCESS(status)) {
        status = PkWrite(Ctx, RK806_INT_STS1, 0xFF);
    }
    Ctx->PwronKeyKnown = NT_SUCCESS(PkRead(Ctx, RK806_PWRON_KEY, &Ctx->PwronKeyReg));

    /* 1.0.0.15: what the PMIC holds now, for the record. */
    {
        UCHAR msk0 = 0, msk1 = 0, sys = 0, sts0 = 0, sts1 = 0;
        PK_EVENT *e;

        (VOID)PkRead(Ctx, RK806_INT_MSK0, &msk0);
        (VOID)PkRead(Ctx, RK806_INT_MSK1, &msk1);
        (VOID)PkRead(Ctx, RK806_SYS_STS, &sys);
        (VOID)PkRead(Ctx, RK806_INT_STS0, &sts0);
        (VOID)PkRead(Ctx, RK806_INT_STS1, &sts1);
        Ctx->IntConfigReg = config;
        Ctx->IntMsk0Reg = msk0;
        Ctx->SysStsAtStart = sys;
        WdfWaitLockAcquire(Ctx->Lock, NULL);
        e = PkLogEvent(Ctx, PK_SRC_SETUP, PkNow());
        e->IntSts0 = config;
        e->IntSts1 = msk0;
        e->Aux = msk1;
        e->SysSts = sys;
        e->PwronKey = Ctx->PwronKeyReg;
        e->Ops[0] = sts0;       /* INT_STS0 after the clear */
        e->Ops[1] = sts1;       /* INT_STS1 after the clear */
        e->ReadFlags = (UCHAR)(Ctx->PwronKeyKnown ? PK_RD_KEY : 0);
        WdfWaitLockRelease(Ctx->Lock);
    }
    PK_LOG("RK806 interrupt set up (GPIO_INT_CONFIG was 0x%02X, PWRON_KEY 0x%02X): 0x%08X",
           config, Ctx->PwronKeyReg, status);
    return status;
}

BOOLEAN
PkEvtInterruptIsr(
    _In_ WDFINTERRUPT Interrupt,
    _In_ ULONG MessageID
    )
{
    PPK_CONTEXT ctx = PkGetContext(WdfInterruptGetDevice(Interrupt));
    UCHAR sts0 = 0, sts1 = 0, ack;
    BOOLEAN sts1Ok = FALSE;
    NTSTATUS status;
    LARGE_INTEGER backoff;
    ULONGLONG now;
    PK_EVENT *e;

    UNREFERENCED_PARAMETER(MessageID);

    /* Serialize both the latch and the state it represents against expiry. */
    WdfWaitLockAcquire(ctx->Lock, NULL);
    now = PkNow();
    ctx->Interrupts++;
    status = PkRead(ctx, RK806_INT_STS0, &sts0);
    if (NT_SUCCESS(status)) {
        sts1Ok = NT_SUCCESS(PkRead(ctx, RK806_INT_STS1, &sts1));
        /*
         * 1.0.0.15: write back only the key's two bits, as Linux and the
         * firmware do. Anything else only when no key bit is set: then it is
         * what holds the line low, and it has to go.
         */
        ack = (UCHAR)(sts0 & RK806_KEY_EVENTS);
        if (ack != 0) {
            status = PkWrite(ctx, RK806_INT_STS0, ack);
        } else if (sts0 != 0 || sts1 != 0) {
            ctx->OtherAcks++;
            if (sts0 != 0) {
                status = PkWrite(ctx, RK806_INT_STS0, sts0);
            }
            if (sts1Ok && sts1 != 0) {
                (void)PkWrite(ctx, RK806_INT_STS1, sts1);
            }
        }
    }

    if (!NT_SUCCESS(status)) {
        /*
         * The line stays low and the interrupt comes straight back. Do not
         * spin a CPU on it: an I2C bus that is gone answers no faster.
         */
        if ((ctx->I2cErrors++ % 100) == 0) {
            PK_LOG("cannot read or clear INT_STS0 (0x%08X, %u times)", status, ctx->I2cErrors);
            e = PkLogEvent(ctx, PK_SRC_ISR_FAIL, now);
            e->IntSts0 = sts0;
            e->IntSts1 = sts1;
            PkRecord(ctx);
        }
        WdfWaitLockRelease(ctx->Lock);
        backoff.QuadPart = -10 * 1000 * 100;   /* 100 ms */
        KeDelayExecutionThread(KernelMode, FALSE, &backoff);
        return TRUE;
    }

    e = PkLogEvent(ctx, (sts0 & RK806_KEY_EVENTS) ? PK_SRC_ISR_KEY : PK_SRC_ISR_OTHER, now);
    e->IntSts0 = sts0;
    e->IntSts1 = sts1;
    e->ReadFlags = (UCHAR)(PK_RD_STS0 | (sts1Ok ? PK_RD_STS1 : 0) | PK_RD_ACK |
                           ((sts0 & RK806_KEY_EVENTS) == 0 && (sts0 | sts1) != 0 ? PK_RD_OTHER_ACK : 0));
    if (sts0 & RK806_KEY_EVENTS) {
        PkKeyEvents(ctx, sts0, e, now);
    } else if ((ctx->OtherAcks % 64) == 1 || (sts0 | sts1) == 0) {
        /* Not every one of a storm goes to the registry. */
        PkRecord(ctx);
    }
    WdfWaitLockRelease(ctx->Lock);
    return TRUE;
}

/* ------------------------------------------------------------------- I/O */

/*
 * IOCTL_PK_WAIT_HOLD from the VitaPowerKeyHold service: parked in HoldQueue
 * until a hold (PkHold) or until the handle is closed (cancelled by the
 * framework). The device's security descriptor (INF) lets only SYSTEM and
 * Administrators open it.
 */
VOID
PkEvtIoDeviceControl(
    _In_ WDFQUEUE Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t OutputBufferLength,
    _In_ size_t InputBufferLength,
    _In_ ULONG IoControlCode
    )
{
    PPK_CONTEXT ctx = PkGetContext(WdfIoQueueGetDevice(Queue));
    NTSTATUS status;

    UNREFERENCED_PARAMETER(InputBufferLength);

    if (IoControlCode != IOCTL_PK_WAIT_HOLD) {
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }
    if (OutputBufferLength < sizeof(PK_HOLD_EVENT)) {
        WdfRequestComplete(Request, STATUS_BUFFER_TOO_SMALL);
        return;
    }
    /* Under the lock, so that a hold being decided now either sees it or not at all. */
    WdfWaitLockAcquire(ctx->Lock, NULL);
    status = WdfRequestForwardToIoQueue(Request, ctx->HoldQueue);
    WdfWaitLockRelease(ctx->Lock);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
    }
}

/* ------------------------------------------------------------------ PnP */

NTSTATUS
PkEvtPrepareHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesRaw,
    _In_ WDFCMRESLIST ResourcesTranslated
    )
{
    PPK_CONTEXT ctx = PkGetContext(Device);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR raw, trans;
    WDF_INTERRUPT_CONFIG icfg;
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_IO_TARGET_OPEN_PARAMS open;
    DECLARE_UNICODE_STRING_SIZE(path, RESOURCE_HUB_PATH_SIZE);
    ULONG count, i;
    NTSTATUS status;

    ctx->HaveSpb = FALSE;
    ctx->Interrupt = NULL;

    count = WdfCmResourceListGetCount(ResourcesTranslated);
    for (i = 0; i < count; i++) {
        trans = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        raw = WdfCmResourceListGetDescriptor(ResourcesRaw, i);
        if (trans == NULL || raw == NULL) {
            continue;
        }
        if (trans->Type == CmResourceTypeConnection &&
            trans->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_SERIAL &&
            trans->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C &&
            !ctx->HaveSpb) {
            ctx->SpbConnectionId.LowPart = trans->u.Connection.IdLowPart;
            ctx->SpbConnectionId.HighPart = trans->u.Connection.IdHighPart;
            ctx->HaveSpb = TRUE;
        } else if (trans->Type == CmResourceTypeInterrupt && ctx->Interrupt == NULL) {
            WDF_INTERRUPT_CONFIG_INIT(&icfg, PkEvtInterruptIsr, NULL);
            icfg.PassiveHandling = TRUE;
            icfg.InterruptRaw = raw;
            icfg.InterruptTranslated = trans;
            status = WdfInterruptCreate(Device, &icfg, WDF_NO_OBJECT_ATTRIBUTES,
                                        &ctx->Interrupt);
            if (!NT_SUCCESS(status)) {
                PK_LOG("WdfInterruptCreate failed 0x%08X", status);
                return status;
            }
        }
    }

    if (!ctx->HaveSpb || ctx->Interrupt == NULL) {
        PK_LOG("_CRS needs an I2cSerialBus and a GpioInt (have I2C %u, interrupt %u)",
               ctx->HaveSpb, ctx->Interrupt != NULL);
        return STATUS_NOT_FOUND;
    }

    status = RESOURCE_HUB_CREATE_PATH_FROM_ID(&path,
                                              ctx->SpbConnectionId.LowPart,
                                              ctx->SpbConnectionId.HighPart);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = Device;
    status = WdfIoTargetCreate(Device, &attr, &ctx->SpbTarget);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&open, &path, GENERIC_READ | GENERIC_WRITE);
    status = WdfIoTargetOpen(ctx->SpbTarget, &open);
    if (!NT_SUCCESS(status)) {
        PK_LOG("opening the I2C connection failed 0x%08X", status);
        WdfObjectDelete(ctx->SpbTarget);
        ctx->SpbTarget = NULL;
        return status;
    }

    if (!ctx->VhfStarted) {
        status = VhfStart(ctx->Vhf);
        if (!NT_SUCCESS(status)) {
            PK_LOG("VhfStart failed 0x%08X", status);
            return status;
        }
        ctx->VhfStarted = TRUE;
    }
    return STATUS_SUCCESS;
}

NTSTATUS
PkEvtReleaseHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesTranslated
    )
{
    PPK_CONTEXT ctx = PkGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    if (ctx->SpbTarget != NULL) {
        WdfIoTargetClose(ctx->SpbTarget);
        WdfObjectDelete(ctx->SpbTarget);
        ctx->SpbTarget = NULL;
    }
    ctx->Interrupt = NULL;
    return STATUS_SUCCESS;
}

NTSTATUS
PkEvtD0Entry(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE PreviousState
    )
{
    PPK_CONTEXT ctx = PkGetContext(Device);
    NTSTATUS status;

    UNREFERENCED_PARAMETER(PreviousState);

    PkSavePrevious(ctx);
    PkReadSettings(ctx);
    ctx->State = PK_IDLE;
    RtlZeroMemory(&ctx->Press, sizeof(ctx->Press));
    /*
     * A PMIC that does not answer is a failed start (code 10) rather than an
     * interrupt line nobody can clear.
     */
    status = PkConfigurePmic(ctx);
    if (NT_SUCCESS(status)) {
        WdfWaitLockAcquire(ctx->Lock, NULL);
        if (ctx->UsageDown != PK_USAGE_NONE) {
            (void)PkSubmit(ctx, PK_USAGE_NONE);
        }
        ctx->InD0 = TRUE;
        PK_LOG("long press %u ms (0 = off), tap with the display off: %u",
               ctx->LongPressMs, ctx->DisplayOffTap);
        PkRecord(ctx);
        WdfWaitLockRelease(ctx->Lock);
    }
    return status;
}

NTSTATUS
PkEvtD0Exit(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE TargetState
    )
{
    PPK_CONTEXT ctx = PkGetContext(Device);

    UNREFERENCED_PARAMETER(TargetState);

    /*
     * No key left down after the device goes, and no long press from a
     * timer still running. The interrupt is already disconnected.
     */
    WdfWaitLockAcquire(ctx->Lock, NULL);
    ctx->InD0 = FALSE;
    ctx->State = PK_IDLE;
    if (ctx->UsageDown != PK_USAGE_NONE) {
        (void)PkSubmit(ctx, PK_USAGE_NONE);
    }
    WdfWaitLockRelease(ctx->Lock);
    (VOID)WdfTimerStop(ctx->Timer, TRUE);
    return STATUS_SUCCESS;
}

VOID
PkEvtDeviceCleanup(
    _In_ WDFOBJECT Object
    )
{
    PPK_CONTEXT ctx = PkGetContext((WDFDEVICE)Object);

    if (ctx->DisplayNotify != NULL) {
        (VOID)PoUnregisterPowerSettingCallback(ctx->DisplayNotify);
        ctx->DisplayNotify = NULL;
    }
    if (ctx->Vhf != NULL) {
        VhfDelete(ctx->Vhf, TRUE);
        ctx->Vhf = NULL;
    }
}

NTSTATUS
PkEvtDeviceAdd(
    _In_ WDFDRIVER Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attr;
    WDFDEVICE device;
    PPK_CONTEXT ctx;
    VHF_CONFIG vcfg;
    WDF_TIMER_CONFIG tcfg;
    WDF_IO_QUEUE_CONFIG qcfg;
    static const GUID holdInterface = PK_HOLD_INTERFACE_INIT;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    /* The hold interface is for SYSTEM and Administrators (INF Security); no opens below the name. */
    WdfDeviceInitSetCharacteristics(DeviceInit, FILE_DEVICE_SECURE_OPEN, TRUE);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = PkEvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = PkEvtReleaseHardware;
    pnp.EvtDeviceD0Entry = PkEvtD0Entry;
    pnp.EvtDeviceD0Exit = PkEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, PK_CONTEXT);
    attr.EvtCleanupCallback = PkEvtDeviceCleanup;
    status = WdfDeviceCreate(&DeviceInit, &attr, &device);
    if (!NT_SUCCESS(status)) {
        PK_LOG("WdfDeviceCreate failed 0x%08X", status);
        return status;
    }

    ctx = PkGetContext(device);
    ctx->Device = device;
    ctx->StartTime = PkNow();
    ctx->LongPressMs = PK_LONG_DEFAULT_MS;
    ctx->DisplayOn = 1;

    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = device;
    status = WdfWaitLockCreate(&attr, &ctx->Lock);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    /* Passive level, for the I2C read and the registry in the callback. */
    WDF_TIMER_CONFIG_INIT(&tcfg, PkEvtTimer);
    tcfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = device;
    attr.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfTimerCreate(&tcfg, &attr, &ctx->Timer);
    if (!NT_SUCCESS(status)) {
        PK_LOG("WdfTimerCreate failed 0x%08X", status);
        return status;
    }

    VHF_CONFIG_INIT(&vcfg, WdfDeviceWdmGetDeviceObject(device),
                    (USHORT)sizeof(PkReportDescriptor), (PUCHAR)PkReportDescriptor);
    vcfg.VhfClientContext = ctx;
    status = VhfCreate(&vcfg, &ctx->Vhf);
    if (!NT_SUCCESS(status)) {
        PK_LOG("VhfCreate failed 0x%08X (is vhf the lower filter?)", status);
        ctx->Vhf = NULL;
        return status;
    }

    /*
     * 1.0.0.14: the hold interface. Both queues work whatever the device's
     * power state, so a pending request is never held back or failed by a
     * D0 exit; the framework cancels it when the device goes away.
     */
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchParallel);
    qcfg.EvtIoDeviceControl = PkEvtIoDeviceControl;
    qcfg.PowerManaged = WdfFalse;
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ExecutionLevel = WdfExecutionLevelPassive;     /* it takes the wait lock */
    status = WdfIoQueueCreate(device, &qcfg, &attr, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        PK_LOG("default queue failed 0x%08X", status);
        return status;
    }
    WDF_IO_QUEUE_CONFIG_INIT(&qcfg, WdfIoQueueDispatchManual);
    qcfg.PowerManaged = WdfFalse;
    status = WdfIoQueueCreate(device, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, &ctx->HoldQueue);
    if (!NT_SUCCESS(status)) {
        PK_LOG("hold queue failed 0x%08X", status);
        return status;
    }
    status = WdfDeviceCreateDeviceInterface(device, &holdInterface, NULL);
    if (!NT_SUCCESS(status)) {
        PK_LOG("hold interface failed 0x%08X", status);
        return status;
    }

    /* Only "DisplayOffTap" uses it; the driver works without. */
    status = PoRegisterPowerSettingCallback(WdfDeviceWdmGetDeviceObject(device),
                                            &PkConsoleDisplayState, PkDisplayStateChanged,
                                            ctx, &ctx->DisplayNotify);
    if (!NT_SUCCESS(status)) {
        PK_LOG("no display state notification 0x%08X", status);
        ctx->DisplayNotify = NULL;
    }
    return STATUS_SUCCESS;
}

NTSTATUS
DriverEntry(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, PkEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}
