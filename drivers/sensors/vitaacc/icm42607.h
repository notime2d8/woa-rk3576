// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define ICM_WHO_AM_I 0x75
#define ICM42607P_ID 0x60
#define ICM_ACCEL_DATA 0x0b
#define ICM_PWR_MGMT0 0x1f
#define ICM_GYRO_CONFIG0 0x20
#define ICM_ACCEL_CONFIG0 0x21
#define ICM_INTF_CONFIG0 0x35
#define ICM_SENSOR_DATA_BIG_ENDIAN 0x10
#define ICM_ACCEL_GYRO_LOW_NOISE 0x0f
#define ICM_ACCEL_2G_100HZ 0x69
#define ICM_GYRO_250DPS_100HZ 0x69
#define ICM_GYRO_MIN_ON_MS 45
#define ICM_GYRO_STARTUP_MS 30
#define ICM_VECTOR_BYTES 6
#define ICM_AXES 3
#define ICM_ACCEL_MAX_MILLIG 2000
#define ICM_GYRO_MAX_CENTIDPS 25000

bool IcmDecodeAcceleration(const uint8_t data[ICM_VECTOR_BYTES], int16_t millig[ICM_AXES]);
bool IcmDecodeAngularVelocity(const uint8_t data[ICM_VECTOR_BYTES], int16_t centidps[ICM_AXES]);
