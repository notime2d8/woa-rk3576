/*
 * rtlfw.h - Realtek Bluetooth controller identification and firmware
 * (patch + config) preparation, for UART (H5) controllers
 *
 * Ported from Linux drivers/bluetooth/btrtl.c (Copyright (C) 2015 Endless
 * Mobile, Inc., GPL-2.0-or-later): the UART rows of its IC table, the
 * "Realtech" epatch (v1) format, the project-ID check, the per-ROM-version
 * patch selection, the config file and its UART entry, and the 252-byte
 * download fragments with their index numbering. No operating-system
 * dependency; the host tests build it with clang.
 *
 * Copyright (c) 2026 RG Vita Pro Windows port contributors
 * SPDX-License-Identifier: GPL-2.0-only
 */

#pragma once

#include "rtktypes.h"

#define RTL_ROM_LMP_8723B   0x8723
#define RTL_ROM_LMP_8821A   0x8821
#define RTL_ROM_LMP_8761A   0x8761
#define RTL_ROM_LMP_8822B   0x8822
#define RTL_ROM_LMP_8852A   0x8852
#define RTL_ROM_LMP_8703B   0x8703

#define RTL_CONFIG_MAGIC    0x8723AB55u
#define RTL_FRAG_LEN        252

#define RTL_OP_DOWNLOAD     0xFC20
#define RTL_OP_SET_BAUD     0xFC17
#define RTL_OP_READ_REG16   0xFC61
#define RTL_OP_DROP_FW      0xFC66
#define RTL_OP_READ_ROMVER  0xFC6D
#define RTL_OP_MSFT         0xFCF0

/* 0xFC61 parameters, btrtl.c RTL_CHIP_SUBVER, RTL_CHIP_REV, RTL_SEC_PROJ. */
extern const u8 RtlCmdChipSubver[5];
extern const u8 RtlCmdChipRev[5];
extern const u8 RtlCmdSecProj[5];

typedef struct _RTL_IC {
    u16         LmpSubver;
    u16         HciRev;
    u8          HciVer;         /* 0: any */
    BOOL8       ConfigNeeded;
    BOOL8       HasRomVersion;
    BOOL8       HasMsftExt;
    const char *Name;           /* hw_info in btrtl.c */
    const char *FwName;         /* linux-firmware style names, without .bin */
    const char *CfgName;
} RTL_IC;

/* Which UART controller this is (btrtl_match_ic for HCI_UART); NULL if none.
 * The 8703B/8723CS rows, which also need a chip-type read, are left out. */
const RTL_IC *RtlMatchUartIc(u16 LmpSubver, u16 HciRev, u8 HciVer);

/* Result codes, negative on failure. */
#define RTL_OK               0
#define RTL_E_SHORT         -1  /* file too small for what it claims */
#define RTL_E_SIGNATURE     -2  /* not "Realtech" (v1) */
#define RTL_E_V2            -3  /* "RTBTCore" (v2): not supported here */
#define RTL_E_EXTENSION     -4  /* extension signature 51 04 FD 77 missing */
#define RTL_E_NO_PROJECT    -5  /* no project-ID instruction */
#define RTL_E_PROJECT       -6  /* project ID unknown or for another chip */
#define RTL_E_NO_PATCH      -7  /* no patch for this ROM version */
#define RTL_E_PATCH_RANGE   -8  /* patch length/offset outside the file */
#define RTL_E_BUFFER        -9  /* output buffer too small */
#define RTL_E_CONFIG_MAGIC  -10
#define RTL_E_CONFIG_SHORT  -11
#define RTL_E_NO_UART_ENTRY -12

typedef struct _RTL_PATCH_INFO {
    u32     FwVersion;
    u16     NumPatches;
    int     ProjectId;
    u16     ProjectLmpSubver;   /* the chip family the project ID names */
    u32     PatchOffset;
    u16     PatchLength;
    u16     ChipId;             /* = ROM version + 1 */
} RTL_PATCH_INFO;

/* Finds the patch for RomVersion in a v1 epatch and checks that the file is
 * for LmpSubver. */
int  RtlSelectPatch(const u8 *Fw, u32 FwLen, u16 LmpSubver, u8 RomVersion, RTL_PATCH_INFO *Info);

/* Builds what is downloaded: the patch with its last four bytes replaced by
 * the epatch's firmware version, then the config file (if any). Returns the
 * length, or a negative RTL_E_*. */
int  RtlBuildDownload(const u8 *Fw, u32 FwLen, const u8 *Cfg, u32 CfgLen, u16 LmpSubver,
                      u8 RomVersion, u8 *Out, u32 OutMax, RTL_PATCH_INFO *Info);

typedef struct _RTL_UART_CONFIG {
    u32     DeviceBaud;         /* the controller's own encoding, for 0xFC17 */
    u32     HostBaud;           /* bits per second for our UART */
    BOOL8   FlowControl;
} RTL_UART_CONFIG;

/* Reads the UART entry (offset 0x000C) of a config file. */
int  RtlParseConfig(const u8 *Cfg, u32 CfgLen, RTL_UART_CONFIG *Uart);
u32  RtlConvertBaud(u32 DeviceBaud);

/* Fragments of a download of Length bytes, as rtl_download_firmware sends
 * them: Length / 252 + 1 of them (the last may be empty), index counting
 * 0..0x7F then wrapping to 1, the last one or'ed with 0x80. */
u32  RtlFragmentCount(u32 Length);
void RtlFragment(u32 Length, u32 Fragment, u8 *Index, u32 *Offset, u32 *FragLength);

const char *RtlErrorName(int Code);
