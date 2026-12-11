/*
 * pwrkeyhold.h - what rk806pwrkey and the VitaPowerKeyHold service share
 *
 * The driver registers a device interface of this class on the power key.
 * The service opens it (SYSTEM and Administrators only, set by the INF) and
 * keeps one IOCTL_PK_WAIT_HOLD pending; the driver completes it when the key
 * has been held LongPressMs (default 2000 ms), and only then. The service
 * then shuts Windows down. Nothing pending (no service): the driver reports
 * the hold as HID System Sleep instead, as 1.0.0.13 did.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef RK806PWRKEY_PWRKEYHOLD_H
#define RK806PWRKEY_PWRKEYHOLD_H

/* {55f31a9c-be93-4c72-a650-ccbcb9102299} */
#define PK_HOLD_INTERFACE_INIT \
    { 0x55f31a9c, 0xbe93, 0x4c72, { 0xa6, 0x50, 0xcc, 0xbc, 0xb9, 0x10, 0x22, 0x99 } }

#define PK_HOLD_DEVICE_TYPE     0x8806u     /* unsigned: a device type of 0x8000 or more fills bit 31 */
#define IOCTL_PK_WAIT_HOLD \
    CTL_CODE(PK_HOLD_DEVICE_TYPE, 0x806, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#define PK_HOLD_EVENT_VERSION   1
#define PK_HOLD_MIN_MS          300     /* the shortest LongPressMs the driver accepts */

typedef struct _PK_HOLD_EVENT {
    unsigned long   Size;               /* sizeof(PK_HOLD_EVENT) */
    unsigned long   Version;            /* PK_HOLD_EVENT_VERSION */
    unsigned long   HeldMs;             /* how long the key had been down when it was confirmed */
    unsigned long   LongPressMs;        /* the threshold in force */
    unsigned long   Holds;              /* LongPresses so far, this driver start */
} PK_HOLD_EVENT;

#endif /* RK806PWRKEY_PWRKEYHOLD_H */
