// SPDX-License-Identifier: GPL-2.0-only
//
// vitapad control interface: what the VitaControl panel (and any other
// program) uses to talk to the gamepad driver. Shared by the driver and the
// app, so keep it free of kernel- or user-only types.
//
// The driver registers GUID_DEVINTERFACE_VITAPAD_CONTROL on its ACPI device.
// Open it with CreateFile on the interface path (SetupDi/CM_Get_Device_Interface_List)
// and send the IOCTLs below. The device object allows SYSTEM and
// Administrators only (vitapad.inf), so the panel runs elevated.
#pragma once

#if defined(_KERNEL_MODE) || defined(_NTDDK_)
#include <ntddk.h>
#elif defined(_WIN32)
#include <windows.h>
#include <winioctl.h>
#else
// Host tests on Linux: only the structures and constants are used.
#define CTL_CODE(t, f, m, a) (((t) << 16) | ((a) << 14) | ((f) << 2) | (m))
#define METHOD_BUFFERED 0
#define FILE_READ_ACCESS 1
#define FILE_WRITE_ACCESS 2
#endif
#include <stdint.h>

// {6B1E4C8A-3D57-4F2B-9E61-0A7C5D2F8B14}
#define VITAPAD_CONTROL_GUID_INIT \
    {0x6b1e4c8a, 0x3d57, 0x4f2b, {0x9e, 0x61, 0x0a, 0x7c, 0x5d, 0x2f, 0x8b, 0x14}}

#define VITAPAD_CTL_DEVICE 0x8a17
#define VITAPAD_CTL(fn, access) CTL_CODE(VITAPAD_CTL_DEVICE, 0x800 + (fn), METHOD_BUFFERED, access)

// Out: struct vitapad_state. Also keeps "suppress" alive (see below).
#define IOCTL_VITAPAD_GET_STATE VITAPAD_CTL(0, FILE_READ_ACCESS)
// In: struct vitapad_leds. Applied at once and saved (VitaPadLeds).
#define IOCTL_VITAPAD_SET_LEDS VITAPAD_CTL(1, FILE_WRITE_ACCESS)
// In: struct vitapad_config. Fields named in .mask are changed and saved.
#define IOCTL_VITAPAD_SET_CONFIG VITAPAD_CTL(2, FILE_WRITE_ACCESS)
// In: ULONG, one of VITAPAD_CAL_*.
#define IOCTL_VITAPAD_CALIBRATE VITAPAD_CTL(3, FILE_WRITE_ACCESS)
// Out: ULONG, one of VITAPAD_EVENT_*. Pends until the event happens; cancel
// with CancelIoEx. The driver keeps up to 4 waiting requests.
#define IOCTL_VITAPAD_WAIT_EVENT VITAPAD_CTL(4, FILE_READ_ACCESS)

#define VITAPAD_CTL_VERSION 1

// Physical controls in struct vitapad_state.controls: bit (1 << n) for each
// one pressed, n as enum vita_pad_control in gamepad.h:
// A B X Y L1 R1 L2 R2 Select Start L3 R3 Menu Up Down Left Right.
#define VITAPAD_BTN_A 0x00001
#define VITAPAD_BTN_B 0x00002
#define VITAPAD_BTN_X 0x00004
#define VITAPAD_BTN_Y 0x00008
#define VITAPAD_BTN_L1 0x00010
#define VITAPAD_BTN_R1 0x00020
#define VITAPAD_BTN_L2 0x00040
#define VITAPAD_BTN_R2 0x00080
#define VITAPAD_BTN_SELECT 0x00100
#define VITAPAD_BTN_START 0x00200
#define VITAPAD_BTN_L3 0x00400
#define VITAPAD_BTN_R3 0x00800
#define VITAPAD_BTN_MENU 0x01000
#define VITAPAD_BTN_UP 0x02000
#define VITAPAD_BTN_DOWN 0x04000
#define VITAPAD_BTN_LEFT 0x08000
#define VITAPAD_BTN_RIGHT 0x10000

// Stick LEDs, as the MCU takes them (frame bytes 0x07-0x0A, then one colour
// per stick written to all 8 of its slots). The modes and speeds are the
// ones the Vita's Android build (losrock DeviceSettings, arrays.xml) tested
// on the handheld; the kernel driver's default of 1 is not one of them.
#define VITAPAD_LED_MODE_BREATHING 2    // the two colours, breathing
#define VITAPAD_LED_MODE_RAINBOW_FADE 3
#define VITAPAD_LED_MODE_RAINBOW_SPIN 4
#define VITAPAD_LED_MODE_SOLID 5        // a steady colour per ring
#define VITAPAD_LED_SPEED_FAST 0        // about 3 s per breath
#define VITAPAD_LED_SPEED_MEDIUM 1      // about 5 s
#define VITAPAD_LED_SPEED_SLOW 2        // about 12 s (2 and up)
struct vitapad_leds {
    uint8_t mode;     // VITAPAD_LED_MODE_*
    uint8_t enabled;  // 0 off, 1 on
    uint8_t level;    // brightness 0-255, scales both colours
    uint8_t speed;    // VITAPAD_LED_SPEED_*, for the animated modes
    uint8_t rgb[2][3]; // [0] left stick, [1] right stick
    uint8_t reserved[2];
};

// struct vitapad_config.flags
#define VITAPAD_FLAG_SWAP_AB 0x01        // A<->B and X<->Y (Xbox positions)
#define VITAPAD_FLAG_MENU_PASSTHROUGH 0x02 // Menu is a plain button: no shortcuts
#define VITAPAD_FLAG_SUPPRESS 0x04       // games get a released, centred pad
// Suppress lapses this long after the last GET_STATE, so a panel that dies
// cannot leave games without the pad.
#define VITAPAD_SUPPRESS_TIMEOUT_MS 1000

// struct vitapad_config.mask
#define VITAPAD_CFG_MODE 0x01
#define VITAPAD_CFG_DEADZONE 0x02
#define VITAPAD_CFG_FLAGS 0x04

struct vitapad_config {
    uint32_t size;      // sizeof(struct vitapad_config)
    uint32_t mask;      // VITAPAD_CFG_*
    uint32_t mode;      // 0 HID gamepad, 1 Xbox controller
    uint16_t deadzone[2]; // left, right: 0-16000 of 32767 (default 3000)
    uint32_t flags;     // VITAPAD_FLAG_* (SUPPRESS is not saved)
};

// IOCTL_VITAPAD_CALIBRATE
#define VITAPAD_CAL_CENTER 1      // average the next 32 frames as the centre, save it
#define VITAPAD_CAL_RANGE_BEGIN 2 // start recording each axis' extremes
#define VITAPAD_CAL_RANGE_END 3   // save them (refused if a stick barely moved)
#define VITAPAD_CAL_RANGE_CANCEL 4
#define VITAPAD_CAL_RESET 5       // forget the saved centre and range

// struct vitapad_state.cal_state
#define VITAPAD_CALST_IDLE 0
#define VITAPAD_CALST_CENTER 1
#define VITAPAD_CALST_RANGE 2
// struct vitapad_state.cal_result: NTSTATUS of the last finished step.

// IOCTL_VITAPAD_WAIT_EVENT
#define VITAPAD_EVENT_PANEL 1    // Menu + R1: open the control panel
#define VITAPAD_EVENT_KEYBOARD 2 // Menu + L1: on-screen keyboard
#define VITAPAD_EVENT_MOUSE 3    // Menu + Y: toggle sticks-as-mouse
#define VITAPAD_EVENT_DESKTOP 4  // Menu + X: show the desktop
#define VITAPAD_EVENT_MODE 5     // the mode changed (chord or SET_CONFIG)

struct vitapad_state {
    uint32_t size;      // sizeof(struct vitapad_state)
    uint32_t version;   // VITAPAD_CTL_VERSION
    uint32_t driver_version; // a.b.c.d as bytes, a in the top byte
    uint32_t mode;      // chosen mode
    uint32_t mode_active; // mode of the virtual device now (may lag a switch)
    uint32_t controls;  // VITAPAD_BTN_*, physical, before any masking
    uint16_t raw[4];    // LX LY RX RY from the MCU (13-bit << 3)
    int16_t axes[4];    // what games get, -32767..32767
    uint16_t center[4];
    uint16_t min[4];
    uint16_t max[4];
    uint16_t deadzone[2];
    uint32_t flags;     // VITAPAD_FLAG_*
    uint32_t cal_state; // VITAPAD_CALST_*
    int32_t cal_result;
    uint32_t spi_frames; // good MCU replies since start
    uint32_t spi_errors;
    struct vitapad_leds leds;
};
