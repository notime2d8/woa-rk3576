// SPDX-License-Identifier: GPL-2.0-only
// Host test for gamepad.c (no Windows needed):
//   cc -std=c11 -Wall -Wextra -I.. gamepad_test.c ../gamepad.c -o gamepad_test && ./gamepad_test
// The HID reports below were produced by vitapad 1.0.0.14, before the Xbox
// mode; HID mode must keep sending exactly these bytes.
#include <stdio.h>
#include <string.h>
#include "gamepad.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

// Pressed pins (bit n = GPIO pin n held) and the 1.0.0.14 report for them,
// with the sticks at {-32767, 12345, 32767, -2}.
static const struct {
    unsigned int pressed;
    uint8_t report[VITA_PAD_REPORT_BYTES];
} hid_reports[] = {
    {0x00000, {0x01, 0x00, 0x00, 0x08, 0x01, 0x80, 0x39, 0x30, 0xff, 0x7f, 0xfe, 0xff}},
    {0x00080, {0x01, 0x01, 0x00, 0x08, 0x01, 0x80, 0x39, 0x30, 0xff, 0x7f, 0xfe, 0xff}},
    {0x00100, {0x01, 0x02, 0x00, 0x08, 0x01, 0x80, 0x39, 0x30, 0xff, 0x7f, 0xfe, 0xff}},
    {0x00020, {0x01, 0x04, 0x00, 0x08, 0x01, 0x80, 0x39, 0x30, 0xff, 0x7f, 0xfe, 0xff}},
    {0x00040, {0x01, 0x08, 0x00, 0x08, 0x01, 0x80, 0x39, 0x30, 0xff, 0x7f, 0xfe, 0xff}},
    {0x10000, {0x01, 0x10, 0x00, 0x08, 0x01, 0x80, 0x39, 0x30, 0xff, 0x7f, 0xfe, 0xff}},
    {0x00800, {0x01, 0x20, 0x00, 0x08, 0x01, 0x80, 0x39, 0x30, 0xff, 0x7f, 0xfe, 0xff}},
    {0x00400, {0x01, 0x40, 0x00, 0x08, 0x01, 0x80, 0x39, 0x30, 0xff, 0x7f, 0xfe, 0xff}},
    {0x01000, {0x01, 0x80, 0x00, 0x08, 0x01, 0x80, 0x39, 0x30, 0xff, 0x7f, 0xfe, 0xff}},
    {0x08000, {0x01, 0x00, 0x01, 0x08, 0x01, 0x80, 0x39, 0x30, 0xff, 0x7f, 0xfe, 0xff}},
    {0x04000, {0x01, 0x00, 0x02, 0x08, 0x01, 0x80, 0x39, 0x30, 0xff, 0x7f, 0xfe, 0xff}},
    {0x00200, {0x01, 0x00, 0x04, 0x08, 0x01, 0x80, 0x39, 0x30, 0xff, 0x7f, 0xfe, 0xff}},
    {0x02000, {0x01, 0x00, 0x08, 0x08, 0x01, 0x80, 0x39, 0x30, 0xff, 0x7f, 0xfe, 0xff}},
    {0x00001, {0x01, 0x00, 0x10, 0x08, 0x01, 0x80, 0x39, 0x30, 0xff, 0x7f, 0xfe, 0xff}},
    {0x00002, {0x01, 0x00, 0x00, 0x00, 0x01, 0x80, 0x39, 0x30, 0xff, 0x7f, 0xfe, 0xff}},
    {0x00004, {0x01, 0x00, 0x00, 0x04, 0x01, 0x80, 0x39, 0x30, 0xff, 0x7f, 0xfe, 0xff}},
    {0x00008, {0x01, 0x00, 0x00, 0x06, 0x01, 0x80, 0x39, 0x30, 0xff, 0x7f, 0xfe, 0xff}},
    {0x00010, {0x01, 0x00, 0x00, 0x02, 0x01, 0x80, 0x39, 0x30, 0xff, 0x7f, 0xfe, 0xff}},
    {0x00012, {0x01, 0x00, 0x00, 0x01, 0x01, 0x80, 0x39, 0x30, 0xff, 0x7f, 0xfe, 0xff}},
    {0x0000c, {0x01, 0x00, 0x00, 0x05, 0x01, 0x80, 0x39, 0x30, 0xff, 0x7f, 0xfe, 0xff}},
    {0x00006, {0x01, 0x00, 0x00, 0x08, 0x01, 0x80, 0x39, 0x30, 0xff, 0x7f, 0xfe, 0xff}},
    {0x00018, {0x01, 0x00, 0x00, 0x08, 0x01, 0x80, 0x39, 0x30, 0xff, 0x7f, 0xfe, 0xff}},
    {0x1ffff, {0x01, 0xff, 0x1f, 0x08, 0x01, 0x80, 0x39, 0x30, 0xff, 0x7f, 0xfe, 0xff}},
};

int main(void)
{
    const int16_t hid_axes[4] = {-32767, 12345, 32767, -2};
    for (unsigned int i = 0; i < sizeof(hid_reports) / sizeof(hid_reports[0]); ++i) {
        unsigned int level = ~hid_reports[i].pressed;
        uint8_t pins[3] = {(uint8_t)level, (uint8_t)(level >> 8), (uint8_t)(level >> 16)};
        uint8_t report[VITA_PAD_REPORT_BYTES];
        VitaPadReport(report, VitaPadControls(pins), hid_axes);
        CHECK(memcmp(report, hid_reports[i].report, sizeof(report)) == 0);
    }

    // Xbox report.
    uint8_t x[VITA_PAD_XBOX_REPORT_BYTES];
    int16_t centre[4] = {0,0,0,0};
    VitaPadXboxReport(x, 0, centre);
    const uint8_t idle[17] = {0,0x80,0,0x80,0,0x80,0,0x80, 0,0,0,0, 0,0, 0, 0, 0x80};
    CHECK(memcmp(x, idle, 17) == 0);
    int16_t ext[4] = {-32767, 32767, 32767, -32767};
    VitaPadXboxReport(x, 0, ext);
    CHECK(x[0]==1 && x[1]==0 && x[2]==0xff && x[3]==0xff && x[4]==0xff && x[5]==0xff && x[6]==1 && x[7]==0);
    struct { int control; int bit; } map[] = {{VITA_PAD_A,0},{VITA_PAD_B,1},{VITA_PAD_X,2},{VITA_PAD_Y,3},
        {VITA_PAD_L1,4},{VITA_PAD_R1,5},{VITA_PAD_SELECT,6},{VITA_PAD_START,7},{VITA_PAD_L3,8},{VITA_PAD_R3,9}};
    for (unsigned i = 0; i < 10; ++i) {
        VitaPadXboxReport(x, VITA_PAD_BIT(map[i].control), centre);
        CHECK((x[12] | (x[13] << 8)) == (1 << map[i].bit));
        CHECK(x[8]==0 && x[9]==0 && x[10]==0 && x[11]==0 && x[15]==0);
    }
    VitaPadXboxReport(x, VITA_PAD_BIT(VITA_PAD_L2), centre);
    CHECK(x[8]==0xff && x[9]==0x03 && x[10]==0 && x[11]==0 && x[12]==0 && x[13]==0);
    VitaPadXboxReport(x, VITA_PAD_BIT(VITA_PAD_R2), centre);
    CHECK(x[10]==0xff && x[11]==0x03 && x[8]==0);
    VitaPadXboxReport(x, VITA_PAD_BIT(VITA_PAD_MENU), centre);
    CHECK(x[15]==1 && x[12]==0 && x[13]==0);
    VitaPadXboxReport(x, VITA_PAD_CHORD, centre);
    CHECK(x[15]==0);          // guide suppressed during the chord
    VitaPadXboxReport(x, VITA_PAD_BIT(VITA_PAD_MENU)|VITA_PAD_BIT(VITA_PAD_START), centre);
    CHECK(x[15]==1);
    struct { uint32_t c; uint8_t hat; } hats[] = {
        {0,0},{VITA_PAD_BIT(VITA_PAD_UP),1},{VITA_PAD_BIT(VITA_PAD_UP)|VITA_PAD_BIT(VITA_PAD_RIGHT),2},
        {VITA_PAD_BIT(VITA_PAD_RIGHT),3},{VITA_PAD_BIT(VITA_PAD_DOWN)|VITA_PAD_BIT(VITA_PAD_RIGHT),4},
        {VITA_PAD_BIT(VITA_PAD_DOWN),5},{VITA_PAD_BIT(VITA_PAD_DOWN)|VITA_PAD_BIT(VITA_PAD_LEFT),6},
        {VITA_PAD_BIT(VITA_PAD_LEFT),7},{VITA_PAD_BIT(VITA_PAD_UP)|VITA_PAD_BIT(VITA_PAD_LEFT),8},
        {VITA_PAD_BIT(VITA_PAD_UP)|VITA_PAD_BIT(VITA_PAD_DOWN),0}};
    for (unsigned i = 0; i < sizeof(hats)/sizeof(hats[0]); ++i) {
        VitaPadXboxReport(x, hats[i].c, centre);
        CHECK(x[14] == hats[i].hat);
    }

    // Controls from pins: D-pad pins 1..4 = up, down, left, right.
    uint8_t pins[3] = {0xff, 0xff, 0xff};
    pins[0] = (uint8_t)~(1u << 1);
    CHECK(VitaPadControls(pins) == VITA_PAD_BIT(VITA_PAD_UP));
    pins[0] = (uint8_t)~(1u << 0);
    CHECK(VitaPadControls(pins) == VITA_PAD_BIT(VITA_PAD_MENU));
    pins[0] = 0xff; pins[2] = (uint8_t)~1u; // pin 16 = L1
    CHECK(VitaPadControls(pins) == VITA_PAD_BIT(VITA_PAD_L1));

    // Chord: not armed until released; fires once after 2 s; re-arms after release.
    struct vita_pad_chord c = {0};
    CHECK(!VitaPadChordStep(&c, VITA_PAD_CHORD, 0));
    CHECK(!VitaPadChordStep(&c, VITA_PAD_CHORD, 5000));   // held since start: not armed
    CHECK(!VitaPadChordStep(&c, VITA_PAD_BIT(VITA_PAD_MENU), 5010)); // partial release: still not armed
    CHECK(!VitaPadChordStep(&c, VITA_PAD_CHORD, 5020));
    CHECK(!VitaPadChordStep(&c, 0, 6000));                // full release arms
    CHECK(!VitaPadChordStep(&c, VITA_PAD_CHORD, 7000));
    CHECK(!VitaPadChordStep(&c, VITA_PAD_CHORD, 8999));
    CHECK(VitaPadChordStep(&c, VITA_PAD_CHORD | VITA_PAD_BIT(VITA_PAD_A), 9000));
    CHECK(!VitaPadChordStep(&c, VITA_PAD_CHORD, 20000));  // fired once; needs a release
    CHECK(!VitaPadChordStep(&c, 0, 20010));
    CHECK(!VitaPadChordStep(&c, VITA_PAD_CHORD, 20020));
    CHECK(!VitaPadChordStep(&c, VITA_PAD_BIT(VITA_PAD_SELECT)|VITA_PAD_BIT(VITA_PAD_START), 21000)); // broken hold resets
    CHECK(!VitaPadChordStep(&c, VITA_PAD_CHORD, 21010));
    CHECK(!VitaPadChordStep(&c, VITA_PAD_CHORD, 23000));
    CHECK(VitaPadChordStep(&c, VITA_PAD_CHORD, 23010));

    // Rumble parse.
    struct vita_pad_rumble r;
    const uint8_t with_id[9] = {0, 0x0f, 10, 20, 30, 40, 0xff, 0, 0xeb};
    CHECK(VitaPadXboxRumble(with_id, 9, &r) && r.enable==0x0f && r.left_trigger==10 && r.right_trigger==20 && r.strong==30 && r.weak==40);
    CHECK(VitaPadXboxRumble(with_id + 1, 8, &r) && r.strong==30 && r.weak==40);
    CHECK(!VitaPadXboxRumble(with_id, 7, &r));
    const uint8_t bad_id[9] = {3, 0x0f, 10, 20, 30, 40, 0xff, 0, 0xeb};
    CHECK(!VitaPadXboxRumble(bad_id, 9, &r));

    // Rumble to motor duty: the strongest of the four magnitudes, with a floor.
    struct vita_pad_rumble m = {0};
    CHECK(VitaPadRumblePercent(&m, 20) == 0);
    m.strong = 100;
    CHECK(VitaPadRumblePercent(&m, 20) == 100);
    m.strong = 0; m.weak = 50;
    CHECK(VitaPadRumblePercent(&m, 20) == 60);
    CHECK(VitaPadRumblePercent(&m, 0) == 50);
    m.weak = 1;
    CHECK(VitaPadRumblePercent(&m, 20) == 21);
    m.weak = 0; m.left_trigger = 255;   // out of range: full
    CHECK(VitaPadRumblePercent(&m, 20) == 100);
    m.left_trigger = 0; m.right_trigger = 10; m.strong = 30;
    CHECK(VitaPadRumblePercent(&m, 0) == 30);
    CHECK(VitaPadRumblePercent(&m, 150) == 100);
    CHECK(VitaPadRumbleDuty(0, 1200) == 0);
    CHECK(VitaPadRumbleDuty(60, 1200) == 720);
    CHECK(VitaPadRumbleDuty(100, 1200) == 1200);
    CHECK(VitaPadRumbleDuty(250, 1200) == 1200);
    // Parsed from a real-shaped write: off, then left motor only.
    const uint8_t off[8] = {0x0f, 0, 0, 0, 0, 0xff, 0, 0xeb};
    CHECK(VitaPadXboxRumble(off, 8, &r) && VitaPadRumblePercent(&r, 20) == 0);
    const uint8_t left[8] = {0x0f, 0, 0, 75, 0, 0xff, 0, 0xeb};
    CHECK(VitaPadXboxRumble(left, 8, &r) && VitaPadRumblePercent(&r, 20) == 80);

    printf(fails ? "FAILED: %d\n" : "all checks passed\n", fails);
    return fails != 0;
}
