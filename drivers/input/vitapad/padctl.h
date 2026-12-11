// SPDX-License-Identifier: GPL-2.0-only
//
// Control-panel support for vitapad that needs no Windows: the stick LED
// fields of the MCU frame, the Menu shortcuts and the A/B swap. Tested on
// the host by tests/padctl_test.c.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gamepad.h"
#include "vitapadctl.h"

// MCU frame layout for the stick LEDs. The protocol is the one ROCKNIX's
// spi-mcu-joypad driver traced from the vendor kernel module (patch
// 0013-...-leds in edemirkan/rocknix-distribution, RK3576): after the
// 7-byte poll command come mode, switch, level and speed, then 16 RGB
// triplets (8 per stick), a sequence byte and a CRC-16/XMODEM over
// 0x07..0x3C, big-endian.
#define VITA_PAD_LED_MODE 0x07
#define VITA_PAD_LED_SWITCH 0x08
#define VITA_PAD_LED_LEVEL 0x09
#define VITA_PAD_LED_SPEED 0x0a
#define VITA_PAD_LED_RGB 0x0b
#define VITA_PAD_LED_SLOTS 8
#define VITA_PAD_LED_SEQ 0x3c
#define VITA_PAD_LED_CRC 0x3d
#define VITA_PAD_LED_CRC_START 0x07
#define VITA_PAD_LED_CRC_LENGTH (VITA_PAD_LED_SEQ - VITA_PAD_LED_CRC_START + 1)

// How long a Menu tap is reported (as Guide in Xbox mode, button 13 in HID
// mode) after Menu is released without another control.
#define VITA_PAD_MENU_TAP_MS 100

// Menu is a modifier: a control pressed while Menu is held is kept from
// games (until it is released) and may be a shortcut; Menu itself reaches
// games only as a short tap, sent when it is released on its own.
struct vita_pad_menu {
    uint32_t masked;      // controls kept from games until released
    uint32_t previous;    // controls at the last step
    uint64_t tap_until;
    bool down;
    bool used;            // another control was pressed while Menu was down
};

uint16_t VitaPadCrc16(const uint8_t *data, size_t length);
// Writes the whole 64-byte MCU request: the poll command and the LED fields.
void VitaPadLedFrame(uint8_t frame[VITA_PAD_FRAME_BYTES], const struct vitapad_leds *leds,
                     uint8_t sequence);
// The default and the plausibility check for struct vitapad_leds.
void VitaPadLedDefault(struct vitapad_leds *leds);
bool VitaPadLedValid(const struct vitapad_leds *leds);

// Returns the controls games should get; *event is a VITAPAD_EVENT_* when a
// shortcut fired at this step, else 0.
uint32_t VitaPadMenuStep(struct vita_pad_menu *menu, uint32_t controls, uint64_t now_ms,
                         uint32_t *event);
// A<->B and X<->Y.
uint32_t VitaPadSwapAB(uint32_t controls);

// Range calibration: a saved range must leave each axis this much travel on
// both sides of the centre (raw units, full scale about 2500..25000).
#define VITA_PAD_RANGE_MIN_TRAVEL 4000
bool VitaPadRangePlausible(const uint16_t center[VITA_PAD_AXES], const uint16_t min[VITA_PAD_AXES],
                           const uint16_t max[VITA_PAD_AXES]);
