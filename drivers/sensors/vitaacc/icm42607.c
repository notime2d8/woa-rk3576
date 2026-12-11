// SPDX-License-Identifier: GPL-2.0-only
#include "icm42607.h"

// Windows wants both vectors in the panel's own frame: X to the panel's right
// and Y to its top when the panel stands in its native (portrait) position, Z
// out of the glass. The chip sits upside down on the board (turned 180 degrees
// about its Y axis), and the portrait panel is mounted a quarter turn round
// in the handheld: its right-hand edge is the handheld's bottom edge. With
// the handheld held normally the display is in Windows' "Landscape" (the
// rotation the images set), which Windows picks for X = +1 g.
//
// Handheld frame (x right, y up, z out of the glass) from the chip:
//   h = (-raw0, raw1, -raw2)
// Panel frame from the handheld frame: X = -hy, Y = hx, Z = hz.
// The accelerometer reports the pull of gravity (lying face up Z = -1 g, as
// Windows defines it), which is minus what the chip measures at rest; the
// gyrometer needs the turn of the frame only.
static bool IcmDecodeVector(const uint8_t data[ICM_VECTOR_BYTES], int16_t axes[ICM_AXES],
                            int32_t numerator, int32_t denominator, bool gravity)
{
    int32_t raw[ICM_AXES];
    for (unsigned int i = 0; i < ICM_AXES; ++i) {
        int32_t sample = ((int32_t)data[2 * i] << 8) | data[2 * i + 1];
        if (sample == 0x8000) {
            // Reserved invalid sample before data is ready.
            return false;
        }
        raw[i] = sample < 0x8000 ? sample : sample - 0x10000;
    }

    int32_t panel[ICM_AXES] = { -raw[1], -raw[0], -raw[2] };
    for (unsigned int i = 0; i < ICM_AXES; ++i) {
        int32_t value = (gravity ? -panel[i] : panel[i]) * numerator / denominator;
        axes[i] = (int16_t)(value > 32767 ? 32767 : value < -32768 ? -32768 : value);
    }
    return true;
}

bool IcmDecodeAcceleration(const uint8_t data[ICM_VECTOR_BYTES], int16_t millig[ICM_AXES])
{
    return IcmDecodeVector(data, millig, 1000, 16384, true);
}

bool IcmDecodeAngularVelocity(const uint8_t data[ICM_VECTOR_BYTES], int16_t centidps[ICM_AXES])
{
    // The +/-250 degree/second mode has a nominal sensitivity of 131 LSB/dps.
    if (!IcmDecodeVector(data, centidps, 100, 131, false)) {
        return false;
    }
    for (unsigned int i = 0; i < ICM_AXES; ++i) {
        if (centidps[i] > ICM_GYRO_MAX_CENTIDPS) {
            centidps[i] = ICM_GYRO_MAX_CENTIDPS;
        } else if (centidps[i] < -ICM_GYRO_MAX_CENTIDPS) {
            centidps[i] = -ICM_GYRO_MAX_CENTIDPS;
        }
    }
    return true;
}
