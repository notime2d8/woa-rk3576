/*
 * rtkboot.c - Realtek UART controller bring-up; see rtkboot.h
 *
 * Copyright (c) 2026 RG Vita Pro Windows port contributors
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "rtkboot.h"

static void
Zero(void *P, u32 N)
{
    u8 *b = (u8 *)P;
    u32 i;

    for (i = 0; i < N; i++) {
        b[i] = 0;
    }
}

static void
Step(const RTK_BOOT_OPS *Ops, const char *S)
{
    if (Ops->Step != NULL) {
        Ops->Step(Ops->Context, S);
    }
}

/* A command whose first return parameter is a status that must be 0. */
static int
Cmd(const RTK_BOOT_OPS *Ops, RTK_BOOT_INFO *Info, u16 Opcode, const u8 *P, u8 Len,
    u8 *Reply, u32 ReplyMax, u32 *ReplyLength)
{
    u8 local[16];
    u32 n = 0;
    int r;

    if (Reply == NULL) {
        Reply = local;
        ReplyMax = sizeof(local);
    }
    r = Ops->Command(Ops->Context, Opcode, P, Len, Reply, ReplyMax, &n);
    if (r == 0 && (n < 1 || Reply[0] != 0)) {
        r = -1000 - (n >= 1 ? Reply[0] : 0xFF);   /* HCI status, encoded */
    }
    if (r != 0) {
        Info->CommandError = r;
        Info->FailedOpcode = Opcode;
    }
    if (ReplyLength != NULL) {
        *ReplyLength = n;
    }
    return r;
}

static int
ReadVersion(const RTK_BOOT_OPS *Ops, RTK_BOOT_INFO *Info, u16 *HciRev, u16 *LmpSubver, BOOL8 Full)
{
    u8 r[16];
    u32 n = 0;

    /* status hci_ver hci_rev(2) lmp_ver manufacturer(2) lmp_subver(2) */
    if (Cmd(Ops, Info, HCI_OP_READ_LOCAL_VERSION, NULL, 0, r, sizeof(r), &n) != 0) {
        return -1;
    }
    if (n != 9) {
        Info->CommandError = -2;
        Info->FailedOpcode = HCI_OP_READ_LOCAL_VERSION;
        return -1;
    }
    *HciRev = RtkGet16(r + 2);
    *LmpSubver = RtkGet16(r + 7);
    if (Full) {
        Info->HciVersion = r[1];
        Info->LmpVersion = r[4];
        Info->Manufacturer = RtkGet16(r + 5);
    }
    return 0;
}

static RTK_BOOT_RESULT_CODE
RomOnly(RTK_BOOT_INFO *Info, RTK_BOOT_REASON Reason)
{
    Info->Result = RTK_BOOT_ROM_ONLY;
    Info->Reason = Reason;
    return Info->Result;
}

static RTK_BOOT_RESULT_CODE
Failed(RTK_BOOT_INFO *Info, RTK_BOOT_REASON Reason)
{
    Info->Result = RTK_BOOT_FAILED;
    Info->Reason = Reason;
    return Info->Result;
}

RTK_BOOT_RESULT_CODE
RtkBoot(const RTK_BOOT_OPS *Ops, const u8 *Fw, u32 FwLen, const u8 *Cfg, u32 CfgLen,
        u8 *Download, u32 DownloadMax, RTK_BOOT_INFO *Info)
{
    u8 r[16];
    u32 n = 0, i;
    int len;
    BOOL8 useCfg;

    Zero(Info, sizeof(*Info));
    Info->Baud = 115200;

    for (;;) {
        /* btrtl_initialize: RTL_CHIP_SUBVER first. Linux gives up if it
         * fails; here it is only recorded, Read Local Version decides. */
        Step(Ops, "chip subversion");
        if (Cmd(Ops, Info, RTL_OP_READ_REG16, RtlCmdChipSubver, sizeof(RtlCmdChipSubver), r, sizeof(r), &n) == 0 &&
            n == 3) {
            Info->HaveChipSubver = TRUE;
            Info->ChipSubver = RtkGet16(r + 1);
        }

        Step(Ops, "read local version");
        if (ReadVersion(Ops, Info, &Info->HciRevision, &Info->LmpSubversion, TRUE) != 0) {
            return Failed(Info, RTK_REASON_VERSION);
        }
        Info->Ic = RtlMatchUartIc(Info->LmpSubversion, Info->HciRevision, Info->HciVersion);
        if (Info->Ic != NULL || Info->DroppedFirmware) {
            break;
        }
        /* Unknown: maybe a patch is already running. btrtl asks the
         * controller to drop it (0xFC66), waits 200 ms and looks again. */
        Step(Ops, "drop firmware");
        Info->DroppedFirmware = TRUE;
        if (Ops->Send != NULL) {
            (void)Ops->Send(Ops->Context, RTL_OP_DROP_FW, NULL, 0);
        }
        Ops->Delay(Ops->Context, 200);
    }
    if (Info->Ic == NULL) {
        return RomOnly(Info, RTK_REASON_UNKNOWN_IC);
    }

    if (Info->Ic->HasRomVersion) {
        Step(Ops, "read ROM version");
        if (Cmd(Ops, Info, RTL_OP_READ_ROMVER, NULL, 0, r, sizeof(r), &n) != 0 || n != 2) {
            return Failed(Info, RTK_REASON_ROMVER);
        }
        Info->HaveRomVersion = TRUE;
        Info->RomVersion = r[1];
    }

    Step(Ops, "read key id");
    if (Cmd(Ops, Info, RTL_OP_READ_REG16, RtlCmdSecProj, sizeof(RtlCmdSecProj), r, sizeof(r), &n) == 0 &&
        n == 3) {
        Info->HaveKeyId = TRUE;
        Info->KeyId = r[1];
    }

    if (Fw == NULL || FwLen == 0) {
        return RomOnly(Info, RTK_REASON_NO_FIRMWARE);
    }
    /* btrtl loads the config only when the chip has no key ID. */
    useCfg = (BOOL8)(Info->Ic->CfgName != NULL && Info->KeyId == 0 && Cfg != NULL && CfgLen != 0);
    if (Info->Ic->ConfigNeeded && Info->KeyId == 0 && !useCfg) {
        return RomOnly(Info, RTK_REASON_NO_CONFIG);
    }

    /* h5_btrtl_setup: the UART settings come from the config. */
    if (!useCfg) {
        return RomOnly(Info, RTK_REASON_NO_CONFIG);
    }
    Info->FwError = RtlParseConfig(Cfg, CfgLen, &Info->Uart);
    if (Info->FwError != RTL_OK) {
        return RomOnly(Info, RTK_REASON_BAD_CONFIG);
    }
    len = RtlBuildDownload(Fw, FwLen, Cfg, CfgLen, Info->Ic->LmpSubver, Info->RomVersion,
                           Download, DownloadMax, &Info->Patch);
    if (len < 0) {
        Info->FwError = len;
        return RomOnly(Info, RTK_REASON_BAD_FIRMWARE);
    }
    Info->DownloadLength = (u32)len;
    Info->Fragments = RtlFragmentCount((u32)len);

    /* Speed first, then the download at the new speed, as Linux does. */
    Step(Ops, "set baud");
    {
        u8 p[4];
        p[0] = (u8)Info->Uart.DeviceBaud;
        p[1] = (u8)(Info->Uart.DeviceBaud >> 8);
        p[2] = (u8)(Info->Uart.DeviceBaud >> 16);
        p[3] = (u8)(Info->Uart.DeviceBaud >> 24);
        int rc = Cmd(Ops, Info, RTL_OP_SET_BAUD, p, 4, NULL, 0, NULL);
        if (rc <= -1000) {
            return RomOnly(Info, RTK_REASON_BAUD);  /* refused: still at 115200 */
        }
        Ops->Delay(Ops->Context, 15);
        if (Ops->SetHostBaud(Ops->Context, Info->Uart.HostBaud, Info->Uart.FlowControl) != 0) {
            return Failed(Info, RTK_REASON_BAUD);
        }
        Info->Baud = Info->Uart.HostBaud;
        if (rc != 0) {
            /* No answer. If only the answer was lost, the controller has
             * switched and resends it at the new speed, where it now
             * answers; otherwise give up (the driver power-cycles it). */
            u16 rev, sub;
            Step(Ops, "probe new baud");
            if (ReadVersion(Ops, Info, &rev, &sub, FALSE) != 0) {
                (void)Ops->SetHostBaud(Ops->Context, 115200, FALSE);
                Info->Baud = 115200;
                return Failed(Info, RTK_REASON_BAUD);
            }
            Info->BaudReplyLost = TRUE;
        }
    }

    Step(Ops, "download");
    for (i = 0; i < Info->Fragments; i++) {
        u8 cmd[1 + RTL_FRAG_LEN];
        u8 index;
        u32 off, flen;

        RtlFragment((u32)len, i, &index, &off, &flen);
        cmd[0] = index;
        if (flen != 0) {
            RTK_MEMCPY(cmd + 1, Download + off, flen);
        }
        /* rtl_download_firmware: reply is status, index (2 bytes). */
        if (Cmd(Ops, Info, RTL_OP_DOWNLOAD, cmd, (u8)(flen + 1), r, sizeof(r), &n) != 0 || n != 2) {
            if (Info->CommandError == 0) {
                Info->CommandError = -2;
                Info->FailedOpcode = RTL_OP_DOWNLOAD;
            }
            return Failed(Info, RTK_REASON_DOWNLOAD);
        }
        Info->FragmentsSent++;
    }

    Step(Ops, "read patched version");
    if (ReadVersion(Ops, Info, &Info->PatchedHciRevision, &Info->PatchedLmpSubversion, FALSE) != 0) {
        return Failed(Info, RTK_REASON_VERSION);
    }
    Info->PatchedVersionValid = TRUE;
    /* "Give the device some time before the hci-core sends it a reset." */
    Ops->Delay(Ops->Context, 15);

    Step(Ops, "reset");
    if (Cmd(Ops, Info, HCI_OP_RESET, NULL, 0, NULL, 0, NULL) != 0) {
        return Failed(Info, RTK_REASON_RESET);
    }

    Step(Ops, "read BD_ADDR");
    if (Cmd(Ops, Info, HCI_OP_READ_BD_ADDR, NULL, 0, r, sizeof(r), &n) == 0 && n == 7) {
        RTK_MEMCPY(Info->BdAddr, r + 1, 6);
        Info->BdAddrValid = TRUE;
    }
    Info->Result = RTK_BOOT_OK;
    Info->Reason = RTK_REASON_NONE;
    Info->CommandError = 0;
    Info->FailedOpcode = 0;
    return RTK_BOOT_OK;
}

const char *
RtkReasonName(RTK_BOOT_REASON Reason)
{
    switch (Reason) {
    case RTK_REASON_NONE:         return "none";
    case RTK_REASON_UNKNOWN_IC:   return "controller not in the Realtek UART table";
    case RTK_REASON_NO_FIRMWARE:  return "patch file missing";
    case RTK_REASON_NO_CONFIG:    return "config file missing";
    case RTK_REASON_BAD_FIRMWARE: return "patch file does not fit this controller";
    case RTK_REASON_BAD_CONFIG:   return "config file has no usable UART entry";
    case RTK_REASON_BAUD:         return "speed change refused";
    case RTK_REASON_DOWNLOAD:     return "download fragment failed";
    case RTK_REASON_VERSION:      return "Read Local Version failed";
    case RTK_REASON_ROMVER:       return "Read ROM version failed";
    case RTK_REASON_RESET:        return "HCI_Reset after download failed";
    default:                      return "unknown";
    }
}
