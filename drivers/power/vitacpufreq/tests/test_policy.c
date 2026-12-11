// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for vitacpufreq's policy, voltage math and SCMI framing.
//   cc -std=c11 -Wall -Wextra -I.. test_policy.c ../policy.c && ./a.out
#include <stdio.h>
#include <string.h>
#include "policy.h"

static int failures, checks;
#define CHECK(cond, ...) do { ++checks; if (!(cond)) { ++failures; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void step(const cf_config *cfg, cf_state *st, uint32_t l, uint32_t b, uint32_t temp, uint32_t want[2])
{
    uint32_t load[2] = { l, b };
    cf_step(cfg, st, load, temp, want);
    st->idx[0] = want[0];
    st->idx[1] = want[1];
}

int main(void)
{
    // Selector math: 500 mV + 6.25 mV/step, rounding up, never past 159.
    CHECK(cf_vsel_for_uv(700000) == 32, "700 mV -> %u", cf_vsel_for_uv(700000));
    CHECK(cf_vsel_for_uv(750000) == 40, "750 mV -> 0x28 as the firmware reads BUCK5");
    CHECK(cf_vsel_for_uv(712500) == 34, "712.5 mV");
    CHECK(cf_vsel_for_uv(712501) == 35, "rounds up");
    CHECK(cf_vsel_for_uv(950000) == 72, "950 mV");
    CHECK(cf_vsel_for_uv(400000) == 0, "below base");
    CHECK(cf_vsel_for_uv(2000000) == 159, "clamp");
    CHECK(cf_uv_for_vsel(56) == 850000, "0x38 = 850 mV");

    cf_config cfg;
    cf_default_config(&cfg, false);
    CHECK(cfg.max_idx[CF_LITTLE] == 7 && cfg.max_idx[CF_BIG] == 7, "1800 MHz top by default");
    CHECK(cf_tables[CF_LITTLE].opp[CF_SAFE_IDX].mhz == 1200 && cf_tables[CF_BIG].opp[CF_SAFE_IDX].mhz == 1200, "safe index is 1200 MHz");
    // Every rail the governor can set is at or above 712.5 mV, Android's lowest.
    for (int c = 0; c < 2; ++c) {
        for (uint32_t i = 0; i < cf_tables[c].count; ++i) {
            uint32_t uv = cf_rail_uv(&cfg, c, i);
            CHECK(uv >= 712500 && uv <= CF_RAIL_MAX_UV, "rail %d/%u = %u", c, i, uv);
            CHECK(uv == cf_tables[c].opp[i].uv, "rail is the table voltage for %d/%u", c, i);
        }
    }
    // 1.0.0.5: points above 1800 MHz (A53 2016; A72 2016, 2208), reached only with HighSpeeds.
    CHECK(cf_tables[CF_LITTLE].count == 9 && cf_tables[CF_BIG].count == 10, "tables have 9 and 10 points");
    CHECK(cf_tables[CF_LITTLE].opp[8].mhz == 2016 && cf_tables[CF_LITTLE].opp[8].uv == 875000, "A53 2016 MHz at 875 mV");
    CHECK(cf_tables[CF_BIG].opp[8].mhz == 2016 && cf_tables[CF_BIG].opp[8].uv == 837500, "A72 2016 MHz at 837.5 mV");
    CHECK(cf_tables[CF_BIG].opp[9].mhz == 2208 && cf_tables[CF_BIG].opp[9].uv == 900000, "A72 2208 MHz at 900 mV");
    CHECK(cf_idx_for_mhz(CF_LITTLE, 2208) == 8 && cf_idx_for_mhz(CF_BIG, 2208) == 9, "the firmware's Max rates map to the top points");
    for (int c = 0; c < 2; ++c) {
        CHECK(cf_max_idx(c, 0, false) == 7 && cf_max_idx(c, 0, true) == 7, "no value: 1800 MHz, with or without HighSpeeds (%d)", c);
        CHECK(cf_max_idx(c, 2208, false) == 7 && cf_max_idx(c, 2016, false) == 7, "above 1800 without HighSpeeds: 1800 (%d)", c);
        CHECK(cf_max_idx(c, 1416, false) == 5 && cf_max_idx(c, 1416, true) == 5, "a lower value caps either way (%d)", c);
        CHECK(cf_max_idx(c, 2016, true) == 8, "2016 with HighSpeeds (%d)", c);
    }
    CHECK(cf_max_idx(CF_BIG, 2208, true) == 9 && cf_max_idx(CF_LITTLE, 2208, true) == 8, "2208 with HighSpeeds: A72 2208, A53 2016");
    {
        // At the top with HighSpeeds: a jump goes to 2208, warm (85 C) still caps at 1416.
        cf_config hi;
        cf_state hs = { { 7, 7 }, { 0, 0 }, { 0, 0 }, 0 };
        uint32_t busy[2] = { 100, 100 }, w[2];
        cf_default_config(&hi, false);
        hi.max_idx[CF_LITTLE] = cf_max_idx(CF_LITTLE, 2016, true);
        hi.max_idx[CF_BIG] = cf_max_idx(CF_BIG, 2208, true);
        cf_step(&hi, &hs, busy, cf_dk_from_c(60), w);
        CHECK(w[CF_LITTLE] == 8 && w[CF_BIG] == 9, "full load with HighSpeeds: 2016/2208 (%u/%u)", w[CF_LITTLE], w[CF_BIG]);
        hs.idx[CF_LITTLE] = 8; hs.idx[CF_BIG] = 9;
        cf_step(&hi, &hs, busy, cf_dk_from_c(86), w);
        CHECK(w[CF_LITTLE] == 5 && w[CF_BIG] == 5, "warm at the top: down to 1416 at once (%u/%u)", w[CF_LITTLE], w[CF_BIG]);
        // Started by the firmware at Max without HighSpeeds: down to 1800 on the first tick.
        cf_default_config(&hi, false);
        hs.idx[CF_LITTLE] = 8; hs.idx[CF_BIG] = 9; hs.thermal_level = 0;
        cf_step(&hi, &hs, busy, cf_dk_from_c(60), w);
        CHECK(w[CF_LITTLE] == 7 && w[CF_BIG] == 7, "firmware Max without HighSpeeds: 1800 at once (%u/%u)", w[CF_LITTLE], w[CF_BIG]);
    }
    // 1.0.0.4: Android's voltages, no margin.
    {
        static const uint32_t lit[8] = { 712500, 712500, 712500, 712500, 712500, 712500, 750000, 812500 };
        static const uint32_t big[8] = { 712500, 712500, 712500, 712500, 712500, 712500, 725000, 775000 };
        for (uint32_t i = 0; i < 8; ++i) {
            CHECK(cf_rail_uv(&cfg, CF_LITTLE, i) == lit[i], "little idx %u = %u", i, cf_rail_uv(&cfg, CF_LITTLE, i));
            CHECK(cf_rail_uv(&cfg, CF_BIG, i) == big[i], "big idx %u = %u", i, cf_rail_uv(&cfg, CF_BIG, i));
        }
    }
    cf_config top;
    cf_default_config(&top, true);
    CHECK(top.max_idx[CF_LITTLE] == 7 && top.max_idx[CF_BIG] == 7, "the top-OPP flag does not raise the top");

    // 1.0.0.6: the GPU's points (Android's on the RG Vita Pro).
    CHECK(cf_gpu_table.count == 7 && cf_gpu_table.opp[0].mhz == 300 && cf_gpu_table.opp[6].mhz == 900, "GPU: 300 to 900 MHz");
    for (uint32_t i = 0; i < cf_gpu_table.count; ++i) {
        uint32_t uv = cf_gpu_table.opp[i].uv;
        CHECK(uv >= 712500 && uv <= CF_GPU_RAIL_MAX_UV && cf_uv_for_vsel(cf_vsel_for_uv(uv)) == uv, "GPU rail %u is a real step in range", uv);
        CHECK(i == 0 || uv >= cf_gpu_table.opp[i - 1].uv, "GPU voltages never fall with the rate (%u)", i);
    }
    CHECK(cf_gpu_table.opp[4].uv == 712500 && cf_gpu_table.opp[5].uv == 750000 && cf_gpu_table.opp[6].uv == 812500, "GPU 700/800/900 MHz at 712.5/750/812.5 mV");
    CHECK(cf_gpu_idx_for_mhz(0) == CF_GPU_NONE && cf_gpu_idx_for_mhz(299) == CF_GPU_NONE, "GPU: nothing at or below 0 / 299");
    CHECK(cf_gpu_idx_for_mhz(300) == 0 && cf_gpu_idx_for_mhz(702) == 4 && cf_gpu_idx_for_mhz(900) == 6 && cf_gpu_idx_for_mhz(950) == 6, "GPU: highest point at or below the value");
    {
        cf_config g;
        cf_default_config(&g, false);
        uint32_t secs = 0, cap = 6;
        uint32_t c81 = cf_dk_from_c(81), c83 = cf_dk_from_c(83), c79 = cf_dk_from_c(79);
        cap = cf_gpu_next_cap(&g, cap, 6, 0, c81, &secs);
        CHECK(cap == 6, "GPU cap: 81 C holds");
        cap = cf_gpu_next_cap(&g, cap, 6, 0, c83, &secs);
        CHECK(cap == 6, "GPU cap: first second at 83 C holds");
        cap = cf_gpu_next_cap(&g, cap, 6, 0, c83, &secs);
        CHECK(cap == 5, "GPU cap: 900 to 800 after 2 s at 83 C, before the CPU's 85 C cap");
        for (int i = 0; i < 4; ++i) {
            cap = cf_gpu_next_cap(&g, cap, 6, 1, cf_dk_from_c(86), &secs);
        }
        CHECK(cap == 3, "GPU cap: one point every 2 s while warm, to 600 MHz (got %u)", cap);
        cap = cf_gpu_next_cap(&g, cap, 6, 0, c81, &secs);
        CHECK(cap == 3 && secs == 0, "GPU cap: holds between release and 82 C");
        for (int i = 0; i < 9; ++i) {
            cap = cf_gpu_next_cap(&g, cap, 6, 0, c79, &secs);
        }
        CHECK(cap == 3, "GPU cap: 9 s below release is not yet a step up");
        cap = cf_gpu_next_cap(&g, cap, 6, 0, c79, &secs);
        CHECK(cap == 4, "GPU cap: up one point after 10 s below release");
        for (int i = 0; i < 100; ++i) {
            cap = cf_gpu_next_cap(&g, cap, 6, 0, c79, &secs);
        }
        CHECK(cap == 6, "GPU cap: never above what was asked");
        CHECK(cf_gpu_next_cap(&g, 6, 6, 2, cf_dk_from_c(96), &secs) == 0, "GPU cap: hot is 300 MHz at once");
        CHECK(cf_gpu_next_cap(&g, 6, 2, 0, c79, &secs) == 2, "GPU cap: follows a lower setting");
        CHECK(cf_gpu_next_cap(&g, 4, 6, 0, 0, &secs) == 4, "GPU cap: unknown temperature holds");
        for (int i = 0; i < 40; ++i) {
            cap = cf_gpu_next_cap(&g, cap, 6, 1, cf_dk_from_c(86), &secs);
        }
        CHECK(cap == 3, "GPU cap: warm stops at 600 MHz");
        cap = 6;
        for (int i = 0; i < 40; ++i) {
            cap = cf_gpu_next_cap(&g, cap, 6, 0, c83, &secs);
        }
        CHECK(cap == 4, "GPU cap: 83 C stops at 700 MHz");
        CHECK(cf_gpu_next_cap(&g, 2, 2, 1, cf_dk_from_c(86), &secs) == 2 && cf_gpu_next_cap(&g, 2, 2, 1, cf_dk_from_c(86), &secs) == 2, "GPU cap: a setting under 600 MHz is left alone when warm");
    }
    {
        cf_gpu_scale_state s = { 0, 0 };
        CHECK(cf_gpu_scale(0, 6, 0, 90, &s) == 6, "GPU scale: 90 %% busy goes straight to the cap");
        CHECK(cf_gpu_scale(0, 4, 0, 100, &s) == 4, "GPU scale: never above the cap");
        CHECK(cf_gpu_scale(6, 4, 0, 10, &s) == 4, "GPU scale: above the cap comes down at once");
        CHECK(cf_gpu_scale(0, 6, 2, 10, &s) == 2, "GPU scale: below the minimum goes up to it");
        CHECK(cf_gpu_scale(1, 0, 3, 10, &s) == 0, "GPU scale: the cap beats the minimum");
        uint32_t cur = 6;
        for (int i = 0; i < 4; ++i) {
            cur = cf_gpu_scale(cur, 6, 0, 30, &s);
        }
        CHECK(cur == 6, "GPU scale: four low samples are not yet a step down");
        cur = cf_gpu_scale(cur, 6, 0, 30, &s);
        CHECK(cur == 4, "GPU scale: 30 %% at 900 MHz fits 700 MHz (got %u)", cur);
        for (int i = 0; i < 5; ++i) {
            cur = cf_gpu_scale(cur, 6, 0, i == 2 ? 30 : 5, &s);
        }
        CHECK(cur == 3, "GPU scale: the highest answer of the five wins (30 %% at 700 -> 600; got %u)", cur);
        for (int i = 0; i < 5; ++i) {
            cur = cf_gpu_scale(cur, 6, 0, 2, &s);
        }
        CHECK(cur == 0, "GPU scale: idle goes to 300 MHz");
        CHECK(cf_gpu_scale(0, 6, 0, 45, &s) == 1, "GPU scale: 45 %% at 300 MHz steps up to 400");
        CHECK(cf_gpu_scale(0, 4, 0, 60, &s) == 4, "GPU scale: 60 %% at 300 MHz goes to the cap (the VLC case)");
        CHECK(cf_gpu_scale(3, 4, 0, 48, &s) == 4, "GPU scale: a step up stops at the cap");
        cur = 6;
        for (int i = 0; i < 4; ++i) {
            cur = cf_gpu_scale(cur, 6, 0, 10, &s);
        }
        cur = cf_gpu_scale(cur, 6, 0, 45, &s);
        for (int i = 0; i < 4; ++i) {
            cur = cf_gpu_scale(cur, 6, 0, 10, &s);
        }
        CHECK(cur == 6, "GPU scale: a busy sample restarts the count");
        for (int i = 0; i < 50; ++i) {
            cur = cf_gpu_scale(cur, 6, 0, 38, &s);
        }
        CHECK(cur == 6, "GPU scale: 38 %% holds");
        for (int i = 0; i < 50; ++i) {
            cur = cf_gpu_scale(cur, 6, 4, 0, &s);
        }
        CHECK(cur == 4, "GPU scale: stops at the minimum");
    }
    CHECK(cf_gpu_handback_mhz(300) == 700 && cf_gpu_handback_mhz(702) == 700 && cf_gpu_handback_mhz(800) == 800, "GPU: handed back at 700 MHz at least");
    CHECK(cf_gpu_nearest_mhz(702) == 700 && cf_gpu_nearest_mhz(594) == 600 && cf_gpu_nearest_mhz(1188) == 900 && cf_gpu_nearest_mhz(100) == 300, "GPU: nearest table rate");

    CHECK(cf_ramp_us(725000, 950000) == 36 + 1000, "ramp %u", cf_ramp_us(725000, 950000));
    CHECK(cf_ramp_us(900000, 725000) == 0, "no wait going down");

    // Idle: from the 1200 MHz boot rate down to 408 after three quiet ticks.
    cf_state st = { { CF_SAFE_IDX, CF_SAFE_IDX }, { 0, 0 }, { 0, 0 }, 0 };
    uint32_t want[2];
    step(&cfg, &st, 2, 2, cf_dk_from_c(45), want);
    CHECK(want[0] == CF_SAFE_IDX && want[1] == CF_SAFE_IDX, "no drop on the first quiet tick");
    step(&cfg, &st, 2, 2, cf_dk_from_c(45), want);
    step(&cfg, &st, 2, 2, cf_dk_from_c(45), want);
    CHECK(want[0] == 0 && want[1] == 0, "408 MHz after three quiet ticks: %u %u", want[0], want[1]);

    // Heavy load on the big cluster: straight to its top, little stays idle.
    step(&cfg, &st, 3, 95, cf_dk_from_c(50), want);
    CHECK(want[CF_BIG] == 7 && want[CF_LITTLE] == 0, "jump: %u %u", want[0], want[1]);

    // Moderate load at 1800: 50% of 1800 needs 1286 MHz at 70% -> 1416.
    step(&cfg, &st, 3, 50, cf_dk_from_c(50), want);
    step(&cfg, &st, 3, 50, cf_dk_from_c(50), want);
    CHECK(want[CF_BIG] == 7, "hysteresis holds for two ticks");
    step(&cfg, &st, 3, 50, cf_dk_from_c(50), want);
    CHECK(want[CF_BIG] == 5, "then 1416 MHz: %u", want[CF_BIG]);

    // Rising load steps up immediately: 60% of 1416 needs 1214 -> stays;
    // 80% of 1416 needs 1619 -> 1800.
    step(&cfg, &st, 3, 60, cf_dk_from_c(50), want);
    CHECK(want[CF_BIG] == 5, "60%% at 1416 holds: %u", want[CF_BIG]);
    step(&cfg, &st, 3, 80, cf_dk_from_c(50), want);
    CHECK(want[CF_BIG] == 7, "80%% at 1416 goes to 1800: %u", want[CF_BIG]);

    // Down window picks the highest target seen: 10%, 40%, 10% at 1800.
    step(&cfg, &st, 3, 10, cf_dk_from_c(50), want);
    step(&cfg, &st, 3, 40, cf_dk_from_c(50), want);
    step(&cfg, &st, 3, 10, cf_dk_from_c(50), want);
    CHECK(want[CF_BIG] == cf_idx_for_mhz(CF_BIG, 1200) - 0 || want[CF_BIG] == 4,
          "40%% of 1800 needs 1029 -> 1200 (idx 4): %u", want[CF_BIG]);

    // Thermal: 86 C caps at 1416 even at full load, drops at once.
    st.idx[CF_BIG] = 7;
    step(&cfg, &st, 3, 100, cf_dk_from_c(86), want);
    CHECK(st.thermal_level == 1 && want[CF_BIG] == 5, "warm cap: level %u idx %u", st.thermal_level, want[CF_BIG]);
    step(&cfg, &st, 3, 100, cf_dk_from_c(96), want);
    CHECK(st.thermal_level == 2 && want[CF_BIG] == 3, "hot cap 1008: level %u idx %u", st.thermal_level, want[CF_BIG]);
    step(&cfg, &st, 3, 100, cf_dk_from_c(90), want);
    CHECK(st.thermal_level == 1 && want[CF_BIG] == 5, "back to warm at 90 C: level %u idx %u", st.thermal_level, want[CF_BIG]);
    step(&cfg, &st, 3, 100, cf_dk_from_c(82), want);
    CHECK(st.thermal_level == 1, "82 C is above release: stays warm");
    step(&cfg, &st, 3, 100, cf_dk_from_c(79), want);
    CHECK(st.thermal_level == 0 && want[CF_BIG] == 7, "released below 80 C: level %u idx %u", st.thermal_level, want[CF_BIG]);
    step(&cfg, &st, 3, 100, 0, want);
    CHECK(st.thermal_level == 0, "unknown temperature keeps the level");

    // Loads above 100 are treated as 100; min/max respected.
    cfg.min_idx[CF_LITTLE] = 2;
    st.idx[CF_LITTLE] = 2;
    step(&cfg, &st, 0, 0, cf_dk_from_c(40), want);
    step(&cfg, &st, 0, 0, cf_dk_from_c(40), want);
    step(&cfg, &st, 0, 0, cf_dk_from_c(40), want);
    CHECK(want[CF_LITTLE] == 2, "min index respected: %u", want[CF_LITTLE]);
    step(&cfg, &st, 250, 0, cf_dk_from_c(40), want);
    CHECK(want[CF_LITTLE] == 7, "load clamp + jump: %u", want[CF_LITTLE]);

    // SCMI framing: CLOCK_RATE_SET for SCMI_ARMCLK_B at 1608 MHz.
    uint32_t hdr = cf_scmi_header(CF_SCMI_PROTO_CLOCK, CF_SCMI_CLOCK_RATE_SET, 3);
    CHECK(hdr == (0x05u | (0x14u << 10) | (3u << 18)), "header 0x%08x", hdr);
    uint32_t words[8], payload[4] = { 0, 11, 1608000000u, 0 };
    uint32_t n = cf_smt_compose(words, hdr, payload, 4);
    CHECK(n == 7 && words[0] == 0 && words[1] == 20 && words[2] == hdr && words[4] == 11 && words[5] == 1608000000u,
          "SMT layout n=%u len=%u", n, words[1]);

    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
