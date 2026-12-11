// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// vitacpufreq: RG Vita Pro (RK3576) CPU frequency and voltage policy.
// Pure C with no WDK dependency, so tests/ can run it on the build host.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define CF_LITTLE 0   // Cortex-A53 x4, vdd_cpu_lit_s0 = RK806 BUCK3, SCMI_ARMCLK_L
#define CF_BIG    1   // Cortex-A72 x4, vdd_cpu_big_s0 = RK806 BUCK1, SCMI_ARMCLK_B
#define CF_CLUSTERS 2

#define CF_RK806_BUCK1_ON_VSEL 0x1A
#define CF_RK806_BUCK3_ON_VSEL 0x1C
#define CF_RK806_BUCK5_ON_VSEL 0x1E   // vdd_gpu_s0
#define CF_RK806_CHIP_NAME     0x5A
#define CF_RK806_CHIP_VER      0x5B

// RK806 BUCK selector: 500 mV + 6.25 mV per step up to selector 159
// (rk806_buck_voltage_ranges, rk808-regulator.c).
#define CF_VSEL_BASE_UV 500000u
#define CF_VSEL_STEP_UV 6250u
#define CF_VSEL_MAX     159u

// Hard limits: the rails' regulator-max-microvolt in the Vita Pro DTS, and
// the slowest RK806 ramp (6.25 mV/us).
#define CF_RAIL_MAX_UV  950000u
#define CF_RAMP_UV_PER_US 6250u

typedef struct {
    uint32_t mhz;
    uint32_t uv;   // the voltage Android runs this rate at
} cf_opp;

typedef struct {
    const cf_opp *opp;
    uint32_t count;
} cf_table;

extern const cf_table cf_tables[CF_CLUSTERS];

// Index of the 1200 MHz point in both tables: the firmware boot rate, and
// the safe state the driver returns to when it stops.
#define CF_SAFE_IDX 4u

typedef struct {
    uint32_t target_load_pct;   // aim for this busy share at the new rate
    uint32_t jump_load_pct;     // at or above: straight to the top allowed
    uint32_t down_ticks;        // quieter samples needed before stepping down
    uint32_t margin_uv;         // added to every table voltage (default 0)
    uint32_t min_idx[CF_CLUSTERS];
    uint32_t max_idx[CF_CLUSTERS];
    uint32_t warm_dk, hot_dk, release_dk;          // tenths of a kelvin
    uint32_t warm_cap_idx[CF_CLUSTERS], hot_cap_idx[CF_CLUSTERS];
} cf_config;

typedef struct {
    uint32_t idx[CF_CLUSTERS];
    uint32_t lower_count[CF_CLUSTERS];
    uint32_t lower_target[CF_CLUSTERS];
    uint32_t thermal_level;     // 0 normal, 1 warm, 2 hot
} cf_state;

uint32_t cf_vsel_for_uv(uint32_t uv);        // rounds up to the next step
uint32_t cf_uv_for_vsel(uint32_t vsel);
uint32_t cf_rail_uv(const cf_config *cfg, int cluster, uint32_t idx);  // opp + margin, clamped
uint32_t cf_ramp_us(uint32_t from_uv, uint32_t to_uv);                // settle time, rising only
uint32_t cf_idx_for_mhz(int cluster, uint32_t mhz);                    // highest idx with mhz <= given

// The top without HighSpeeds, and the default top with it.
#define CF_NORMAL_MAX_MHZ 1800u
// The top index for a MaxMhzLittle / MaxMhzBig value (0 = not set): 1800 MHz
// unless high_speeds allows the value to go above it.
uint32_t cf_max_idx(int cluster, uint32_t max_mhz, bool high_speeds);

void cf_default_config(cf_config *cfg, bool top_allowed);

// The GPU (Mali-G52, 1.0.0.6): SCMI_CLK_GPU and vdd_gpu_s0 = RK806 BUCK5.
// Not governed by load: one rate, the GpuMaxMhz parameter, lowered while the
// SoC is warm or hot.
#define CF_SCMI_CLK_GPU    456u
#define CF_GPU_RAIL_MAX_UV 875000u   // Android's opp-microvolt maximum for the GPU
#define CF_GPU_NONE        0xFFFFFFFFu
extern const cf_table cf_gpu_table;
uint32_t cf_gpu_idx_for_mhz(uint32_t mhz);    // highest point at or below mhz; CF_GPU_NONE for 0
// The GPU's heat cap (1.0.0.7), called once a second with the temperature: from
// 3 C below warm it comes down one point every CF_GPU_DOWN_S, to 700 MHz at the
// lowest (600 once warm), so the speeds above the usual one give way before the
// CPU's warm cap; below release it goes back up one point every
// CF_GPU_UP_S; hot is 300 MHz at once. *secs is its counter.
#define CF_GPU_DOWN_S 2u
#define CF_GPU_UP_S   10u
uint32_t cf_gpu_next_cap(const cf_config *cfg, uint32_t cap, uint32_t want, uint32_t thermal_level,
                         uint32_t temp_dk, uint32_t *secs);
// Scaling with load (1.0.0.8). busy_pct is the share of the last sample
// (CF_GPU_SAMPLE_MS) the GPU spent on jobs, as the Mali driver counts it.
// At CF_GPU_UP_PCT or more: straight to cap. Above CF_GPU_TARGET_PCT: up at
// once to the lowest point that would keep it under that. Down: to that
// point, once CF_GPU_DOWN_SAMPLES in a row all asked for less (the highest of
// their answers). Never above cap, never below min unless cap is.
// 1.0.0.12: 50/40, was 85/70. A video player's frames are short bursts
// between waits for the decoder and the display, so its busy share stays low
// while each frame is late: 1080p60 in VLC sat at 300 MHz, 55-74 % busy,
// about 42 pictures a second. 300 to 700 MHz run at the same voltage.
#define CF_GPU_SAMPLE_MS    200u
#define CF_GPU_UP_PCT       50u
#define CF_GPU_TARGET_PCT   40u
#define CF_GPU_DOWN_SAMPLES 5u
typedef struct {
    uint32_t down_count, down_target;
} cf_gpu_scale_state;
uint32_t cf_gpu_scale(uint32_t cur, uint32_t cap, uint32_t min, uint32_t busy_pct, cf_gpu_scale_state *s);
// The table rate nearest to mhz: what to ask for when handing the GPU back
// (the firmware rounds 702 down to 600; 700 is what was meant).
uint32_t cf_gpu_nearest_mhz(uint32_t mhz);
// What to hand the GPU back at: that, but 700 MHz at least (at boot, before the
// Mali driver has set its clock, the firmware reports 300).
uint32_t cf_gpu_handback_mhz(uint32_t found_mhz);
uint32_t cf_dk_from_c(int32_t celsius);

// One policy tick. load_pct: the busiest CPU of each cluster over the last
// period (0-100). temp_dk: hottest thermal zone in tenths of a kelvin (0 =
// unknown, ignored). Updates st->thermal_level and the hysteresis state,
// and returns in want[] the index each cluster should run at now.
void cf_step(const cf_config *cfg, cf_state *st, const uint32_t load_pct[CF_CLUSTERS],
             uint32_t temp_dk, uint32_t want[CF_CLUSTERS]);

// SCMI clock protocol over the SMT shared-memory transport.
#define CF_SCMI_PROTO_CLOCK      0x14u
#define CF_SCMI_CLOCK_RATE_SET   0x05u
#define CF_SCMI_CLOCK_RATE_GET   0x06u
#define CF_SMT_STATUS            0x04u
#define CF_SMT_FLAGS             0x10u
#define CF_SMT_LENGTH            0x14u
#define CF_SMT_HEADER            0x18u
#define CF_SMT_PAYLOAD           0x1Cu
#define CF_SMT_STATUS_FREE       0x1u
#define CF_SMT_STATUS_ERROR      0x2u

uint32_t cf_scmi_header(uint32_t protocol, uint32_t message, uint32_t token);
// Fill words[] (the SMT area from offset 0x10, 32-bit words) for a message
// and return how many words to write. payload_words are copied after the
// header.
uint32_t cf_smt_compose(uint32_t *words, uint32_t header, const uint32_t *payload, uint32_t payload_words);
