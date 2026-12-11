// SPDX-License-Identifier: GPL-2.0-only
// Host test for padctl.c (no Windows needed):
//   cc -std=c11 -Wall -Wextra -I.. padctl_test.c ../padctl.c ../gamepad.c -o padctl_test && ./padctl_test
#include <stdio.h>
#include <string.h>
#include "padctl.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)
#define B(x) VITA_PAD_BIT(VITA_PAD_##x)

static void TestCrc(void)
{
    // The CRC-16/XMODEM check value.
    CHECK(VitaPadCrc16((const uint8_t *)"123456789", 9) == 0x31c3);
    uint8_t zeros[VITA_PAD_LED_CRC_LENGTH] = {0};
    CHECK(VitaPadCrc16(zeros, sizeof(zeros)) == 0);
}

static void TestLedFrame(void)
{
    struct vitapad_leds leds = {0};
    uint8_t frame[VITA_PAD_FRAME_BYTES];

    // All-zero LED fields give the plain poll request the driver sent before.
    VitaPadLedFrame(frame, &leds, 0);
    CHECK(memcmp(frame, vita_pad_request, VITA_PAD_FRAME_BYTES) == 0);

    leds.mode = 5;
    leds.enabled = 1;
    leds.level = 255;
    leds.speed = 0;
    leds.rgb[0][0] = 255; leds.rgb[0][1] = 0; leds.rgb[0][2] = 0;   // left red
    leds.rgb[1][0] = 0; leds.rgb[1][1] = 0x80; leds.rgb[1][2] = 255; // right blue
    VitaPadLedFrame(frame, &leds, 7);
    CHECK(memcmp(frame, vita_pad_request, 7) == 0);
    CHECK(frame[0x07] == 5 && frame[0x08] == 1 && frame[0x09] == 255 && frame[0x0a] == 0);
    for (unsigned int slot = 0; slot < 8; ++slot) {
        const uint8_t *l = frame + 0x0b + slot * 3;
        const uint8_t *r = frame + 0x0b + (8 + slot) * 3;
        CHECK(l[0] == 255 && l[1] == 0 && l[2] == 0);
        CHECK(r[0] == 0 && r[1] == 0x80 && r[2] == 255);
    }
    CHECK(0x0b + 16 * 3 == 0x3b);
    CHECK(frame[0x3b] == 0);
    CHECK(frame[0x3c] == 7);
    uint16_t crc = VitaPadCrc16(frame + 7, 0x3c - 7 + 1);
    CHECK(frame[0x3d] == (crc >> 8) && frame[0x3e] == (crc & 0xff));
    CHECK(frame[0x3f] == 0);

    // Level scales the colours as the Linux driver does.
    leds.level = 128;
    VitaPadLedFrame(frame, &leds, 8);
    CHECK(frame[0x09] == 128);
    CHECK(frame[0x0b] == 128 && frame[0x0b + 8 * 3 + 2] == 128 && frame[0x0b + 8 * 3 + 1] == 64);

    VitaPadLedDefault(&leds);
    CHECK(!leds.enabled && leds.mode == 5 && leds.level == 255 && leds.speed == 1 && VitaPadLedValid(&leds));
    CHECK(leds.rgb[0][0] == 255 && leds.rgb[0][1] == 0 && leds.rgb[1][0] == 255 && leds.rgb[1][2] == 0);
    for (int mode = 2; mode <= 5; ++mode) {
        leds.mode = (uint8_t)mode;
        CHECK(VitaPadLedValid(&leds));
    }
    leds.mode = 1; // the kernel driver's default, not a tested mode
    CHECK(!VitaPadLedValid(&leds));
    leds.mode = 6;
    CHECK(!VitaPadLedValid(&leds));
    leds.mode = 5;
    leds.speed = 3;
    CHECK(!VitaPadLedValid(&leds));
    leds.speed = 2;
    leds.enabled = 2;
    CHECK(!VitaPadLedValid(&leds));
}

static uint32_t Step(struct vita_pad_menu *m, uint32_t c, uint64_t t, uint32_t *ev)
{
    return VitaPadMenuStep(m, c, t, ev);
}

static void TestMenu(void)
{
    struct vita_pad_menu m = {0};
    uint32_t ev;

    // Plain buttons pass through.
    CHECK(Step(&m, B(A), 0, &ev) == B(A) && ev == 0);
    CHECK(Step(&m, 0, 10, &ev) == 0);

    // Menu alone: nothing while held, a 100 ms tap on release.
    CHECK(Step(&m, B(MENU), 20, &ev) == 0 && ev == 0);
    CHECK(Step(&m, B(MENU), 500, &ev) == 0);
    CHECK(Step(&m, 0, 510, &ev) == B(MENU) && ev == 0);
    CHECK(Step(&m, 0, 600, &ev) == B(MENU));
    CHECK(Step(&m, 0, 610, &ev) == 0);

    // Menu + R1: the panel event, once; neither reaches games; no tap.
    CHECK(Step(&m, B(MENU), 1000, &ev) == 0);
    CHECK(Step(&m, B(MENU) | B(R1), 1010, &ev) == 0 && ev == VITAPAD_EVENT_PANEL);
    CHECK(Step(&m, B(MENU) | B(R1), 1020, &ev) == 0 && ev == 0);
    // R1 stays held back after Menu is released, until R1 is released.
    CHECK(Step(&m, B(R1), 1030, &ev) == 0 && ev == 0);
    CHECK(Step(&m, 0, 1040, &ev) == 0);
    CHECK(Step(&m, B(R1), 1050, &ev) == B(R1));
    CHECK(Step(&m, 0, 1060, &ev) == 0);

    // The other shortcuts.
    Step(&m, B(MENU), 2000, &ev);
    CHECK(Step(&m, B(MENU) | B(L1), 2010, &ev) == 0 && ev == VITAPAD_EVENT_KEYBOARD);
    Step(&m, 0, 2020, &ev);
    Step(&m, B(MENU), 2100, &ev);
    CHECK(Step(&m, B(MENU) | B(Y), 2110, &ev) == 0 && ev == VITAPAD_EVENT_MOUSE);
    Step(&m, 0, 2120, &ev);
    Step(&m, B(MENU), 2200, &ev);
    CHECK(Step(&m, B(MENU) | B(X), 2210, &ev) == 0 && ev == VITAPAD_EVENT_DESKTOP);
    Step(&m, 0, 2220, &ev);

    // A button held before Menu keeps reaching games.
    CHECK(Step(&m, B(R2), 3000, &ev) == B(R2));
    CHECK(Step(&m, B(R2) | B(MENU), 3010, &ev) == B(R2));
    // ...and Menu released without a new press still taps.
    CHECK(Step(&m, B(R2), 3020, &ev) == (B(R2) | B(MENU)));
    CHECK(Step(&m, B(R2), 3130, &ev) == B(R2));
    Step(&m, 0, 3200, &ev);

    // The mode chord (Menu + Select + Start) reaches neither games nor taps.
    Step(&m, B(MENU), 4000, &ev);
    CHECK(Step(&m, B(MENU) | B(SELECT), 4010, &ev) == 0 && ev == 0);
    CHECK(Step(&m, B(MENU) | B(SELECT) | B(START), 4020, &ev) == 0 && ev == 0);
    CHECK(Step(&m, 0, 6100, &ev) == 0);
}

static void TestSwap(void)
{
    CHECK(VitaPadSwapAB(B(A)) == B(B));
    CHECK(VitaPadSwapAB(B(B)) == B(A));
    CHECK(VitaPadSwapAB(B(X) | B(L1)) == (B(Y) | B(L1)));
    CHECK(VitaPadSwapAB(B(A) | B(B) | B(UP)) == (B(A) | B(B) | B(UP)));
}

static void TestRange(void)
{
    uint16_t c[4] = {13000, 13000, 13000, 13000};
    uint16_t lo[4] = {3000, 3000, 3000, 3000};
    uint16_t hi[4] = {24000, 24000, 24000, 24000};
    CHECK(VitaPadRangePlausible(c, lo, hi));
    hi[2] = 15000;
    CHECK(!VitaPadRangePlausible(c, lo, hi));
    hi[2] = 24000;
    lo[1] = 14000;
    CHECK(!VitaPadRangePlausible(c, lo, hi));
}

static void TestScaleRange(void)
{
    struct vita_pad_calibration cal = {0};
    uint16_t raw[4] = {13000, 13000, 13000, 13000};
    int16_t axes[4];
    for (int i = 0; i < VITA_PAD_CALIBRATION_FRAMES; ++i) {
        VitaPadScale(&cal, raw, axes);
    }
    // Default range: full push to 25000 is full scale.
    raw[0] = 25000;
    VitaPadScale(&cal, raw, axes);
    CHECK(axes[0] == 32767);
    // A saved range of 20000 reaches full scale at 20000 (less 3 %).
    for (int i = 0; i < 4; ++i) {
        cal.min[i] = 6000;
        cal.max[i] = 20000;
    }
    raw[0] = 19800;
    VitaPadScale(&cal, raw, axes);
    CHECK(axes[0] == 32767);
    raw[0] = 6200;
    VitaPadScale(&cal, raw, axes);
    CHECK(axes[0] == -32767);
    // Deadzone 0 passes a small push; the default 3000 swallows it.
    raw[0] = 13300;
    VitaPadScale(&cal, raw, axes);
    CHECK(axes[0] == 0);
    cal.deadzone_set = true;
    cal.deadzone[0] = 0;
    VitaPadScale(&cal, raw, axes);
    CHECK(axes[0] > 0);
}

int main(void)
{
    TestCrc();
    TestLedFrame();
    TestMenu();
    TestSwap();
    TestRange();
    TestScaleRange();
    printf(fails ? "%d FAILED\n" : "padctl: all passed\n", fails);
    return fails != 0;
}
