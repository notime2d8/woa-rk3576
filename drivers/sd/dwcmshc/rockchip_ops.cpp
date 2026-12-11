/*++

Copyright (c) 2024 Mario Bălănică <mariobalanica02@gmail.com>
Copyright (c) 2014, Fuzhou Rockchip Electronics Co., Ltd

SPDX-License-Identifier: MIT

Module Name:

    rockchip_ops.cpp

Abstract:

    Rockchip specific abstractions

Environment:

    Kernel mode only.

--*/

#include "precomp.h"
#pragma hdrstop


#include "trace.h"
#include "rockchip_ops.tmh"

#include "dwcmshc.h"
#include "rockchip_ops.h"
#include "rk_mshc_soc.h"

#define NUM_PHASES              360
#define BAD_PHASES_TO_SKIP      20

#define SAMPLE_PHASE_DEFAULT    0

//
// Phases past 270 degrees are not tested or used: Rockchip cannot guarantee
// them (the fine delay elements are 44-77 ps, so 270 plus a remainder lands
// up to 25 degrees off).  Mainline and Rockchip's Android dw_mmc-rockchip.c
// stop there too; 9.99.0.6 tuned D: to 213 in a window reaching about 346.
//
#define MAX_TUNING_PHASE        270

#define RANGE_INDEX_TO_PHASE(_Index, _NumPhases) \
        DIV_CEIL((_Index) * 360, (_NumPhases))

#define PHASE_TO_RANGE_INDEX(_Phase, _NumPhases) \
        DIV_CEIL((_Phase) * (_NumPhases), 360)

//
// Defined in dwcmshc.cpp.
//
extern BOOLEAN gCrashdumpMode;

//
// The card clock and the drive/sample phases, per SoC, are in
// rk_mshc_soc.h, with where each value comes from. In short:
//
//  - RK3576 (whose BL31 does not implement the Rockchip SiP SD/MMC service
//    the RK3588 driver calls): the card clock comes from CCLK_SRC_SDMMC0 /
//    CCLK_SRC_SDIO in the CRU, programmed here directly, and the drive and
//    sample phases live in the controller's own TIMING_CON0/1 (mainline
//    dw_mmc-rockchip.c sets internal_phase for rk3576), not in CRU phase
//    clocks.
//  - RK3566/RK3568: CLK_SDMMC0/1 in the CRU (a mux over fixed taps, no
//    divider) and the phases in the CRU's SDMMCn_CON0/1.
//

#define MSHC_TIMING_CON0                0x130   // drive phase
#define MSHC_TIMING_CON1                0x134   // sample phase

static
NTSTATUS
MshcRkSetPhase(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ BOOLEAN Sample,
    _In_ ULONG Degrees
    )
{
    ULONG Rate;
    ULONG Value;

    //
    // The card clock, i.e. the CRU rate after the fixed divide-by-two.
    //
    Rate = MshcExtension->RkCardClockHz;
    if (Rate < 1000) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    //
    // Same arithmetic as mainline rockchip_mmc_set_internal_phase() and
    // clk-mmc-phase.c (RkMmcPhaseValue): the remainder as a fraction of a
    // clock period, in 60 ps delay elements, into bits [11:1] with the
    // matching write-enable bits in the upper half.
    //
    Value = RkMmcPhaseValue(Rate, Degrees);

    if ((MshcExtension->RkMshc != NULL) && (MshcExtension->RkMshc->PhasePa != 0)) {
        //
        // Phases are CRU clocks on this SoC: drive, then sample, 4 bytes
        // apart. Not mapped in crashdump mode.
        //
        if (MshcExtension->RkCruPhase == NULL) {
            return STATUS_NOT_SUPPORTED;
        }
        WRITE_REGISTER_ULONG(
            (volatile ULONG *)(MshcExtension->RkCruPhase + (Sample ? 1 : 0)),
            Value);
        return STATUS_SUCCESS;
    }

    MshcWriteRegister(
        MshcExtension,
        Sample ? MSHC_TIMING_CON1 : MSHC_TIMING_CON0,
        Value);

    //
    // Diagnostic only (BusState record).
    //
    if (Sample) {
        MshcExtension->Bus.SamplePhase = Degrees;
    } else {
        MshcExtension->Bus.DrivePhase = Degrees;
    }

    return STATUS_SUCCESS;
}

//
// Diagnostic only: the card clock as the CRU register says it is now.
//
_Use_decl_annotations_
BOOLEAN
MshcRockchipReadCardClock(
    PMSHC_EXTENSION MshcExtension,
    PULONG CruClkSel,
    PULONG SourceHz
    )
{
    volatile ULONG *Register = MshcExtension->RkCruClkSel;
    const RK_MSHC_SOC *Soc;
    ULONG Raw;
    ULONG Mux;
    ULONG Div;

    *CruClkSel = 0;
    *SourceHz = 0;

    if ((Register == NULL) || gCrashdumpMode) {
        return FALSE;
    }

    Soc = MshcExtension->RkMshc;
    if (Soc == NULL) {
        return FALSE;
    }

    Raw = READ_REGISTER_ULONG(Register);
    Mux = (Raw >> Soc->MuxShift) & ((1UL << Soc->MuxBits) - 1);
    Div = (Soc->DivBits != 0) ? ((Raw >> Soc->DivShift) & ((1UL << Soc->DivBits) - 1)) : 0;

    *CruClkSel = Raw;
    if (Mux < Soc->ParentCount) {
        *SourceHz = Soc->ParentHz[Mux] / (Div + 1) / RK_MSHC_CLKGEN_DIV;
    }

    return TRUE;
}

_Use_decl_annotations_
NTSTATUS
MshcRockchipSetClock(
    PMSHC_EXTENSION MshcExtension,
    ULONG FrequencyKhz
    )
{
    const RK_MSHC_SOC *Soc;
    ULONG Value;
    unsigned int CardHz;

    //
    // MshcSlotInitialize refuses a controller with no table entry; this is
    // only a second line.
    //
    Soc = MshcExtension->RkMshc;
    if (Soc == NULL) {
        return STATUS_NOT_SUPPORTED;
    }

    //
    // Map the card clock select (and the CRU phase pair where the SoC has
    // one) on first use. They lie outside this device's _CRS. Not in
    // crashdump mode, where the memory manager is off limits: there the
    // clock stays where the running system left it, which is why crashdump
    // to an SD card is not supported.
    //
    if ((MshcExtension->RkCruClkSel == NULL) && !gCrashdumpMode) {
        PHYSICAL_ADDRESS CruClkSel;

        CruClkSel.QuadPart = (LONGLONG)Soc->ClkSelPa;
        MshcExtension->RkCruClkSel = (volatile ULONG *)MmMapIoSpaceEx(
            CruClkSel,
            sizeof(ULONG),
            PAGE_READWRITE | PAGE_NOCACHE);
    }

    if ((Soc->PhasePa != 0) && (MshcExtension->RkCruPhase == NULL) && !gCrashdumpMode) {
        PHYSICAL_ADDRESS CruPhase;

        CruPhase.QuadPart = (LONGLONG)Soc->PhasePa;
        MshcExtension->RkCruPhase = (volatile ULONG *)MmMapIoSpaceEx(
            CruPhase,
            2 * sizeof(ULONG),
            PAGE_READWRITE | PAGE_NOCACHE);
    }

    if (MshcExtension->RkCruClkSel == NULL) {
        MSHC_LOG_WARN(
            MshcExtension->LogHandle,
            MshcExtension,
            "CRU not mapped, clock left unchanged");
        return STATUS_NOT_SUPPORTED;
    }

    //
    // The controller sees the CRU rate divided by two. Pick the parent and
    // divider that come closest to the target without exceeding it; below
    // what the slowest setting reaches, go as low as the hardware allows
    // (RkMshcClockSelect).
    //
    Value = RkMshcClockSelect(Soc, FrequencyKhz, &CardHz);
    WRITE_REGISTER_ULONG((volatile ULONG *)MshcExtension->RkCruClkSel, Value);

    MshcExtension->RkCardClockHz = CardHz;

    //
    // Never faster than asked, so the controller's own divider stays at
    // bypass, as it does on RK3588 after a successful SiP call.
    //
    MshcExtension->Capabilities.BaseClockFrequencyKhz = FrequencyKhz;

    MSHC_LOG_INFO(
        MshcExtension->LogHandle,
        MshcExtension,
        "Card clock %u kHz asked, %u Hz set (clock select 0x%08X)",
        FrequencyKhz,
        MshcExtension->RkCardClockHz,
        Value);

    if (FrequencyKhz <= 400) {
        (VOID)MshcRkSetPhase(MshcExtension, TRUE, SAMPLE_PHASE_DEFAULT);
    }

    (VOID)MshcRkSetPhase(MshcExtension, FALSE, (FrequencyKhz >= 100000) ? 180 : 90);

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS
MshcRockchipSetVoltage(
    PMSHC_EXTENSION MshcExtension,
    SDPORT_BUS_VOLTAGE Voltage
    )
{
    UNREFERENCED_PARAMETER(MshcExtension);
    UNREFERENCED_PARAMETER(Voltage);

    //
    // vmmc is vcc_3v3_s3 on both RK3576 boards: fixed and always on. There is
    // no external supply the OS can switch, so report card power control as
    // unsupported. The controller's own PWREN is handled by the caller.
    //
    return STATUS_NOT_SUPPORTED;
}

//
// UHS-I on boards whose vqmmc is an RK806 PLDO (RG Vita Pro: vccio_sd_s0 =
// PLDO5, I2C1 0x2AC40000, address 0x23). The BL31 these boards ship has no
// SiP service for it, so the driver programs the PLDO itself, with a short
// polled transfer on the PMIC's I2C controller. The firmware publishes the
// PLDO only when its "SD card UHS-I" setup option is on.
//
// Windows' own rk3xi2c driver owns that controller once it starts. It is
// interrupt driven and leaves the controller enabled between transfers, so
// a transfer here waits until it looks idle, enables only the event it
// polls for, and puts CON and IEN back afterwards. The voltage switch only
// happens while the card starts up (boot, or recovery after an error), so
// collisions are rare, but they are possible: see the test notes.
//
// Registers as in rk3xi2c.h / mainline i2c-rk3x.c.
//
#define RK_I2C_CON          0x000
#define RK_I2C_CLKDIV       0x004
#define RK_I2C_MRXADDR      0x008
#define RK_I2C_MRXRADDR     0x00C
#define RK_I2C_MTXCNT       0x010
#define RK_I2C_MRXCNT       0x014
#define RK_I2C_IEN          0x018
#define RK_I2C_IPD          0x01C
#define RK_I2C_TXDATA0      0x100
#define RK_I2C_RXDATA0      0x200
#define RK_I2C_MAP_SIZE     0x1000

#define RK_I2C_CON_EN           (1UL << 0)
#define RK_I2C_CON_MOD(_m)      ((ULONG)(_m) << 1)
#define RK_I2C_CON_MOD_TX       0
#define RK_I2C_CON_MOD_REG_TX   1   // send register address, restart, read
#define RK_I2C_CON_START        (1UL << 3)
#define RK_I2C_CON_STOP         (1UL << 4)
#define RK_I2C_CON_LASTACK      (1UL << 5)
#define RK_I2C_CON_ACTACK       (1UL << 6)
#define RK_I2C_CON_TUNING_MASK  0xFF00UL

#define RK_I2C_INT_MBTF     (1UL << 2)
#define RK_I2C_INT_MBRF     (1UL << 3)
#define RK_I2C_INT_START    (1UL << 4)
#define RK_I2C_INT_STOP     (1UL << 5)
#define RK_I2C_INT_NAKRCV   (1UL << 6)
#define RK_I2C_INT_ALL      0x7FUL

#define RK_I2C_MRXADDR_VALID0   (1UL << 24)

#define RK_I2C_STEP_US          5
#define RK_I2C_IDLE_WAIT_US     20000   // rk3xi2c transfers are ~0.3 ms
#define RK_I2C_EVENT_WAIT_US    5000

#define RK806_PLDO_ON_VSEL(_n)  (0x4E + (_n) - 1)   // PLDO1..6: 0x4E..0x53
#define RK806_PLDO_SEL_1V8      0x68                // 500000 uV + 104 * 12500 uV
#define RK806_PLDO_SEL_3V3      0xE0                // 500000 uV + 224 * 12500 uV
#define RK806_PLDO_SETTLE_US    5000

//
// RkVqmmcLastError: which step failed last.
//
#define RK_VQMMC_E_MAP          1
#define RK_VQMMC_E_CLKDIV       2
#define RK_VQMMC_E_BUSY         3
#define RK_VQMMC_E_START        4
#define RK_VQMMC_E_TX           5
#define RK_VQMMC_E_RX           6
#define RK_VQMMC_E_STOP         7
#define RK_VQMMC_E_READBACK     8
#define RK_VQMMC_E_CONFIG       9

static
ULONG
RkI2cRead(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ ULONG Offset
    )
{
    return READ_REGISTER_ULONG((volatile ULONG *)(MshcExtension->RkVqmmcI2c + Offset));
}

static
VOID
RkI2cWrite(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ ULONG Offset,
    _In_ ULONG Value
    )
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(MshcExtension->RkVqmmcI2c + Offset), Value);
}

//
// Wait for any of Mask (or a NACK) in IPD. Returns the IPD bits seen, 0 on
// timeout. Like the firmware's and U-Boot's polled drivers, enable just the
// awaited events in IEN while waiting. Before rk3xi2c starts (when the card
// is first set up) nothing takes that interrupt. Once it runs, an event can
// reach its ISR, which clears IPD when idle; the wait then times out and the
// caller falls back to 3.3 V.
//
static
ULONG
RkI2cWaitEvent(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ ULONG Mask
    )
{
    ULONG Waited;
    ULONG Ipd;

    RkI2cWrite(MshcExtension, RK_I2C_IEN, Mask | RK_I2C_INT_NAKRCV);

    for (Waited = 0; Waited < RK_I2C_EVENT_WAIT_US; Waited += RK_I2C_STEP_US) {
        Ipd = RkI2cRead(MshcExtension, RK_I2C_IPD);
        if ((Ipd & (Mask | RK_I2C_INT_NAKRCV)) != 0) {
            return Ipd;
        }
        KeStallExecutionProcessor(RK_I2C_STEP_US);
    }

    return 0;
}

//
// Whether the controller is free. rk3xi2c's START and STOP phases last tens
// of microseconds (a bit time at 100 kHz plus its ISR), and while a data
// phase runs it keeps MBTF or MBRF enabled in IEN. What is left behind after
// a transfer is not a sign of activity: the firmware's I2C driver leaves
// STOP set in CON and START enabled in IEN, rk3xi2c leaves STOP enabled in
// IEN, and neither clears the byte-level IPD bits. So the controller counts
// as idle once CON and IEN have not changed for RK_I2C_IDLE_STABLE_US with
// no data phase armed. IPD is cleared before the transfer.
//
#define RK_I2C_IDLE_STABLE_US   1000

static
BOOLEAN
RkI2cWaitIdle(
    _In_ PMSHC_EXTENSION MshcExtension
    )
{
    ULONG Waited;
    ULONG Stable = 0;
    ULONG LastCon = RkI2cRead(MshcExtension, RK_I2C_CON);
    ULONG LastIen = RkI2cRead(MshcExtension, RK_I2C_IEN);

    for (Waited = 0; Waited < RK_I2C_IDLE_WAIT_US; Waited += RK_I2C_STEP_US) {
        ULONG Con;
        ULONG Ien;

        KeStallExecutionProcessor(RK_I2C_STEP_US);
        Con = RkI2cRead(MshcExtension, RK_I2C_CON);
        Ien = RkI2cRead(MshcExtension, RK_I2C_IEN);

        if (((Ien & (RK_I2C_INT_MBTF | RK_I2C_INT_MBRF)) == 0) &&
            (Con == LastCon) && (Ien == LastIen)) {
            Stable += RK_I2C_STEP_US;
            if (Stable >= RK_I2C_IDLE_STABLE_US) {
                return TRUE;
            }
        } else {
            Stable = 0;
        }

        LastCon = Con;
        LastIen = Ien;
    }

    return FALSE;
}

//
// One RK806 register access: a write of Value, or (Read) a read into *Value.
//
static
NTSTATUS
RkRk806Transfer(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ UCHAR Register,
    _In_ BOOLEAN Read,
    _Inout_ PUCHAR Value
    )
{
    PMSHC_PLATFORM_CAPABILITIES Caps = &MshcExtension->PlatformInfo->Capabilities;
    ULONG Address = Caps->VqmmcRk806I2cAddr & 0x7F;
    ULONG SavedCon;
    ULONG SavedIen;
    ULONG Con;
    ULONG Ipd;
    ULONG Error = 0;

    if (MshcExtension->RkVqmmcI2c == NULL) {
        PHYSICAL_ADDRESS Base;

        Base.QuadPart = Caps->VqmmcRk806I2cBase;
        MshcExtension->RkVqmmcI2c = (volatile UCHAR *)MmMapIoSpaceEx(
            Base,
            RK_I2C_MAP_SIZE,
            PAGE_READWRITE | PAGE_NOCACHE);
        if (MshcExtension->RkVqmmcI2c == NULL) {
            Error = RK_VQMMC_E_MAP;
            goto Fail;
        }
    }

    //
    // The firmware and rk3xi2c both program the bus clock; never run with
    // the reset value.
    //
    if (RkI2cRead(MshcExtension, RK_I2C_CLKDIV) == 0) {
        Error = RK_VQMMC_E_CLKDIV;
        goto Fail;
    }

    if (!RkI2cWaitIdle(MshcExtension)) {
        Error = RK_VQMMC_E_BUSY;
        goto Fail;
    }

    SavedCon = RkI2cRead(MshcExtension, RK_I2C_CON);
    SavedIen = RkI2cRead(MshcExtension, RK_I2C_IEN);
    RkI2cWrite(MshcExtension, RK_I2C_IEN, 0);
    RkI2cWrite(MshcExtension, RK_I2C_IPD, RK_I2C_INT_ALL);

    Con = (SavedCon & RK_I2C_CON_TUNING_MASK) | RK_I2C_CON_EN | RK_I2C_CON_ACTACK;
    if (Read) {
        Con |= RK_I2C_CON_MOD(RK_I2C_CON_MOD_REG_TX);
        RkI2cWrite(MshcExtension, RK_I2C_MRXADDR, (Address << 1) | 1 | RK_I2C_MRXADDR_VALID0);
        RkI2cWrite(MshcExtension, RK_I2C_MRXRADDR, Register | RK_I2C_MRXADDR_VALID0);
    } else {
        Con |= RK_I2C_CON_MOD(RK_I2C_CON_MOD_TX);
    }

    //
    // START.
    //
    RkI2cWrite(MshcExtension, RK_I2C_CON, Con | RK_I2C_CON_START);
    Ipd = RkI2cWaitEvent(MshcExtension, RK_I2C_INT_START);
    RkI2cWrite(MshcExtension, RK_I2C_IPD, RK_I2C_INT_START);
    RkI2cWrite(MshcExtension, RK_I2C_CON, Con);
    if ((Ipd & RK_I2C_INT_START) == 0) {
        Error = RK_VQMMC_E_START;
        goto Stop;
    }

    if (Read) {
        //
        // The controller sends the address and register from MRXADDR and
        // MRXRADDR, restarts, and reads MRXCNT bytes, NACKing the last.
        //
        RkI2cWrite(MshcExtension, RK_I2C_CON, Con | RK_I2C_CON_LASTACK);
        RkI2cWrite(MshcExtension, RK_I2C_MRXCNT, 1);
        Ipd = RkI2cWaitEvent(MshcExtension, RK_I2C_INT_MBRF);
        if ((Ipd & RK_I2C_INT_MBRF) == 0) {
            Error = RK_VQMMC_E_RX;
            goto Stop;
        }
        *Value = (UCHAR)(RkI2cRead(MshcExtension, RK_I2C_RXDATA0) & 0xFF);
    } else {
        //
        // The first byte is the address; MTXCNT counts it.
        //
        RkI2cWrite(
            MshcExtension,
            RK_I2C_TXDATA0,
            (Address << 1) | ((ULONG)Register << 8) | ((ULONG)*Value << 16));
        RkI2cWrite(MshcExtension, RK_I2C_MTXCNT, 3);
        Ipd = RkI2cWaitEvent(MshcExtension, RK_I2C_INT_MBTF);
        if ((Ipd & RK_I2C_INT_MBTF) == 0) {
            Error = RK_VQMMC_E_TX;
            goto Stop;
        }
    }

Stop:
    RkI2cWrite(MshcExtension, RK_I2C_IPD, RK_I2C_INT_ALL & ~RK_I2C_INT_STOP);
    RkI2cWrite(MshcExtension, RK_I2C_CON, (Con & ~RK_I2C_CON_LASTACK) | RK_I2C_CON_STOP);
    Ipd = RkI2cWaitEvent(MshcExtension, RK_I2C_INT_STOP);
    if (((Ipd & RK_I2C_INT_STOP) == 0) && (Error == 0)) {
        Error = RK_VQMMC_E_STOP;
    }

    //
    // Leave the controller as rk3xi2c had it: interrupts masked while the
    // pending bits are cleared, then its CON and IEN back.
    //
    RkI2cWrite(MshcExtension, RK_I2C_IEN, 0);
    RkI2cWrite(MshcExtension, RK_I2C_IPD, RK_I2C_INT_ALL);
    RkI2cWrite(MshcExtension, RK_I2C_CON, SavedCon & ~(RK_I2C_CON_START | RK_I2C_CON_STOP));
    RkI2cWrite(MshcExtension, RK_I2C_IEN, SavedIen);

    if (Error == 0) {
        return STATUS_SUCCESS;
    }

Fail:
    InterlockedIncrement(&MshcExtension->RkVqmmcErrors);
    MshcExtension->RkVqmmcLastError = Error;
    return STATUS_IO_DEVICE_ERROR;
}

//
// GPIO-switched vqmmc (RG Vita Pro TF2: vcc_sdio, GPIO0_B4). Rockchip GPIO
// v2 data registers take a write-enable mask in their upper half, so setting
// one pin never races the rk3xgpio driver. The pin's direction register is
// 8 bytes above its data register (SWPORT_DDR_L/H). States use the PLDO
// selector codes, so RkVqmmcSelector reads the same for both kinds.
//
#define RK_GPIO_DDR_OFFSET      0x08
#define RK_GPIO_MAP_SIZE        0x10
#define RK_VQMMC_GPIO_SETTLE_US 5000

static
NTSTATUS
RkVqmmcGpioMap(
    _In_ PMSHC_EXTENSION MshcExtension
    )
{
    PMSHC_PLATFORM_CAPABILITIES Caps = &MshcExtension->PlatformInfo->Capabilities;

    if (MshcExtension->RkVqmmcGpio == NULL) {
        PHYSICAL_ADDRESS Base;

        Base.QuadPart = Caps->VqmmcGpioReg;
        MshcExtension->RkVqmmcGpio = (volatile ULONG *)MmMapIoSpaceEx(
            Base,
            RK_GPIO_MAP_SIZE,
            PAGE_READWRITE | PAGE_NOCACHE);
        if (MshcExtension->RkVqmmcGpio == NULL) {
            MshcExtension->RkVqmmcLastError = RK_VQMMC_E_MAP;
            InterlockedIncrement(&MshcExtension->RkVqmmcErrors);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    //
    // The firmware makes the pin an output (ConfigureTf2); never drive one
    // it left as an input.
    //
    if ((READ_REGISTER_ULONG(MshcExtension->RkVqmmcGpio + RK_GPIO_DDR_OFFSET / sizeof(ULONG)) &
         (1UL << Caps->VqmmcGpioBit)) == 0) {
        MshcExtension->RkVqmmcLastError = RK_VQMMC_E_CONFIG;
        InterlockedIncrement(&MshcExtension->RkVqmmcErrors);
        return STATUS_INVALID_DEVICE_STATE;
    }

    return STATUS_SUCCESS;
}

static
NTSTATUS
RkVqmmcGpioRead(
    _In_ PMSHC_EXTENSION MshcExtension,
    _Out_ PUCHAR Selector
    )
{
    PMSHC_PLATFORM_CAPABILITIES Caps = &MshcExtension->PlatformInfo->Capabilities;
    NTSTATUS Status = RkVqmmcGpioMap(MshcExtension);
    ULONG Level;

    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    Level = (READ_REGISTER_ULONG(MshcExtension->RkVqmmcGpio) >> Caps->VqmmcGpioBit) & 1;
    *Selector = (Level == (Caps->VqmmcGpio3v3Level & 1)) ? RK806_PLDO_SEL_3V3 : RK806_PLDO_SEL_1V8;
    return STATUS_SUCCESS;
}

static
NTSTATUS
RkVqmmcGpioSet(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ UCHAR Selector
    )
{
    PMSHC_PLATFORM_CAPABILITIES Caps = &MshcExtension->PlatformInfo->Capabilities;
    ULONG Level3v3 = Caps->VqmmcGpio3v3Level & 1;
    ULONG Level = (Selector == RK806_PLDO_SEL_3V3) ? Level3v3 : (Level3v3 ^ 1);
    NTSTATUS Status = RkVqmmcGpioMap(MshcExtension);
    UCHAR Check = 0;

    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    WRITE_REGISTER_ULONG(
        MshcExtension->RkVqmmcGpio,
        (1UL << (Caps->VqmmcGpioBit + 16)) | (Level << Caps->VqmmcGpioBit));

    if (!NT_SUCCESS(RkVqmmcGpioRead(MshcExtension, &Check)) || (Check != Selector)) {
        MshcExtension->RkVqmmcLastError = RK_VQMMC_E_READBACK;
        InterlockedIncrement(&MshcExtension->RkVqmmcErrors);
        return STATUS_IO_DEVICE_ERROR;
    }

    MshcExtension->RkVqmmcSelector = Selector;
    InterlockedIncrement(&MshcExtension->RkVqmmcWrites);
    KeStallExecutionProcessor(RK_VQMMC_GPIO_SETTLE_US);
    return STATUS_SUCCESS;
}

//
// Set vqmmc to Selector (RK806_PLDO_SEL_1V8 or _3V3) and read it back. A
// failed PLDO write is retried once.
//
static
NTSTATUS
RkVqmmcSet(
    _In_ PMSHC_EXTENSION MshcExtension,
    _In_ UCHAR Selector
    )
{
    UCHAR Register;
    ULONG Attempt;

    if (MshcExtension->PlatformInfo->Capabilities.VqmmcGpioReg != 0) {
        return RkVqmmcGpioSet(MshcExtension, Selector);
    }

    Register = (UCHAR)RK806_PLDO_ON_VSEL(MshcExtension->PlatformInfo->Capabilities.VqmmcRk806Pldo);
    for (Attempt = 0; Attempt < 2; Attempt++) {
        UCHAR Value = Selector;
        UCHAR Check = 0;

        if (NT_SUCCESS(RkRk806Transfer(MshcExtension, Register, FALSE, &Value)) &&
            NT_SUCCESS(RkRk806Transfer(MshcExtension, Register, TRUE, &Check))) {
            if (Check == Selector) {
                MshcExtension->RkVqmmcSelector = Selector;
                InterlockedIncrement(&MshcExtension->RkVqmmcWrites);
                KeStallExecutionProcessor(RK806_PLDO_SETTLE_US);
                return STATUS_SUCCESS;
            }

            InterlockedIncrement(&MshcExtension->RkVqmmcErrors);
            MshcExtension->RkVqmmcLastError = RK_VQMMC_E_READBACK;
        }
    }

    return STATUS_IO_DEVICE_ERROR;
}

//
// vqmmc as it is now: TRUE and the selector, or FALSE if it can't be read.
//
static
BOOLEAN
RkVqmmcRead(
    _In_ PMSHC_EXTENSION MshcExtension,
    _Out_ PUCHAR Selector
    )
{
    PMSHC_PLATFORM_CAPABILITIES Caps = &MshcExtension->PlatformInfo->Capabilities;

    *Selector = 0;
    if (Caps->VqmmcGpioReg != 0) {
        return NT_SUCCESS(RkVqmmcGpioRead(MshcExtension, Selector));
    }

    return NT_SUCCESS(RkRk806Transfer(MshcExtension, (UCHAR)RK806_PLDO_ON_VSEL(Caps->VqmmcRk806Pldo), TRUE, Selector)) &&
           (*Selector != 0);
}

_Use_decl_annotations_
NTSTATUS
MshcRockchipSetSignalingVoltage(
    PMSHC_EXTENSION MshcExtension,
    SDPORT_SIGNALING_VOLTAGE Voltage
    )
{
    PMSHC_PLATFORM_CAPABILITIES Caps;
    UCHAR Selector;
    NTSTATUS Status;

    Caps = (MshcExtension->PlatformInfo != NULL) ? &MshcExtension->PlatformInfo->Capabilities : NULL;

    //
    // Without a published PLDO (setup option off, or another board), or in
    // crashdump mode (no memory manager; the card stays where the running
    // system left it): vqmmc (vccio_sd_s0) stays at 3.3 V and 1.8 V is
    // refused, and the firmware publishes "no-1-8-v" so it is never asked.
    //
    if ((Caps == NULL) || ((Caps->VqmmcRk806Pldo == 0) && (Caps->VqmmcGpioReg == 0)) || gCrashdumpMode) {
        return (Voltage == SdSignalingVoltage33) ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
    }

    if ((Caps->VqmmcGpioReg != 0) ?
            (Caps->VqmmcGpioBit > 15) :
            ((Caps->VqmmcRk806Pldo > 6) || (Caps->VqmmcRk806I2cBase == 0) || (Caps->VqmmcRk806I2cAddr == 0))) {
        MshcExtension->RkVqmmcLastError = RK_VQMMC_E_CONFIG;
        return (Voltage == SdSignalingVoltage33) ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
    }

    //
    // First use: where did the firmware leave the PLDO? It resets it to
    // 3.3 V and power-cycles the card at boot. If it is still at 1.8 V, that
    // did not happen and the card is probably still in 1.8 V signalling from
    // before the restart, so keep it there (the card then runs without UHS).
    //
    if (MshcExtension->RkVqmmcSelector == 0) {
        UCHAR Value = 0;

        if (RkVqmmcRead(MshcExtension, &Value)) {
            MshcExtension->RkVqmmcSelector = Value;
            MshcExtension->RkVqmmcStartSelector = Value;
            if (Value == RK806_PLDO_SEL_1V8) {
                MshcExtension->RkCardAt18 = TRUE;
            }
        }
    }

    if (Voltage == SdSignalingVoltage18) {
        Selector = RK806_PLDO_SEL_1V8;
    } else if (MshcExtension->RkCardAt18) {
        //
        // The card is at 1.8 V and can't be power-cycled: dropping vqmmc to
        // 3.3 V now would leave it unreadable. Stay at 1.8 V (with the
        // controller's VOLT bit to match); the card answers S18A = 0 from
        // now on, so sdport runs it at High Speed until the next boot.
        //
        ULONG UhsReg = MshcReadRegister(MshcExtension, MSHC_UHS_REG);
        MshcWriteRegister(MshcExtension, MSHC_UHS_REG, UhsReg | MSHC_UHS_REG_VOLT_REG(MshcExtension->SlotId));
        return STATUS_SUCCESS;
    } else {
        Selector = RK806_PLDO_SEL_3V3;
    }

    if (MshcExtension->RkVqmmcSelector == Selector) {
        return STATUS_SUCCESS;
    }

    Status = RkVqmmcSet(MshcExtension, Selector);
    if (!NT_SUCCESS(Status) && (Voltage == SdSignalingVoltage18)) {
        //
        // Put it back to 3.3 V, so the card is still usable at High Speed.
        //
        (VOID)RkVqmmcSet(MshcExtension, RK806_PLDO_SEL_3V3);
    }

    return Status;
}

VOID
MshcRockchipCleanup(
    _In_ PMSHC_EXTENSION MshcExtension
    )
{
    if (MshcExtension->RkCruClkSel != NULL) {
        MmUnmapIoSpace((PVOID)MshcExtension->RkCruClkSel, sizeof(ULONG));
        MshcExtension->RkCruClkSel = NULL;
    }
    if (MshcExtension->RkCruPhase != NULL) {
        MmUnmapIoSpace((PVOID)MshcExtension->RkCruPhase, 2 * sizeof(ULONG));
        MshcExtension->RkCruPhase = NULL;
    }

    if (MshcExtension->RkVqmmcI2c != NULL) {
        MmUnmapIoSpace((PVOID)MshcExtension->RkVqmmcI2c, RK_I2C_MAP_SIZE);
        MshcExtension->RkVqmmcI2c = NULL;
    }

    if (MshcExtension->RkVqmmcGpio != NULL) {
        MmUnmapIoSpace((PVOID)MshcExtension->RkVqmmcGpio, RK_GPIO_MAP_SIZE);
        MshcExtension->RkVqmmcGpio = NULL;
    }
}

NTSTATUS
MshcRockchipExecuteTuning(
    _In_ PMSHC_EXTENSION MshcExtension
    )
{
    NTSTATUS Status;
    ULONG Index;
    BOOLEAN CurrentTuneCmdOk;
    BOOLEAN PreviousTuneCmdOk;
    BOOLEAN FirstTuneCmdOk;
    ULONG RangeCount;
    LONG LongestRangeLength;
    LONG LongestRange;
    LONG MiddlePhase;

    struct {
        LONG Start;
        LONG End;
    } Ranges[NUM_PHASES / 2 + 1] = { 0 };

    CurrentTuneCmdOk = FALSE;
    PreviousTuneCmdOk = FALSE;
    FirstTuneCmdOk = FALSE;
    RangeCount = 0;
    LongestRangeLength = -1;
    LongestRange = -1;

    //
    // Try each phase and extract good ranges.
    //
    for (Index = 0; Index < NUM_PHASES;) {
        if (RANGE_INDEX_TO_PHASE(Index, NUM_PHASES) > MAX_TUNING_PHASE) {
            break;
        }

        Status = MshcRkSetPhase(
            MshcExtension,
            TRUE,
            RANGE_INDEX_TO_PHASE(Index, NUM_PHASES));

        if (!NT_SUCCESS(Status)) {
            MSHC_LOG_WARN(
                MshcExtension->LogHandle,
                MshcExtension,
                "Failed to set sample phase to %d. Status=%!STATUS!",
                RANGE_INDEX_TO_PHASE(Index, NUM_PHASES),
                Status);
        } else {
            Status = MshcSendTuningCommand(MshcExtension);
        }
        CurrentTuneCmdOk = NT_SUCCESS(Status);

        if (Index == 0) {
            FirstTuneCmdOk = CurrentTuneCmdOk;
        }

        if (CurrentTuneCmdOk) {
            if (!PreviousTuneCmdOk) {
                RangeCount++;
                Ranges[RangeCount - 1].Start = Index;
            }
            Ranges[RangeCount - 1].End = Index;
            Index++;
        } else if (Index == NUM_PHASES - 1) {
            // No extra skipping rules if we're at the end.
            Index++;
        } else {
            //
            // No need to check too close to an invalid one since testing
            // bad phases is slow. Skip a few degrees.
            //
            Index += PHASE_TO_RANGE_INDEX(BAD_PHASES_TO_SKIP, NUM_PHASES);

            // Don't skip too far.
            if (Index >= NUM_PHASES) {
                Index = NUM_PHASES - 1;
            }
        }

        PreviousTuneCmdOk = CurrentTuneCmdOk;
    }

    if (RangeCount == 0) {
        MSHC_LOG_ERROR(
            MshcExtension->LogHandle,
            MshcExtension,
            "All phases bad!");

        MshcExtension->Bus.TuningResult = MSHC_TUNING_RESULT_ALL_BAD;   // diagnostic only
        MshcExtension->Bus.TuningRanges = 0;
        MshcExtension->Bus.TuningWindow = 0;

        return STATUS_IO_DEVICE_ERROR;
    }

    //
    // No wrap-around merge: the scan stops at MAX_TUNING_PHASE, so a range
    // good at 0 and one good at 270 are not known to join, and merging them
    // counts the untested 270-360 as good.  Linux merges anyway; on D: that
    // gave 253 in a "340" window whose measured part was 83-270 (9.99.0.6
    // had seen 346-79 fail).
    //
    UNREFERENCED_PARAMETER(FirstTuneCmdOk);

    if ((Ranges[0].Start == 0) && (Ranges[0].End == NUM_PHASES - 1)) {
        MSHC_LOG_INFO(
            MshcExtension->LogHandle,
            MshcExtension,
            "All phases good - using default phase %d",
            SAMPLE_PHASE_DEFAULT);

        Status = MshcRkSetPhase(
            MshcExtension,
            TRUE,
            SAMPLE_PHASE_DEFAULT);

        if (!NT_SUCCESS(Status)) {
            MSHC_LOG_WARN(
                MshcExtension->LogHandle,
                MshcExtension,
                "Failed to set sample phase to %d. Status=%!STATUS!",
                SAMPLE_PHASE_DEFAULT,
                Status);
        }

        MshcExtension->Bus.TuningResult = MSHC_TUNING_RESULT_ALL_GOOD;  // diagnostic only
        MshcExtension->Bus.TuningPhase = SAMPLE_PHASE_DEFAULT;
        MshcExtension->Bus.TuningRanges = 1;
        MshcExtension->Bus.TuningWindow = NUM_PHASES;

        return STATUS_SUCCESS;
    }

    //
    // Find the longest range.
    //
    for (Index = 0; Index < RangeCount; Index++) {
        LONG Length = (Ranges[Index].End - Ranges[Index].Start + 1);

        if (Length < 0) {
            Length += NUM_PHASES;
        }

        if (LongestRangeLength < Length) {
            LongestRangeLength = Length;
            LongestRange = Index;
        }

        MSHC_LOG_INFO(
            MshcExtension->LogHandle,
            MshcExtension,
            "Good phase range %d-%d (Length=%d)",
            RANGE_INDEX_TO_PHASE(Ranges[Index].Start, NUM_PHASES),
            RANGE_INDEX_TO_PHASE(Ranges[Index].End, NUM_PHASES),
            Length);
    }

    MSHC_LOG_INFO(
        MshcExtension->LogHandle,
        MshcExtension,
        "Best phase range %d-%d (Length=%d)",
        RANGE_INDEX_TO_PHASE(Ranges[LongestRange].Start, NUM_PHASES),
        RANGE_INDEX_TO_PHASE(Ranges[LongestRange].End, NUM_PHASES),
        LongestRangeLength);

    // Sampling point should be in the middle of a good range.
    MiddlePhase = Ranges[LongestRange].Start + LongestRangeLength / 2;
    MiddlePhase %= NUM_PHASES;

    //
    // A wrapped range (good at 0 and at 270) is counted across the untested
    // 270-360 gap, so its middle can land there: as Linux does, take 270
    // below 315 and 0 (360) above.
    //
    if (RANGE_INDEX_TO_PHASE(MiddlePhase, NUM_PHASES) > MAX_TUNING_PHASE) {
        MiddlePhase = (RANGE_INDEX_TO_PHASE(MiddlePhase, NUM_PHASES) < 315) ?
            PHASE_TO_RANGE_INDEX(MAX_TUNING_PHASE, NUM_PHASES) : 0;
    }

    MSHC_LOG_INFO(
        MshcExtension->LogHandle,
        MshcExtension,
        "Successfully tuned phase to %d",
        RANGE_INDEX_TO_PHASE(MiddlePhase, NUM_PHASES));

    Status = MshcRkSetPhase(
        MshcExtension,
        TRUE,
        RANGE_INDEX_TO_PHASE(MiddlePhase, NUM_PHASES));

    if (!NT_SUCCESS(Status)) {
        MSHC_LOG_WARN(
            MshcExtension->LogHandle,
            MshcExtension,
            "Failed to set sample phase to %d. Status=%!STATUS!",
            RANGE_INDEX_TO_PHASE(MiddlePhase, NUM_PHASES),
            Status);
    }

    MshcExtension->Bus.TuningResult = MSHC_TUNING_RESULT_WINDOW;        // diagnostic only
    MshcExtension->Bus.TuningPhase = (ULONG)RANGE_INDEX_TO_PHASE(MiddlePhase, NUM_PHASES);
    MshcExtension->Bus.TuningRanges = RangeCount;
    MshcExtension->Bus.TuningWindow = (ULONG)LongestRangeLength;

    return STATUS_SUCCESS;
}
