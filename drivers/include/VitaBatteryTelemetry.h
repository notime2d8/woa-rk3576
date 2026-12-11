// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef VITA_BATTERY_TELEMETRY_H
#define VITA_BATTERY_TELEMETRY_H

#define VITA_BATTERY_VARIABLE_NAME  L"VitaProBatteryStatus"
#define VITA_BATTERY_VARIABLE_GUID  { 0x59622194, 0xb778, 0x4bd0, { 0x99, 0xba, 0xdf, 0x60, 0xec, 0x78, 0x78, 0xbe } }
#define VITA_BATTERY_ABI_VERSION    1
#define VITA_BATTERY_ABI_VERSION_2  2

#define VITA_BATTERY_ONLINE    0x01U
#define VITA_BATTERY_CHARGING  0x02U
#define VITA_BATTERY_FULL      0x04U

// Fixed-size layout shared by AArch64 UEFI and Windows. Charge is in 0.01%.
typedef struct {
  unsigned int    Version;
  unsigned int    Charge;
  unsigned int    Millivolts;
  unsigned int    Flags;
} VITA_BATTERY_TELEMETRY;

// The design capacity of the Vita Pro cell, for turning current into a rate.
#define VITA_BATTERY_DESIGN_MAH  5000U

#define VITA_BATTERY_HEALTH_UNKNOWN  0U

// Version 2 starts with the version 1 fields. The firmware returns it to a
// caller whose buffer has room, and version 1 to a caller that asks with
// the smaller buffer, so either driver works with either firmware.
typedef struct {
  unsigned int    Version;
  unsigned int    Charge;
  unsigned int    Millivolts;
  unsigned int    Flags;
  int             Milliamps;       // positive while charging
  int             DeciCelsius;     // battery temperature, 0.1 degrees C
  unsigned int    CycleCount;
  unsigned int    HealthPercent;   // 1..100, or VITA_BATTERY_HEALTH_UNKNOWN
} VITA_BATTERY_TELEMETRY_V2;

#endif
