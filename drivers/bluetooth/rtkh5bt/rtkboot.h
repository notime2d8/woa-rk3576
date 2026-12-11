/*
 * rtkboot.h - the Realtek UART controller bring-up that runs once the H5
 * link is up: identify, read the ROM version, switch speed, download patch
 * and config, check, reset. The order and the commands are those of Linux
 * hci_h5.c h5_btrtl_setup() with btrtl_initialize() and
 * btrtl_download_firmware(); the HCI core's reset that follows on Linux is
 * done here too. No operating-system dependency: the driver supplies the
 * operations, the host tests supply a simulated controller.
 *
 * Copyright (c) 2026 RG Vita Pro Windows port contributors
 * SPDX-License-Identifier: GPL-2.0-only
 */

#pragma once

#include "rtlfw.h"

#define HCI_OP_RESET                0x0C03
#define HCI_OP_READ_LOCAL_VERSION   0x1001
#define HCI_OP_READ_BD_ADDR         0x1009

typedef struct _RTK_BOOT_OPS {
    void *Context;
    /* One HCI command, waited for. Reply gets the Command Complete return
     * parameters (status first) or the Command Status status byte. Returns
     * 0, or negative on timeout or transport failure. */
    int  (*Command)(void *Context, u16 Opcode, const u8 *Params, u8 Length,
                    u8 *Reply, u32 ReplyMax, u32 *ReplyLength);
    /* One HCI command, not waited for (0xFC66). */
    int  (*Send)(void *Context, u16 Opcode, const u8 *Params, u8 Length);
    void (*Delay)(void *Context, u32 Milliseconds);
    /* Host UART to this speed; flow control on or off. */
    int  (*SetHostBaud)(void *Context, u32 Baud, BOOL8 FlowControl);
    /* Progress, for the registry and the debugger. */
    void (*Step)(void *Context, const char *Step);
} RTK_BOOT_OPS;

typedef enum _RTK_BOOT_RESULT_CODE {
    RTK_BOOT_OK = 0,            /* patched, at the operating speed */
    RTK_BOOT_ROM_ONLY,          /* left on ROM firmware at 115200 (see Reason) */
    RTK_BOOT_FAILED,            /* the controller stopped answering */
} RTK_BOOT_RESULT_CODE;

typedef enum _RTK_BOOT_REASON {
    RTK_REASON_NONE = 0,
    RTK_REASON_UNKNOWN_IC,      /* not in the UART table: no download (as btrtl) */
    RTK_REASON_NO_FIRMWARE,     /* patch file missing */
    RTK_REASON_NO_CONFIG,       /* config file missing but needed */
    RTK_REASON_BAD_FIRMWARE,    /* RtlBuildDownload failed, see FwError */
    RTK_REASON_BAD_CONFIG,      /* RtlParseConfig failed, see FwError */
    RTK_REASON_BAUD,            /* 0xFC17 refused */
    RTK_REASON_DOWNLOAD,        /* a 0xFC20 fragment failed */
    RTK_REASON_VERSION,         /* Read Local Version failed */
    RTK_REASON_ROMVER,          /* 0xFC6D failed */
    RTK_REASON_RESET,           /* HCI_Reset after the download failed */
} RTK_BOOT_REASON;

typedef struct _RTK_BOOT_INFO {
    RTK_BOOT_RESULT_CODE Result;
    RTK_BOOT_REASON Reason;
    int     FwError;            /* RTL_E_* */
    int     CommandError;       /* last failing Command() return */
    u16     FailedOpcode;

    BOOL8   HaveChipSubver;
    u16     ChipSubver;         /* 0xFC61 RTL_CHIP_SUBVER */
    u8      HciVersion;
    u16     HciRevision;
    u8      LmpVersion;
    u16     Manufacturer;
    u16     LmpSubversion;
    BOOL8   DroppedFirmware;    /* 0xFC66 was sent */
    const RTL_IC *Ic;
    BOOL8   HaveRomVersion;
    u8      RomVersion;
    BOOL8   HaveKeyId;
    u8      KeyId;              /* 0xFC61 RTL_SEC_PROJ */
    RTL_PATCH_INFO Patch;
    RTL_UART_CONFIG Uart;
    u32     DownloadLength;     /* patch + config bytes */
    u32     Fragments;
    u32     FragmentsSent;
    BOOL8   PatchedVersionValid;
    u16     PatchedHciRevision;
    u16     PatchedLmpSubversion;
    BOOL8   BdAddrValid;
    u8      BdAddr[6];          /* HCI byte order */
    u32     Baud;               /* host speed at the end */
    BOOL8   BaudReplyLost;      /* 0xFC17 went unanswered but the new speed worked */
} RTK_BOOT_INFO;

/* Runs the bring-up on an active H5 link at 115200 baud. Fw and Cfg may be
 * NULL (files missing). Download is a scratch buffer of at least
 * FwLen + CfgLen bytes. */
RTK_BOOT_RESULT_CODE RtkBoot(const RTK_BOOT_OPS *Ops, const u8 *Fw, u32 FwLen,
                             const u8 *Cfg, u32 CfgLen, u8 *Download, u32 DownloadMax,
                             RTK_BOOT_INFO *Info);

const char *RtkReasonName(RTK_BOOT_REASON Reason);
