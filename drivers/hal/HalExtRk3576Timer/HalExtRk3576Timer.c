/*++

Module Name:

    HalExtRk3576Timer.c

Abstract:

    HAL extension that gives Windows an always-on timer on the Rockchip
    RK3576: channel 0 of the non-secure bus timer block (BUSTIMER0,
    0x2ACC0000, GIC SPI 45 = GSI 77, 24 MHz from xin24m).

Why Windows needs it
--------------------

    The per-core Arm generic timer is the HAL's clock timer.  The GTDT does
    not (and must not) mark it Always-On: its comparator stops while a core
    is powered down through PSCI CPU_SUSPEND.  Before such an idle state the
    HAL hands the next clock tick to a timer registered with TIMER_ALWAYS_ON.
    With none registered, Windows 11 22631 bugchecks the first time a core
    enters a context-losing _LPI state:

        HAL_INITIALIZATION_FAILED (0x5C)
            0x113, 0x21, <clock timer>, 0

    (ntoskrnl 10.0.22621.5909 arm64: HalProcessorIdle -> idle prepare ->
    clock switch, which bugchecks when the always-on timer global is NULL.)
    That is the 0x5C seen with the firmware's "CPU Idle States" option on.

    This extension registers that always-on timer.  The firmware publishes it
    in a CSRT resource group (VEN_RKCP&DEV_0A40) only when CPU idle states
    are enabled in setup, so turning the option off also stops this
    extension from loading.

Hardware
--------

    The RK3576 timer channel has the rk3288-timer layout (Linux
    drivers/clocksource/timer-rockchip.c): a down counter loaded from
    LOAD_COUNT1:LOAD_COUNT0, CONTROL at 0x10 (enable, mode, interrupt
    unmask) and INT_STATUS at 0x18 (write 1 to clear).  It is in the BUS
    power domain, which stays on while cores power down, so it keeps
    counting and can wake the system.  The firmware ungates
    PCLK_BUSTIMER0/CLK_TIMER0_ROOT/CLK_TIMER0 and selects xin24m before
    handing over.

    Only one-shot mode is advertised, and the counter is not advertised as
    readable, so the HAL uses this timer for nothing but the always-on role.

    Based on the structure of Microsoft's MIT-licensed i.MX timer HAL
    extensions (ms-iot/imx-iotcore, hals/halext/HalExtiMX7Timers).

--*/

#include <nthalext.h>

//
// ---------------------------------------------------------------- Definitions
//

#define RK_TIMER_LOAD_COUNT0        0x00
#define RK_TIMER_LOAD_COUNT1        0x04
#define RK_TIMER_CURRENT_VALUE0     0x08
#define RK_TIMER_CURRENT_VALUE1     0x0C
#define RK_TIMER_CONTROL            0x10
#define RK_TIMER_INT_STATUS         0x18

#define RK_TIMER_CONTROL_ENABLE             0x00000001
#define RK_TIMER_CONTROL_MODE_FREE_RUNNING  0x00000000
#define RK_TIMER_CONTROL_MODE_USER_COUNT    0x00000002
#define RK_TIMER_CONTROL_INT_UNMASK         0x00000004

#define RK_TIMER_INT_STATUS_CLEAR           0x00000001

#define RK_TIMER_REGISTER_SPAN              0x20

//
// The counter width the HAL may program in one shot.  LOAD_COUNT1 exists,
// but 32 bits are 178 s at 24 MHz, far more than the HAL's longest tick.
//

#define RK_TIMER_COUNTER_BITS               32

#define RK_TIMER_CAPABILITIES \
    (TIMER_ALWAYS_ON | TIMER_ONE_SHOT_CAPABLE | \
     TIMER_GENERATES_LINE_BASED_INTERRUPTS)

//
// ------------------------------------------------- Data Structure Definitions
//

#pragma pack(push, 1)

//
// CSRT resource descriptor (type 2 timer, subtype 0), as the firmware's
// Silicon/Rockchip/RK3576/AcpiTables/Csrt.aslc lays it out.
//

typedef struct _RK_CSRT_TIMER_DESCRIPTOR {
    CSRT_RESOURCE_DESCRIPTOR_HEADER Header;
    UINT64 BaseAddress;         // Physical base of the timer channel.
    UINT32 Size;                // Bytes of register space (0x20).
    UINT32 Gsi;                 // Global system interrupt (SPI + 32).
    UINT32 Frequency;           // Counter input clock, Hz.
    UINT32 Flags;               // Reserved, 0.
} RK_CSRT_TIMER_DESCRIPTOR, *PRK_CSRT_TIMER_DESCRIPTOR;

#pragma pack(pop)

typedef struct _RK_TIMER_DATA {
    UINT64 BaseAddress;
    UINT32 Size;
    volatile ULONG *Registers;
    TIMER_MODE Mode;
} RK_TIMER_DATA, *PRK_TIMER_DATA;

//
// ----------------------------------------------- Internal Function Prototypes
//

static TIMER_INITIALIZE RkTimerInitialize;
static TIMER_QUERY_COUNTER RkTimerQueryCounter;
static TIMER_ACKNOWLEDGE_INTERRUPT RkTimerAcknowledgeInterrupt;
static TIMER_ARM_TIMER RkTimerArm;
static TIMER_STOP RkTimerStop;

//
// ------------------------------------------------------------------ Functions
//

FORCEINLINE
ULONG
RkTimerRead (
    _In_ PRK_TIMER_DATA Timer,
    _In_ ULONG Offset
    )
{
    return READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Timer->Registers + Offset));
}

FORCEINLINE
VOID
RkTimerWrite (
    _In_ PRK_TIMER_DATA Timer,
    _In_ ULONG Offset,
    _In_ ULONG Value
    )
{
    WRITE_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Timer->Registers + Offset), Value);
}

NTSTATUS
AddResourceGroup (
    _In_ ULONG Handle,
    _In_ PCSRT_RESOURCE_GROUP_HEADER ResourceGroup
    )

/*++

Routine Description:

    Registers every timer descriptor in the RK3576 resource group with the
    HAL.  Called by halextlib's HalExtensionInit once winload matched the
    group's VEN_RKCP&DEV_0A40 against the OSExtensionDatabase.

--*/

{
    PRK_CSRT_TIMER_DESCRIPTOR Descriptor;
    RK_TIMER_DATA InternalData;
    TIMER_INITIALIZATION_BLOCK NewTimer;
    PHYSICAL_ADDRESS PhysicalAddress;
    CSRT_RESOURCE_DESCRIPTOR_HEADER RegisterHeader;
    NTSTATUS Status;
    ULONG Registered;

    Descriptor = NULL;
    Registered = 0;
    Status = STATUS_SUCCESS;

    for (;;) {
        Descriptor = (PRK_CSRT_TIMER_DESCRIPTOR)
            GetNextResourceDescriptor(Handle,
                                      ResourceGroup,
                                      (PCSRT_RESOURCE_DESCRIPTOR_HEADER)Descriptor,
                                      CSRT_RD_TYPE_TIMER,
                                      CSRT_RD_SUBTYPE_TIMER,
                                      CSRT_RD_UID_ANY);

        if (Descriptor == NULL) {
            break;
        }

        //
        // Refuse anything that is not exactly what the firmware publishes:
        // a wrong table must not turn into a timer at a wrong address.
        //

        if ((Descriptor->Header.Length < sizeof(RK_CSRT_TIMER_DESCRIPTOR)) ||
            (Descriptor->BaseAddress == 0) ||
            (Descriptor->Size < RK_TIMER_REGISTER_SPAN) ||
            (Descriptor->Gsi < 32) ||
            (Descriptor->Frequency == 0)) {

            continue;
        }

        PhysicalAddress.QuadPart = (LONGLONG)Descriptor->BaseAddress;
        Status = HalRegisterPermanentAddressUsage(PhysicalAddress, Descriptor->Size);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }

        RtlZeroMemory(&InternalData, sizeof(InternalData));
        InternalData.BaseAddress = Descriptor->BaseAddress;
        InternalData.Size = Descriptor->Size;
        InternalData.Mode = TimerModeInvalid;

        RtlZeroMemory(&NewTimer, sizeof(NewTimer));
        INITIALIZE_TIMER_HEADER(&NewTimer);
        NewTimer.FunctionTable.Initialize = RkTimerInitialize;
        NewTimer.FunctionTable.QueryCounter = RkTimerQueryCounter;
        NewTimer.FunctionTable.AcknowledgeInterrupt = RkTimerAcknowledgeInterrupt;
        NewTimer.FunctionTable.ArmTimer = RkTimerArm;
        NewTimer.FunctionTable.Stop = RkTimerStop;
        NewTimer.InternalData = &InternalData;
        NewTimer.InternalDataSize = sizeof(InternalData);
        NewTimer.CounterBitWidth = RK_TIMER_COUNTER_BITS;
        NewTimer.CounterFrequency = Descriptor->Frequency;
        NewTimer.MaxDivisor = 1;
        NewTimer.Capabilities = RK_TIMER_CAPABILITIES;
        NewTimer.Interrupt.Gsi = (LONG)Descriptor->Gsi;
        NewTimer.Interrupt.Mode = LevelSensitive;
        NewTimer.Interrupt.Polarity = InterruptActiveHigh;
        NewTimer.KnownType = TimerUnknown;
        NewTimer.Identifier = Descriptor->Header.Uid;

        RegisterHeader.Type = CSRT_RD_TYPE_TIMER;
        RegisterHeader.Subtype = CSRT_RD_SUBTYPE_TIMER;
        RegisterHeader.Length = sizeof(CSRT_RESOURCE_DESCRIPTOR_HEADER);
        RegisterHeader.Uid = Descriptor->Header.Uid;

        Status = RegisterResourceDescriptor(Handle,
                                            ResourceGroup,
                                            &RegisterHeader,
                                            &NewTimer);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }

        Registered += 1;
    }

    return (Registered != 0) ? STATUS_SUCCESS : STATUS_NOT_FOUND;
}

static
NTSTATUS
RkTimerInitialize (
    _In_ PVOID TimerData
    )
{
    PRK_TIMER_DATA Timer;
    PHYSICAL_ADDRESS PhysicalAddress;

    Timer = (PRK_TIMER_DATA)TimerData;
    if (Timer->Registers == NULL) {
        PhysicalAddress.QuadPart = (LONGLONG)Timer->BaseAddress;
        Timer->Registers = (volatile ULONG *)HalMapIoSpace(PhysicalAddress,
                                                           Timer->Size,
                                                           MmNonCached);
        if (Timer->Registers == NULL) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    //
    // Stopped, interrupt masked and acknowledged: the HAL arms it when it
    // needs it.
    //

    RkTimerWrite(Timer, RK_TIMER_CONTROL, 0);
    RkTimerWrite(Timer, RK_TIMER_INT_STATUS, RK_TIMER_INT_STATUS_CLEAR);
    Timer->Mode = TimerModeInvalid;
    return STATUS_SUCCESS;
}

static
ULONGLONG
RkTimerQueryCounter (
    _In_ PVOID TimerData
    )

/*++

    Not advertised (no TIMER_COUNTER_READABLE), so the HAL should never call
    it.  Returns the elapsed count as an up counter in case it does.

--*/

{
    PRK_TIMER_DATA Timer;

    Timer = (PRK_TIMER_DATA)TimerData;
    return (ULONGLONG)(ULONG)~RkTimerRead(Timer, RK_TIMER_CURRENT_VALUE0);
}

static
VOID
RkTimerAcknowledgeInterrupt (
    _In_ PVOID TimerData
    )
{
    PRK_TIMER_DATA Timer;

    Timer = (PRK_TIMER_DATA)TimerData;

    //
    // One shot: stop the channel so it cannot interrupt again before the
    // HAL re-arms it, then clear the level interrupt.
    //

    RkTimerWrite(Timer, RK_TIMER_CONTROL, 0);
    RkTimerWrite(Timer, RK_TIMER_INT_STATUS, RK_TIMER_INT_STATUS_CLEAR);
}

static
NTSTATUS
RkTimerArm (
    _In_ PVOID TimerData,
    _In_ TIMER_MODE Mode,
    _In_ ULONGLONG TickCount
    )
{
    PRK_TIMER_DATA Timer;

    Timer = (PRK_TIMER_DATA)TimerData;

    if (Mode != TimerModeOneShot) {
        return STATUS_INVALID_PARAMETER;
    }

    if (TickCount == 0) {
        TickCount = 1;
    }

    if (TickCount > 0xFFFFFFFFull) {
        return STATUS_INVALID_PARAMETER;
    }

    //
    // Same sequence as Linux's rk_timer_set_next_event(): disable, load,
    // enable in user-defined-count mode with the interrupt unmasked.
    //

    RkTimerWrite(Timer, RK_TIMER_CONTROL, 0);
    RkTimerWrite(Timer, RK_TIMER_INT_STATUS, RK_TIMER_INT_STATUS_CLEAR);
    RkTimerWrite(Timer, RK_TIMER_LOAD_COUNT0, (ULONG)TickCount);
    RkTimerWrite(Timer, RK_TIMER_LOAD_COUNT1, 0);
    Timer->Mode = Mode;
    RkTimerWrite(Timer,
                 RK_TIMER_CONTROL,
                 RK_TIMER_CONTROL_ENABLE |
                     RK_TIMER_CONTROL_MODE_USER_COUNT |
                     RK_TIMER_CONTROL_INT_UNMASK);

    return STATUS_SUCCESS;
}

static
VOID
RkTimerStop (
    _In_ PVOID TimerData
    )
{
    PRK_TIMER_DATA Timer;

    Timer = (PRK_TIMER_DATA)TimerData;
    RkTimerWrite(Timer, RK_TIMER_CONTROL, 0);
    RkTimerWrite(Timer, RK_TIMER_INT_STATUS, RK_TIMER_INT_STATUS_CLEAR);
    Timer->Mode = TimerModeInvalid;
}
