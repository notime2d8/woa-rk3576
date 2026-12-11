// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define VITA_PAD_FRAME_BYTES 64
#define VITA_PAD_GPIO_BYTES 3
#define VITA_PAD_AXES 4
#define VITA_PAD_REPORT_BYTES 12
#define VITA_PAD_REPORT_ID 1

// Xbox mode: the report of Windows' own HID device for a wired Xbox One pad
// (045E:02FF), which has no report IDs. 17 bytes in, 8 bytes out (rumble).
#define VITA_PAD_XBOX_REPORT_BYTES 17
#define VITA_PAD_XBOX_OUTPUT_BYTES 8
#define VITA_PAD_XBOX_VENDOR_ID 0x045E
#define VITA_PAD_XBOX_PRODUCT_ID 0x02FF
#define VITA_PAD_XBOX_TRIGGER_MAX 1023
// Battery Strength 0x80 is "wired": XInput reports BATTERY_TYPE_WIRED.
#define VITA_PAD_XBOX_BATTERY_WIRED 0x80

#define VITA_PAD_CALIBRATION_FRAMES 32
// A learned centre further than this from the stored one means a stick was
// held while the driver started, so the stored centre is kept.
#define VITA_PAD_CENTER_TOLERANCE 1500
// Rewrite the stored centre only when it has drifted at least this far.
#define VITA_PAD_CENTER_UPDATE 100

// Hold Menu, Select and Start this long to switch between the two modes.
#define VITA_PAD_CHORD_MS 2000

enum vita_pad_mode {
    VITA_PAD_MODE_HID = 0,
    VITA_PAD_MODE_XBOX = 1,
};

// Physical controls, in the HID mode's button order (the case labels), then
// the D-pad. VitaPadControls sets bit (1 << control) for each one pressed.
enum vita_pad_control {
    VITA_PAD_A,
    VITA_PAD_B,
    VITA_PAD_X,
    VITA_PAD_Y,
    VITA_PAD_L1,
    VITA_PAD_R1,
    VITA_PAD_L2,
    VITA_PAD_R2,
    VITA_PAD_SELECT,
    VITA_PAD_START,
    VITA_PAD_L3,
    VITA_PAD_R3,
    VITA_PAD_MENU,
    VITA_PAD_UP,
    VITA_PAD_DOWN,
    VITA_PAD_LEFT,
    VITA_PAD_RIGHT,
    VITA_PAD_CONTROLS
};

#define VITA_PAD_BIT(control) (1u << (control))
#define VITA_PAD_HID_BUTTONS 13
#define VITA_PAD_CHORD \
    (VITA_PAD_BIT(VITA_PAD_MENU) | VITA_PAD_BIT(VITA_PAD_SELECT) | VITA_PAD_BIT(VITA_PAD_START))

struct vita_pad_calibration {
    uint32_t sum[VITA_PAD_AXES];
    uint16_t center[VITA_PAD_AXES];
    unsigned int frames;
    // A range saved by the control panel's calibration; 0 means the default
    // 2500..25000. The scale reaches full travel 3 % inside a saved range.
    uint16_t min[VITA_PAD_AXES];
    uint16_t max[VITA_PAD_AXES];
    // Round deadzone per stick (left, right), used when deadzone_set.
    uint16_t deadzone[2];
    bool deadzone_set;
};

#define VITA_PAD_DEADZONE_DEFAULT 3000
#define VITA_PAD_DEADZONE_MAX 16000

struct vita_pad_chord {
    uint64_t since_ms;
    bool holding;
    // Set once the chord has been released, so a chord still held from
    // before (or from the last switch) does not fire again.
    bool armed;
};

// One XInput rumble request, as Microsoft's xinputhid writes it.
struct vita_pad_rumble {
    uint8_t enable;
    uint8_t left_trigger;
    uint8_t right_trigger;
    uint8_t strong;
    uint8_t weak;
};

// The Vita has one rumble motor (PWM2 channel 7). A request drives it by its
// strongest magnitude, whichever of the four bytes that is, so the byte
// order xinputhid uses does not matter. A request above 0 gets at least
// floor percent, because the motor does not turn at a low duty.
#define VITA_PAD_RUMBLE_MAX 100
#define VITA_PAD_RUMBLE_FLOOR 20

extern const uint8_t vita_pad_request[VITA_PAD_FRAME_BYTES];

bool VitaPadDecode(const uint8_t frame[VITA_PAD_FRAME_BYTES], uint16_t axes[VITA_PAD_AXES]);
void VitaPadScale(struct vita_pad_calibration *cal, const uint16_t raw[VITA_PAD_AXES],
                  int16_t axes[VITA_PAD_AXES]);
bool VitaPadCenterPlausible(const uint16_t center[VITA_PAD_AXES]);
uint32_t VitaPadControls(const uint8_t pins[VITA_PAD_GPIO_BYTES]);
void VitaPadReport(uint8_t report[VITA_PAD_REPORT_BYTES], uint32_t controls,
                   const int16_t axes[VITA_PAD_AXES]);
void VitaPadXboxReport(uint8_t report[VITA_PAD_XBOX_REPORT_BYTES], uint32_t controls,
                       const int16_t axes[VITA_PAD_AXES]);
bool VitaPadXboxRumble(const uint8_t *buffer, size_t length, struct vita_pad_rumble *rumble);
uint32_t VitaPadRumblePercent(const struct vita_pad_rumble *rumble, uint32_t floor_percent);
uint32_t VitaPadRumbleDuty(uint32_t percent, uint32_t period);
bool VitaPadChordStep(struct vita_pad_chord *chord, uint32_t controls, uint64_t now_ms);
