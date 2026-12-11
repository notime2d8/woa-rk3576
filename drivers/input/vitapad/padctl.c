// SPDX-License-Identifier: GPL-2.0-only
#include "padctl.h"

#define BIT VITA_PAD_BIT

uint16_t VitaPadCrc16(const uint8_t *data, size_t length)
{
    // CRC-16/XMODEM: polynomial 0x1021, initial 0, no reflection, no final XOR.
    uint16_t crc = 0;
    for (size_t i = 0; i < length; ++i) {
        crc ^= (uint16_t)data[i] << 8;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

static uint8_t Scale(uint8_t value, uint8_t level)
{
    return (uint8_t)(((unsigned int)value * level) / 255u);
}

void VitaPadLedFrame(uint8_t frame[VITA_PAD_FRAME_BYTES], const struct vitapad_leds *leds,
                     uint8_t sequence)
{
    for (unsigned int i = 0; i < VITA_PAD_FRAME_BYTES; ++i) {
        frame[i] = vita_pad_request[i];
    }
    frame[VITA_PAD_LED_MODE] = leds->mode;
    frame[VITA_PAD_LED_SWITCH] = leds->enabled ? 1 : 0;
    frame[VITA_PAD_LED_LEVEL] = leds->level;
    frame[VITA_PAD_LED_SPEED] = leds->speed;
    for (unsigned int stick = 0; stick < 2; ++stick) {
        for (unsigned int slot = 0; slot < VITA_PAD_LED_SLOTS; ++slot) {
            uint8_t *rgb = frame + VITA_PAD_LED_RGB + (stick * VITA_PAD_LED_SLOTS + slot) * 3;
            for (unsigned int c = 0; c < 3; ++c) {
                rgb[c] = Scale(leds->rgb[stick][c], leds->level);
            }
        }
    }
    frame[VITA_PAD_LED_SEQ] = sequence;
    uint16_t crc = VitaPadCrc16(frame + VITA_PAD_LED_CRC_START, VITA_PAD_LED_CRC_LENGTH);
    frame[VITA_PAD_LED_CRC] = (uint8_t)(crc >> 8);
    frame[VITA_PAD_LED_CRC + 1] = (uint8_t)crc;
}

void VitaPadLedDefault(struct vitapad_leds *leds)
{
    // Off, as every driver before 1.0.0.18 left them. Switched on: the
    // Android build's defaults, solid red at full brightness, medium speed.
    *leds = (struct vitapad_leds){0};
    leds->mode = VITAPAD_LED_MODE_SOLID;
    leds->level = 255;
    leds->speed = VITAPAD_LED_SPEED_MEDIUM;
    for (unsigned int stick = 0; stick < 2; ++stick) {
        leds->rgb[stick][0] = 255;
    }
}

bool VitaPadLedValid(const struct vitapad_leds *leds)
{
    // Only the modes tested on the Vita (2-5) and the three speeds that
    // differ, so a stray value cannot reach the MCU.
    return leds->mode >= VITAPAD_LED_MODE_BREATHING && leds->mode <= VITAPAD_LED_MODE_SOLID &&
           leds->enabled <= 1 && leds->speed <= VITAPAD_LED_SPEED_SLOW;
}

uint32_t VitaPadMenuStep(struct vita_pad_menu *menu, uint32_t controls, uint64_t now_ms,
                         uint32_t *event)
{
    const uint32_t menuBit = BIT(VITA_PAD_MENU);
    uint32_t others = controls & ~menuBit;
    uint32_t pressed = others & ~(menu->previous & ~menuBit);
    uint32_t out;

    *event = 0;
    if (controls & menuBit) {
        if (!menu->down) {
            menu->down = true;
            menu->used = false;
        }
        if (pressed != 0) {
            menu->used = true;
            menu->masked |= pressed;
            if (pressed & BIT(VITA_PAD_R1)) {
                *event = VITAPAD_EVENT_PANEL;
            } else if (pressed & BIT(VITA_PAD_L1)) {
                *event = VITAPAD_EVENT_KEYBOARD;
            } else if (pressed & BIT(VITA_PAD_Y)) {
                *event = VITAPAD_EVENT_MOUSE;
            } else if (pressed & BIT(VITA_PAD_X)) {
                *event = VITAPAD_EVENT_DESKTOP;
            }
        }
    } else if (menu->down) {
        menu->down = false;
        if (!menu->used) {
            menu->tap_until = now_ms + VITA_PAD_MENU_TAP_MS;
        }
    }
    // A control stops being held back once it is released.
    menu->masked &= others;
    menu->previous = controls;

    out = others & ~menu->masked;
    if (now_ms < menu->tap_until) {
        out |= menuBit;
    }
    return out;
}

uint32_t VitaPadSwapAB(uint32_t controls)
{
    uint32_t out = controls & ~(BIT(VITA_PAD_A) | BIT(VITA_PAD_B) | BIT(VITA_PAD_X) | BIT(VITA_PAD_Y));
    if (controls & BIT(VITA_PAD_A)) out |= BIT(VITA_PAD_B);
    if (controls & BIT(VITA_PAD_B)) out |= BIT(VITA_PAD_A);
    if (controls & BIT(VITA_PAD_X)) out |= BIT(VITA_PAD_Y);
    if (controls & BIT(VITA_PAD_Y)) out |= BIT(VITA_PAD_X);
    return out;
}

bool VitaPadRangePlausible(const uint16_t center[VITA_PAD_AXES], const uint16_t min[VITA_PAD_AXES],
                           const uint16_t max[VITA_PAD_AXES])
{
    for (unsigned int i = 0; i < VITA_PAD_AXES; ++i) {
        if (min[i] >= center[i] || max[i] <= center[i] ||
            center[i] - min[i] < VITA_PAD_RANGE_MIN_TRAVEL ||
            max[i] - center[i] < VITA_PAD_RANGE_MIN_TRAVEL) {
            return false;
        }
    }
    return true;
}
