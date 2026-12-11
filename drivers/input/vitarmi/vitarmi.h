/*
 * vitarmi.h - Synaptics RMI4 touch controller as a HID touch screen (VHF)
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#pragma once

#include <ntddk.h>
#include <wdf.h>
#define RESHUB_USE_HELPER_ROUTINES
#include <reshub.h>
#include <spb.h>
#include <vhf.h>

#include "rmi.h"
#include "../../include/VitaDisplayGate.h"

#define VITA_MAX_POINTS RMI_MAX_CONTACTS
#define VITA_LOGICAL_MAX_X RMI_REPORT_MAX_X
#define VITA_LOGICAL_MAX_Y RMI_REPORT_MAX_Y

/* 5.5-inch 16:9 active area, in HID units of 0.1 mm. */
#define VITA_PHYSICAL_MAX_X 685
#define VITA_PHYSICAL_MAX_Y 1218
#define VITA_REPORT_ID_TOUCH 1
#define VITA_REPORT_ID_MAX_COUNT 2
#define VITA_POLL_MS 10
/* With no finger down for VITA_IDLE_AFTER_POLLS polls, poll this slowly. */
#define VITA_IDLE_POLL_MS 30
#define VITA_IDLE_AFTER_POLLS 100U
/* Failed reads in a row before the controller is looked for again: sooner
 * when it answers but reports that it has lost its configuration. */
#define VITA_REDISCOVER_AFTER_STATUS 5U
#define VITA_REDISCOVER_AFTER_BUS 50U
/* With the attention interrupt working, the timer only catches a missed
 * edge: quickly while a finger is down, rarely otherwise. */
#define VITA_INT_WATCHDOG_DOWN_MS 40
#define VITA_INT_WATCHDOG_IDLE_MS 500
/* Timer polls in a row that found a change no interrupt announced, before
 * the interrupt is given up on and the timer polls as it always did. */
#define VITA_INT_SILENT_LIMIT 3U
/* With no RMI function table yet, how often the poll timer looks again. */
#define VITA_DISCOVERY_RETRY_MS 1000
/* First poll after the display comes back on (DisplayGate): the controller
 * shares the panel supply and may have been reset. */
#define VITA_DISPLAY_ON_DELAY_MS 100
/* While waiting, refresh the registry diagnostics every this many attempts. */
#define VITA_DISCOVERY_REPORT_EVERY 60
#define VITA_I2C_TIMEOUT_MS 100

#include <pshpack1.h>
typedef struct _VITA_HID_CONTACT {
    UCHAR   Flags;          /* bit 0 tip switch */
    UCHAR   ContactId;
    USHORT  X;
    USHORT  Y;
} VITA_HID_CONTACT;

typedef struct _VITA_HID_INPUT_REPORT {
    UCHAR           ReportId;
    VITA_HID_CONTACT  Contact[VITA_MAX_POINTS];
    USHORT          ScanTime;
    UCHAR           ContactCount;
} VITA_HID_INPUT_REPORT;

typedef struct _VITA_HID_FEATURE_MAX_COUNT {
    UCHAR   ReportId;
    UCHAR   ContactCountMaximum;
} VITA_HID_FEATURE_MAX_COUNT;
#include <poppack.h>

C_ASSERT(sizeof(VITA_HID_CONTACT) == 6);
C_ASSERT(sizeof(VITA_HID_INPUT_REPORT) == 64);

typedef RMI_POINT VITA_POINT;

typedef struct _VITA_DEVICE_CONTEXT {
    WDFIOTARGET SpbTarget;
    WDFTIMER Timer;
    WDFWAITLOCK Lock;
    VHFHANDLE Vhf;
    BOOLEAN VhfStarted;
    BOOLEAN Running;
    BOOLEAN Configured;     /* Sensor holds a discovered F01/F12 layout */
    ULONG DiscoveryAttempts;
    USHORT Page;
    USHORT FailedRegister;
    NTSTATUS BusStatus;
    RMI_SENSOR Sensor;
    VITA_POINT Down[VITA_MAX_POINTS];
    ULONG DownCount;
    ULONG ReadErrors;
    ULONG IdlePolls;
    WDFINTERRUPT Interrupt;     /* the attention line, when the firmware describes it */
    BOOLEAN IntTrusted;         /* it is arriving: the timer is only a watchdog */
    ULONG Interrupts;
    ULONG IntSeenByTimer;       /* Interrupts at the last timer poll */
    ULONG IntSilent;            /* see VITA_INT_SILENT_LIMIT */
    VITA_DISPLAY_GATE Display;  /* DisplayGate: no polling while the display is off */
    ULONG GatedInterrupts;      /* attention interrupts drained while the display was off */
} VITA_DEVICE_CONTEXT, *PVITA_DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(VITA_DEVICE_CONTEXT, VitaGetContext)

#define VITA_LOG(fmt, ...) \
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "vitarmi: " fmt "\n", __VA_ARGS__)
