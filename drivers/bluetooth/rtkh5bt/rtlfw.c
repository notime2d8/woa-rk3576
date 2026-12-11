/*
 * rtlfw.c - Realtek UART Bluetooth identification and firmware preparation;
 * see rtlfw.h. Ported from Linux drivers/bluetooth/btrtl.c
 * (GPL-2.0-or-later).
 *
 * Copyright (c) 2026 RG Vita Pro Windows port contributors
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "rtlfw.h"

const u8 RtlCmdChipSubver[5] = { 0x10, 0x38, 0x04, 0x28, 0x80 };
const u8 RtlCmdChipRev[5]    = { 0x10, 0x3A, 0x04, 0x28, 0x80 };
const u8 RtlCmdSecProj[5]    = { 0x10, 0xA4, 0xAD, 0x00, 0xB0 };

/* The HCI_UART rows of btrtl.c's ic_id_table (Linux 7.4-rc), in its order. */
static const RTL_IC RtlUartIcs[] = {
    { RTL_ROM_LMP_8723B, 0x000b, 0x06, TRUE,  TRUE, FALSE, "rtl8723bs", "rtl8723bs_fw", "rtl8723bs_config" },
    { RTL_ROM_LMP_8723B, 0x000d, 0x08, TRUE,  TRUE, FALSE, "rtl8723ds", "rtl8723ds_fw", "rtl8723ds_config" },
    { RTL_ROM_LMP_8821A, 0x000c, 0x08, TRUE,  TRUE, TRUE,  "rtl8821cs", "rtl8821cs_fw", "rtl8821cs_config" },
    { RTL_ROM_LMP_8761A, 0x000b, 0x0a, FALSE, TRUE, TRUE,  "rtl8761btv", "rtl8761b_fw", "rtl8761b_config" },
    { RTL_ROM_LMP_8822B, 0x000c, 0x08, TRUE,  TRUE, TRUE,  "rtl8822cs", "rtl8822cs_fw", "rtl8822cs_config" },
    { RTL_ROM_LMP_8822B, 0x000c, 0x0a, TRUE,  TRUE, TRUE,  "rtl8822cs", "rtl8822cs_fw", "rtl8822cs_config" },
    { RTL_ROM_LMP_8852A, 0x000b, 0x0b, TRUE,  TRUE, TRUE,  "rtl8852bs", "rtl8852bs_fw", "rtl8852bs_config" },
};

/* btrtl.c rtlbt_parse_firmware: project_id_to_lmp_subver. */
static const struct { u16 LmpSubver; u8 Id; } RtlProjects[] = {
    { 0x1200, 0 },              /* 8723A */
    { RTL_ROM_LMP_8723B, 1 },
    { RTL_ROM_LMP_8821A, 2 },
    { RTL_ROM_LMP_8761A, 3 },
    { RTL_ROM_LMP_8703B, 7 },
    { RTL_ROM_LMP_8822B, 8 },
    { RTL_ROM_LMP_8723B, 9 },   /* 8723D */
    { RTL_ROM_LMP_8821A, 10 },  /* 8821C */
    { RTL_ROM_LMP_8822B, 13 },  /* 8822C */
    { RTL_ROM_LMP_8761A, 14 },  /* 8761B */
    { RTL_ROM_LMP_8852A, 18 },  /* 8852A */
    { RTL_ROM_LMP_8852A, 20 },  /* 8852B */
    { RTL_ROM_LMP_8852A, 25 },  /* 8852C */
    { 0x8851, 36 },             /* 8851B */
    { 0x8922, 44 },             /* 8922A */
    { RTL_ROM_LMP_8852A, 47 },  /* 8852BT */
    { RTL_ROM_LMP_8761A, 51 },  /* 8761C */
};

const RTL_IC *
RtlMatchUartIc(u16 LmpSubver, u16 HciRev, u8 HciVer)
{
    u32 i;

    for (i = 0; i < sizeof(RtlUartIcs) / sizeof(RtlUartIcs[0]); i++) {
        const RTL_IC *ic = &RtlUartIcs[i];
        if (ic->LmpSubver != LmpSubver || ic->HciRev != HciRev) {
            continue;
        }
        if (ic->HciVer != 0 && ic->HciVer != HciVer) {
            continue;
        }
        return ic;
    }
    return NULL;
}

#define EPATCH_HDR      14      /* signature[8], fw_version, num_patches */

int
RtlSelectPatch(const u8 *Fw, u32 FwLen, u16 LmpSubver, u8 RomVersion, RTL_PATCH_INFO *Info)
{
    static const u8 v1sig[8] = { 'R', 'e', 'a', 'l', 't', 'e', 'c', 'h' };
    static const u8 v2sig[8] = { 'R', 'T', 'B', 'T', 'C', 'o', 'r', 'e' };
    static const u8 extsig[4] = { 0x51, 0x04, 0xFD, 0x77 };
    const u8 *p;
    u32 minSize = EPATCH_HDR + 4 + 3, i;
    int projectId = -1;

    for (i = 0; i < sizeof(*Info); i++) {
        ((u8 *)Info)[i] = 0;
    }
    Info->ProjectId = -1;
    if (FwLen <= 8) {
        return RTL_E_SHORT;
    }
    if (RTK_MEMCMP(Fw, v1sig, 8)) {
        return RTK_MEMCMP(Fw, v2sig, 8) ? RTL_E_SIGNATURE : RTL_E_V2;
    }
    if (FwLen < minSize) {
        return RTL_E_SHORT;
    }
    if (RTK_MEMCMP(Fw + FwLen - 4, extsig, 4)) {
        return RTL_E_EXTENSION;
    }

    /* Instructions run backwards from the extension signature: opcode,
     * length, data; opcode 0 with length 1 is the project ID, 0xFF ends. */
    p = Fw + FwLen - 4;
    while (p >= Fw + EPATCH_HDR + 3) {
        u8 opcode = *--p;
        u8 length = *--p;
        u8 data = *--p;
        if (opcode == 0xFF) {
            break;
        }
        if (length == 0) {
            return RTL_E_NO_PROJECT;
        }
        if (opcode == 0 && length == 1) {
            projectId = data;
            break;
        }
        if ((u32)(p - Fw) < length) {
            break;
        }
        p -= length;
    }
    if (projectId < 0) {
        return RTL_E_NO_PROJECT;
    }
    Info->ProjectId = projectId;
    for (i = 0; i < sizeof(RtlProjects) / sizeof(RtlProjects[0]); i++) {
        if (RtlProjects[i].Id == projectId) {
            break;
        }
    }
    if (i == sizeof(RtlProjects) / sizeof(RtlProjects[0])) {
        return RTL_E_PROJECT;
    }
    Info->ProjectLmpSubver = RtlProjects[i].LmpSubver;
    if (RtlProjects[i].LmpSubver != LmpSubver) {
        return RTL_E_PROJECT;
    }

    Info->FwVersion = RtkGet32(Fw + 8);
    Info->NumPatches = RtkGet16(Fw + 12);
    minSize += 8u * Info->NumPatches;
    if (FwLen < minSize) {
        return RTL_E_SHORT;
    }
    /* ChipID[n], PatchLength[n] (16 bit), PatchOffset[n] (32 bit). */
    for (i = 0; i < Info->NumPatches; i++) {
        u16 chip = RtkGet16(Fw + EPATCH_HDR + 2 * i);
        if (chip == (u16)(RomVersion + 1)) {
            Info->ChipId = chip;
            Info->PatchLength = RtkGet16(Fw + EPATCH_HDR + 2u * Info->NumPatches + 2 * i);
            Info->PatchOffset = RtkGet32(Fw + EPATCH_HDR + 4u * Info->NumPatches + 4 * i);
            break;
        }
    }
    if (Info->PatchOffset == 0) {
        return RTL_E_NO_PATCH;
    }
    if (Info->PatchLength < 4 || Info->PatchOffset > FwLen ||
        Info->PatchLength > FwLen - Info->PatchOffset) {
        return RTL_E_PATCH_RANGE;
    }
    return RTL_OK;
}

int
RtlBuildDownload(const u8 *Fw, u32 FwLen, const u8 *Cfg, u32 CfgLen, u16 LmpSubver,
                 u8 RomVersion, u8 *Out, u32 OutMax, RTL_PATCH_INFO *Info)
{
    int r = RtlSelectPatch(Fw, FwLen, LmpSubver, RomVersion, Info);
    u32 n;

    if (r != RTL_OK) {
        return r;
    }
    n = Info->PatchLength + (Cfg != NULL ? CfgLen : 0);
    if (n > OutMax || n > 0x7FFFFFFF) {
        return RTL_E_BUFFER;
    }
    RTK_MEMCPY(Out, Fw + Info->PatchOffset, Info->PatchLength - 4u);
    RTK_MEMCPY(Out + Info->PatchLength - 4, Fw + 8, 4);   /* epatch fw_version */
    if (Cfg != NULL && CfgLen != 0) {
        RTK_MEMCPY(Out + Info->PatchLength, Cfg, CfgLen);
    }
    return (int)n;
}

u32
RtlConvertBaud(u32 DeviceBaud)
{
    switch (DeviceBaud) {
    case 0x0252A00A: return 230400;
    case 0x05F75004: return 921600;
    case 0x00005004: return 1000000;
    case 0x04928002:
    case 0x01128002: return 1500000;
    case 0x00005002: return 2000000;
    case 0x0000B001: return 2500000;
    case 0x04928001: return 3000000;
    case 0x052A6001: return 3500000;
    case 0x00005001: return 4000000;
    case 0x0252C014:
    default:         return 115200;
    }
}

int
RtlParseConfig(const u8 *Cfg, u32 CfgLen, RTL_UART_CONFIG *Uart)
{
    u32 total, i;
    BOOL8 found = FALSE;

    Uart->DeviceBaud = 0;
    Uart->HostBaud = 0;
    Uart->FlowControl = FALSE;
    if (CfgLen <= 6) {
        return RTL_E_CONFIG_SHORT;
    }
    if (RtkGet32(Cfg) != RTL_CONFIG_MAGIC) {
        return RTL_E_CONFIG_MAGIC;
    }
    total = CfgLen - 6;
    if (total < RtkGet16(Cfg + 4)) {
        return RTL_E_CONFIG_SHORT;
    }
    /* Entries: offset (16 bit), length, data. Bounded by the file, as
     * btrtl_get_uart_settings is by total_data_len. */
    for (i = 0; i + 3 <= total; ) {
        const u8 *e = Cfg + 6 + i;
        u16 offset = RtkGet16(e);
        u8 len = e[2];
        if (i + 3 + len > total) {
            return RTL_E_CONFIG_SHORT;
        }
        if (offset == 0x000C) {
            if (len < 4) {
                return RTL_E_CONFIG_SHORT;
            }
            Uart->DeviceBaud = RtkGet32(e + 3);
            Uart->HostBaud = RtlConvertBaud(Uart->DeviceBaud);
            Uart->FlowControl = (BOOL8)(len >= 13 && (e[3 + 12] & 0x04) != 0);
            found = TRUE;
        }
        i += 3u + len;
    }
    return found ? RTL_OK : RTL_E_NO_UART_ENTRY;
}

u32
RtlFragmentCount(u32 Length)
{
    return Length / RTL_FRAG_LEN + 1;
}

void
RtlFragment(u32 Length, u32 Fragment, u8 *Index, u32 *Offset, u32 *FragLength)
{
    u32 count = RtlFragmentCount(Length);
    u8 index;

    /* index = j++, j back to 1 after 0x7F. */
    if (Fragment <= 0x7F) {
        index = (u8)Fragment;
    } else {
        index = (u8)(((Fragment - 0x80) % 0x7F) + 1);
    }
    *Offset = Fragment * RTL_FRAG_LEN;
    *FragLength = RTL_FRAG_LEN;
    if (Fragment == count - 1) {
        index |= 0x80;
        *FragLength = Length % RTL_FRAG_LEN;
    }
    *Index = index;
}

const char *
RtlErrorName(int Code)
{
    switch (Code) {
    case RTL_OK:              return "ok";
    case RTL_E_SHORT:         return "file too short";
    case RTL_E_SIGNATURE:     return "not a Realtech epatch";
    case RTL_E_V2:            return "RTBTCore (v2) epatch not supported";
    case RTL_E_EXTENSION:     return "extension signature missing";
    case RTL_E_NO_PROJECT:    return "no project ID";
    case RTL_E_PROJECT:       return "project ID is for another chip";
    case RTL_E_NO_PATCH:      return "no patch for this ROM version";
    case RTL_E_PATCH_RANGE:   return "patch outside the file";
    case RTL_E_BUFFER:        return "buffer too small";
    case RTL_E_CONFIG_MAGIC:  return "config magic wrong";
    case RTL_E_CONFIG_SHORT:  return "config too short";
    case RTL_E_NO_UART_ENTRY: return "config has no UART entry";
    default:                  return "unknown";
    }
}
