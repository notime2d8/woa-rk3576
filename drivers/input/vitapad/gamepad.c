// SPDX-License-Identifier: GPL-2.0-only
#include "gamepad.h"

#define CALIBRATION_FRAMES VITA_PAD_CALIBRATION_FRAMES
#define RAW_MIN 2500
#define RAW_MAX 25000
#define DEADZONE VITA_PAD_DEADZONE_DEFAULT
#define AXIS_MAX 32767

// The poll command leaves the optional MCU LED command fields empty.
const uint8_t vita_pad_request[VITA_PAD_FRAME_BYTES] = {'Z', ':', 'f', 'f', 0, '\r', '\n'};

bool VitaPadDecode(const uint8_t frame[VITA_PAD_FRAME_BYTES], uint16_t axes[VITA_PAD_AXES])
{
    const uint8_t *reply = frame + 0x20;
    unsigned int checksum = 0;
    uint16_t raw[VITA_PAD_AXES];

    if (reply[0] != 'Z' || reply[1] != ':') {
        return false;
    }
    for (unsigned int i = 2; i < 14; ++i) {
        checksum += reply[i];
    }
    if (checksum != (reply[14] | ((unsigned int)reply[15] << 8))) {
        return false;
    }

    // The MCU sends RY, RX, LY, LX, then unused analog trigger channels.
    for (unsigned int i = 0; i < VITA_PAD_AXES; ++i) {
        unsigned int sample = reply[2 + i * 2] | ((unsigned int)reply[3 + i * 2] << 8);
        if (sample > 8191) {
            return false;
        }
        raw[VITA_PAD_AXES - 1 - i] = (uint16_t)(sample << 3);
    }
    for (unsigned int i = 0; i < VITA_PAD_AXES; ++i) {
        axes[i] = raw[i];
    }
    return true;
}

bool VitaPadCenterPlausible(const uint16_t center[VITA_PAD_AXES])
{
    for (unsigned int i = 0; i < VITA_PAD_AXES; ++i) {
        if (center[i] < RAW_MIN + 1000 || center[i] > RAW_MAX - 1000) {
            return false;
        }
    }
    return true;
}

static uint32_t IntegerSqrt(uint32_t value)
{
    uint32_t root = 0;
    for (uint32_t bit = 1u << 30; bit != 0; bit >>= 2) {
        if (value >= root + bit) {
            value -= root + bit;
            root = (root >> 1) + bit;
        } else {
            root >>= 1;
        }
    }
    return root;
}

// One stick: a round deadzone, so a diagonal push is not pulled toward an
// axis, then the rest of the travel stretched back over the full range.
static void ApplyDeadzone(int32_t *x, int32_t *y, int32_t deadzone)
{
    // Each input is at most AXIS_MAX, so the sum of squares fits 32 bits.
    uint32_t magnitude = IntegerSqrt((uint32_t)(*x * *x) + (uint32_t)(*y * *y));
    if (magnitude <= (uint32_t)deadzone) {
        *x = 0;
        *y = 0;
        return;
    }
    int64_t gain = (int64_t)(magnitude - (uint32_t)deadzone) * AXIS_MAX;
    int64_t span = (int64_t)(AXIS_MAX - deadzone) * magnitude;
    int64_t scaledX = *x * gain / span;
    int64_t scaledY = *y * gain / span;
    *x = (int32_t)(scaledX > AXIS_MAX ? AXIS_MAX : scaledX < -AXIS_MAX ? -AXIS_MAX : scaledX);
    *y = (int32_t)(scaledY > AXIS_MAX ? AXIS_MAX : scaledY < -AXIS_MAX ? -AXIS_MAX : scaledY);
}

void VitaPadScale(struct vita_pad_calibration *cal, const uint16_t raw[VITA_PAD_AXES],
                  int16_t axes[VITA_PAD_AXES])
{
    int32_t scaled[VITA_PAD_AXES];

    if (cal->frames < CALIBRATION_FRAMES) {
        ++cal->frames;
        for (unsigned int i = 0; i < VITA_PAD_AXES; ++i) {
            cal->sum[i] += raw[i];
            unsigned int center = cal->sum[i] / cal->frames;
            // Avoid a zero or tiny range if a stick was held against its stop.
            if (center < RAW_MIN + 1000 || center > RAW_MAX - 1000) {
                center = (RAW_MIN + RAW_MAX) / 2;
            }
            cal->center[i] = (uint16_t)center;
            axes[i] = 0;
        }
        return;
    }

    for (unsigned int i = 0; i < VITA_PAD_AXES; ++i) {
        int32_t delta = (int32_t)raw[i] - cal->center[i];
        int32_t low = RAW_MIN;
        int32_t high = RAW_MAX;
        int32_t span;
        if (cal->min[i] != 0 && cal->max[i] > cal->min[i]) {
            // A saved range: reach full scale 3 % short of each end, so a
            // stick that does not quite reach its recorded limit still does.
            low = cal->min[i] + (cal->center[i] - cal->min[i]) * 3 / 100;
            high = cal->max[i] - (cal->max[i] - cal->center[i]) * 3 / 100;
        }
        span = delta < 0 ? cal->center[i] - low : high - cal->center[i];
        int32_t magnitude = delta < 0 ? -delta : delta;
        int32_t value = (span <= 0 || magnitude >= span) ? AXIS_MAX : magnitude * AXIS_MAX / span;
        scaled[i] = delta < 0 ? -value : value;
    }
    // Axes are LX, LY, RX, RY.
    ApplyDeadzone(&scaled[0], &scaled[1], cal->deadzone_set ? cal->deadzone[0] : DEADZONE);
    ApplyDeadzone(&scaled[2], &scaled[3], cal->deadzone_set ? cal->deadzone[1] : DEADZONE);
    for (unsigned int i = 0; i < VITA_PAD_AXES; ++i) {
        axes[i] = (int16_t)scaled[i];
    }
}

// GPIO pin of each control, in enum vita_pad_control order. The pins are
// active low.
static const uint8_t control_pins[VITA_PAD_CONTROLS] = {
    7, 8, 5, 6, 16, 11, 10, 12, 15, 14, 9, 13, 0, // A B X Y L1 R1 L2 R2 Select Start L3 R3 Menu
    1, 2, 3, 4,                                    // Up Down Left Right
};

uint32_t VitaPadControls(const uint8_t pins[VITA_PAD_GPIO_BYTES])
{
    uint32_t pressed = (uint32_t)pins[0] | ((uint32_t)pins[1] << 8) | ((uint32_t)pins[2] << 16);
    uint32_t controls = 0;

    pressed = ~pressed;
    for (unsigned int i = 0; i < VITA_PAD_CONTROLS; ++i) {
        controls |= ((pressed >> control_pins[i]) & 1u) << i;
    }
    return controls;
}

// Eight-way hat, 0 (up) to 7 clockwise, 8 when centred or when opposite
// directions cancel out.
static uint8_t VitaPadHat(uint32_t controls)
{
    // Indexed by Up, Down, Left, Right in the low four bits.
    static const uint8_t hat[] = {8, 0, 4, 8, 6, 7, 5, 6, 2, 1, 3, 2, 8, 0, 4, 8};
    return hat[(controls >> VITA_PAD_UP) & 0x0f];
}

void VitaPadReport(uint8_t report[VITA_PAD_REPORT_BYTES], uint32_t controls,
                   const int16_t axes[VITA_PAD_AXES])
{
    // Button order follows the case labels: A B X Y L1 R1 L2 R2 Select Start L3 R3 Menu.
    unsigned int buttons = controls & ((1u << VITA_PAD_HID_BUTTONS) - 1);

    report[0] = VITA_PAD_REPORT_ID;
    report[1] = (uint8_t)buttons;
    report[2] = (uint8_t)(buttons >> 8);
    report[3] = VitaPadHat(controls);
    for (unsigned int i = 0; i < VITA_PAD_AXES; ++i) {
        uint16_t value = (uint16_t)axes[i];
        report[4 + i * 2] = (uint8_t)value;
        report[5 + i * 2] = (uint8_t)(value >> 8);
    }
}

static void Put16(uint8_t *at, unsigned int value)
{
    at[0] = (uint8_t)value;
    at[1] = (uint8_t)(value >> 8);
}

// The layout of the HID device Windows' GIP driver makes for a wired Xbox
// One pad: X, Y, Rx, Ry as 0..65535 with Y growing downwards, Z and Rz the
// 10-bit triggers, buttons 1-10 (A B X Y LB RB View Menu LS RS), a hat that
// is 1 (up) to 8 clockwise and 0 when centred, System Main Menu (the Xbox
// button) and Battery Strength.
void VitaPadXboxReport(uint8_t report[VITA_PAD_XBOX_REPORT_BYTES], uint32_t controls,
                       const int16_t axes[VITA_PAD_AXES])
{
    static const uint8_t xbox_buttons[] = {
        VITA_PAD_A, VITA_PAD_B, VITA_PAD_X, VITA_PAD_Y, VITA_PAD_L1, VITA_PAD_R1,
        VITA_PAD_SELECT, VITA_PAD_START, VITA_PAD_L3, VITA_PAD_R3,
    };
    unsigned int buttons = 0;
    uint8_t hat = VitaPadHat(controls);
    // The switch chord includes Menu: keep it from also pressing the Xbox
    // button (and opening Game Bar) while Select and Start are held.
    bool guide = (controls & VITA_PAD_BIT(VITA_PAD_MENU)) != 0 &&
                 (controls & (VITA_PAD_BIT(VITA_PAD_SELECT) | VITA_PAD_BIT(VITA_PAD_START))) !=
                     (VITA_PAD_BIT(VITA_PAD_SELECT) | VITA_PAD_BIT(VITA_PAD_START));

    // Sticks: -32767..32767, centre 0, become 1..65535 with centre 32768.
    for (unsigned int i = 0; i < VITA_PAD_AXES; ++i) {
        Put16(report + i * 2, (unsigned int)((int32_t)axes[i] + 32768));
    }
    // L2 and R2 are digital on the Vita.
    Put16(report + 8, (controls & VITA_PAD_BIT(VITA_PAD_L2)) ? VITA_PAD_XBOX_TRIGGER_MAX : 0);
    Put16(report + 10, (controls & VITA_PAD_BIT(VITA_PAD_R2)) ? VITA_PAD_XBOX_TRIGGER_MAX : 0);
    for (unsigned int i = 0; i < sizeof(xbox_buttons); ++i) {
        buttons |= ((controls >> xbox_buttons[i]) & 1u) << i;
    }
    Put16(report + 12, buttons);
    report[14] = hat == 8 ? 0 : (uint8_t)(hat + 1);
    report[15] = guide ? 1 : 0;
    report[16] = VITA_PAD_XBOX_BATTERY_WIRED;
}

// An output report from xinputhid: enable bits (low nibble), four
// magnitudes 0-100 (left trigger, right trigger, strong/left motor,
// weak/right motor), duration, start delay and loop count. The report has
// no ID; accept it with or without the leading zero ID byte.
bool VitaPadXboxRumble(const uint8_t *buffer, size_t length, struct vita_pad_rumble *rumble)
{
    if (length == VITA_PAD_XBOX_OUTPUT_BYTES + 1 && buffer[0] == 0) {
        ++buffer;
        --length;
    }
    if (length != VITA_PAD_XBOX_OUTPUT_BYTES) {
        return false;
    }
    rumble->enable = buffer[0] & 0x0f;
    rumble->left_trigger = buffer[1];
    rumble->right_trigger = buffer[2];
    rumble->strong = buffer[3];
    rumble->weak = buffer[4];
    return true;
}

uint32_t VitaPadRumblePercent(const struct vita_pad_rumble *rumble, uint32_t floor_percent)
{
    uint32_t level = rumble->strong;
    if (rumble->weak > level) {
        level = rumble->weak;
    }
    if (rumble->left_trigger > level) {
        level = rumble->left_trigger;
    }
    if (rumble->right_trigger > level) {
        level = rumble->right_trigger;
    }
    if (level == 0) {
        return 0;
    }
    if (level > VITA_PAD_RUMBLE_MAX) {
        level = VITA_PAD_RUMBLE_MAX;
    }
    if (floor_percent > VITA_PAD_RUMBLE_MAX) {
        floor_percent = VITA_PAD_RUMBLE_MAX;
    }
    return floor_percent + ((VITA_PAD_RUMBLE_MAX - floor_percent) * level + 50) / VITA_PAD_RUMBLE_MAX;
}

uint32_t VitaPadRumbleDuty(uint32_t percent, uint32_t period)
{
    if (percent >= VITA_PAD_RUMBLE_MAX) {
        return period;
    }
    return (uint32_t)(((uint64_t)period * percent) / VITA_PAD_RUMBLE_MAX);
}

bool VitaPadChordStep(struct vita_pad_chord *chord, uint32_t controls, uint64_t now_ms)
{
    if ((controls & VITA_PAD_CHORD) != VITA_PAD_CHORD) {
        chord->holding = false;
        if ((controls & VITA_PAD_CHORD) == 0) {
            chord->armed = true;
        }
        return false;
    }
    if (!chord->armed) {
        return false;
    }
    if (!chord->holding) {
        chord->holding = true;
        chord->since_ms = now_ms;
        return false;
    }
    if (now_ms - chord->since_ms < VITA_PAD_CHORD_MS) {
        return false;
    }
    chord->holding = false;
    chord->armed = false;
    return true;
}
