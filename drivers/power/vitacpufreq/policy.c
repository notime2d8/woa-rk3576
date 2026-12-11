// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "policy.h"

// The voltages Android (Rockchip 6.1 kernel) runs the RG Vita Pro's CPU at,
// read over adb on 2026-12-07 from /sys/kernel/debug/opp (the kernel's rows
// for the chip's measured levels: A53 pvtm-volt-sel 6, A72 5). The points
// above 1800 MHz (1.0.0.5) are used only with the HighSpeeds parameter set:
// they run hotter, and without it the top stays 1800 MHz (cf_max_idx).
// Until 1.0.0.3 this was mainline's table plus a 25 mV margin, with 850 mV
// at 1800 MHz.
static const cf_opp opp_little[] = {
    { 408, 712500 }, { 600, 712500 }, { 816, 712500 }, { 1008, 712500 }, { 1200, 712500 },
    { 1416, 712500 }, { 1608, 750000 }, { 1800, 812500 }, { 2016, 875000 },
};
static const cf_opp opp_big[] = {
    { 408, 712500 }, { 600, 712500 }, { 816, 712500 }, { 1008, 712500 }, { 1200, 712500 },
    { 1416, 712500 }, { 1608, 725000 }, { 1800, 775000 }, { 2016, 837500 }, { 2208, 900000 },
};

const cf_table cf_tables[CF_CLUSTERS] = {
    { opp_little, sizeof(opp_little) / sizeof(opp_little[0]) },
    { opp_big, sizeof(opp_big) / sizeof(opp_big[0]) },
};

// The GPU's points and voltages as Android has them on the RG Vita Pro
// (/sys/kernel/debug/opp/platform-27800000.gpu, read 2026-12-07; its devfreq
// offers 300 to 900 MHz and no 950).
static const cf_opp opp_gpu[] = {
    { 300, 712500 }, { 400, 712500 }, { 500, 712500 }, { 600, 712500 }, { 700, 712500 },
    { 800, 750000 }, { 900, 812500 },
};
const cf_table cf_gpu_table = { opp_gpu, sizeof(opp_gpu) / sizeof(opp_gpu[0]) };

uint32_t cf_gpu_idx_for_mhz(uint32_t mhz)
{
    uint32_t best = CF_GPU_NONE;
    for (uint32_t i = 0; i < cf_gpu_table.count; ++i) {
        if (opp_gpu[i].mhz <= mhz) {
            best = i;
        }
    }
    return best;
}

uint32_t cf_gpu_next_cap(const cf_config *cfg, uint32_t cap, uint32_t want, uint32_t thermal_level,
                         uint32_t temp_dk, uint32_t *secs)
{
    if (cap > want) {
        cap = want;
    }
    if (thermal_level >= 2) {
        *secs = 0;
        return 0;
    }
    if (temp_dk == 0) {
        return cap;
    }
    if (temp_dk + 30 >= cfg->warm_dk) {
        // Before the CPU's warm cap only the speeds above the usual 700 MHz give way;
        // warm goes on down to 600 (1.0.0.10: 82 C from the CPU alone took a 700 MHz GPU to 300).
        uint32_t floor = thermal_level >= 1 ? 3u : 4u;
        if (++*secs >= CF_GPU_DOWN_S) {
            *secs = 0;
            cap = cap > floor ? cap - 1 : cap;
        }
    } else if (temp_dk < cfg->release_dk) {
        if (cap < want && ++*secs >= CF_GPU_UP_S) {
            *secs = 0;
            ++cap;
        }
    } else {
        *secs = 0;
    }
    return cap;
}

uint32_t cf_gpu_scale(uint32_t cur, uint32_t cap, uint32_t min, uint32_t busy_pct, cf_gpu_scale_state *s)
{
    if (cap >= cf_gpu_table.count) {
        cap = cf_gpu_table.count - 1;
    }
    if (min > cap) {
        min = cap;
    }
    if (cur > cap || cur < min || busy_pct >= CF_GPU_UP_PCT) {
        s->down_count = 0;
        return cur < min ? min : cap;
    }
    uint32_t need = opp_gpu[cur].mhz * busy_pct / CF_GPU_TARGET_PCT, t = min;
    while (t < cur && opp_gpu[t].mhz < need) {
        ++t;
    }
    if (t >= cur) {
        s->down_count = 0;
        if (busy_pct > CF_GPU_TARGET_PCT) {
            // Up to the lowest point that has the time (need above cur's rate).
            while (t < cap && opp_gpu[t].mhz < need) {
                ++t;
            }
        }
        return t > cap ? cap : t;
    }
    if (s->down_count == 0 || t > s->down_target) {
        s->down_target = t;
    }
    if (++s->down_count >= CF_GPU_DOWN_SAMPLES) {
        s->down_count = 0;
        return s->down_target;
    }
    return cur;
}

uint32_t cf_gpu_nearest_mhz(uint32_t mhz);

uint32_t cf_gpu_handback_mhz(uint32_t found_mhz)
{
    uint32_t mhz = cf_gpu_nearest_mhz(found_mhz);
    return mhz < 700 ? 700 : mhz;
}

uint32_t cf_gpu_nearest_mhz(uint32_t mhz)
{
    uint32_t best = opp_gpu[0].mhz;
    for (uint32_t i = 1; i < cf_gpu_table.count; ++i) {
        uint32_t d = opp_gpu[i].mhz > mhz ? opp_gpu[i].mhz - mhz : mhz - opp_gpu[i].mhz;
        uint32_t b = best > mhz ? best - mhz : mhz - best;
        if (d < b) {
            best = opp_gpu[i].mhz;
        }
    }
    return best;
}

uint32_t cf_vsel_for_uv(uint32_t uv)
{
    if (uv <= CF_VSEL_BASE_UV) {
        return 0;
    }
    uint32_t sel = (uv - CF_VSEL_BASE_UV + CF_VSEL_STEP_UV - 1) / CF_VSEL_STEP_UV;
    return sel > CF_VSEL_MAX ? CF_VSEL_MAX : sel;
}

uint32_t cf_uv_for_vsel(uint32_t vsel)
{
    if (vsel > CF_VSEL_MAX) {
        vsel = CF_VSEL_MAX;
    }
    return CF_VSEL_BASE_UV + vsel * CF_VSEL_STEP_UV;
}

uint32_t cf_rail_uv(const cf_config *cfg, int cluster, uint32_t idx)
{
    const cf_table *t = &cf_tables[cluster];
    if (idx >= t->count) {
        idx = t->count - 1;
    }
    uint32_t uv = t->opp[idx].uv + cfg->margin_uv;
    uv = cf_uv_for_vsel(cf_vsel_for_uv(uv));   // round up to a real step
    return uv > CF_RAIL_MAX_UV ? CF_RAIL_MAX_UV : uv;
}

uint32_t cf_ramp_us(uint32_t from_uv, uint32_t to_uv)
{
    if (to_uv <= from_uv) {
        return 0;
    }
    // Slowest ramp the RK806 can be set to, plus a fixed 1 ms margin,
    // as CpuMaxFreq.c waits.
    return (to_uv - from_uv + CF_RAMP_UV_PER_US - 1) / CF_RAMP_UV_PER_US + 1000;
}

uint32_t cf_idx_for_mhz(int cluster, uint32_t mhz)
{
    const cf_table *t = &cf_tables[cluster];
    uint32_t best = 0;
    for (uint32_t i = 0; i < t->count; ++i) {
        if (t->opp[i].mhz <= mhz) {
            best = i;
        }
    }
    return best;
}

uint32_t cf_max_idx(int cluster, uint32_t max_mhz, bool high_speeds)
{
    if (max_mhz == 0 || (!high_speeds && max_mhz > CF_NORMAL_MAX_MHZ)) {
        max_mhz = CF_NORMAL_MAX_MHZ;
    }
    return cf_idx_for_mhz(cluster, max_mhz);
}

uint32_t cf_dk_from_c(int32_t celsius)
{
    return (uint32_t)(2732 + celsius * 10);
}

void cf_default_config(cf_config *cfg, bool top_allowed)
{
    cfg->target_load_pct = 70;
    cfg->jump_load_pct = 85;
    cfg->down_ticks = 3;
    cfg->margin_uv = 0;
    for (int c = 0; c < CF_CLUSTERS; ++c) {
        cfg->min_idx[c] = 0;
        // 1800 MHz. top_allowed (the firmware's VitaCpuTopOpp, always 0 on
        // the Vita Pro) does not raise it; HighSpeeds with MaxMhzLittle /
        // MaxMhzBig does (cf_max_idx).
        (void)top_allowed;
        cfg->max_idx[c] = cf_max_idx(c, 0, false);
        cfg->warm_cap_idx[c] = cf_idx_for_mhz(c, 1416);
        cfg->hot_cap_idx[c] = cf_idx_for_mhz(c, 1008);
    }
    cfg->warm_dk = cf_dk_from_c(85);
    cfg->hot_dk = cf_dk_from_c(95);
    cfg->release_dk = cf_dk_from_c(80);
}

static void update_thermal(const cf_config *cfg, cf_state *st, uint32_t temp_dk)
{
    if (temp_dk == 0) {
        return;   // no reading: keep the current level
    }
    if (temp_dk >= cfg->hot_dk) {
        st->thermal_level = 2;
    } else if (temp_dk >= cfg->warm_dk) {
        st->thermal_level = st->thermal_level == 2 ? 2 : 1;
        if (st->thermal_level == 2 && temp_dk < cfg->hot_dk - 30) {
            st->thermal_level = 1;   // 3 C below hot: back to warm
        }
    } else if (temp_dk < cfg->release_dk) {
        st->thermal_level = 0;
    } else if (st->thermal_level == 2) {
        st->thermal_level = 1;       // between release and warm: at most warm
    }
}

void cf_step(const cf_config *cfg, cf_state *st, const uint32_t load_pct[CF_CLUSTERS],
             uint32_t temp_dk, uint32_t want[CF_CLUSTERS])
{
    update_thermal(cfg, st, temp_dk);
    for (int c = 0; c < CF_CLUSTERS; ++c) {
        const cf_table *t = &cf_tables[c];
        uint32_t lo = cfg->min_idx[c];
        uint32_t hi = cfg->max_idx[c] < t->count ? cfg->max_idx[c] : t->count - 1;
        if (st->thermal_level == 2 && cfg->hot_cap_idx[c] < hi) {
            hi = cfg->hot_cap_idx[c];
        } else if (st->thermal_level == 1 && cfg->warm_cap_idx[c] < hi) {
            hi = cfg->warm_cap_idx[c];
        }
        if (lo > hi) {
            lo = hi;
        }
        uint32_t cur = st->idx[c];
        uint32_t load = load_pct[c] > 100 ? 100 : load_pct[c];
        uint32_t target;
        if (load >= cfg->jump_load_pct) {
            target = hi;
        } else {
            // Lowest rate that would run this load at target_load_pct busy.
            uint64_t need = (uint64_t)t->opp[cur < t->count ? cur : t->count - 1].mhz * load;
            need = (need + cfg->target_load_pct - 1) / cfg->target_load_pct;
            target = hi;
            for (uint32_t i = lo; i <= hi; ++i) {
                if (t->opp[i].mhz >= need) {
                    target = i;
                    break;
                }
            }
        }
        if (target < lo) {
            target = lo;
        }

        if (cur > hi) {
            // Thermal or configured cap: drop at once.
            want[c] = hi;
            st->lower_count[c] = 0;
        } else if (target > cur) {
            want[c] = target;          // up at once
            st->lower_count[c] = 0;
        } else if (target < cur) {
            // Down only after down_ticks quieter samples, to the highest of
            // the targets seen meanwhile.
            if (st->lower_count[c] == 0 || target > st->lower_target[c]) {
                st->lower_target[c] = target;
            }
            if (++st->lower_count[c] >= cfg->down_ticks) {
                want[c] = st->lower_target[c];
                st->lower_count[c] = 0;
            } else {
                want[c] = cur;
            }
        } else {
            want[c] = cur;
            st->lower_count[c] = 0;
        }
    }
}

uint32_t cf_scmi_header(uint32_t protocol, uint32_t message, uint32_t token)
{
    // SCMI message header: id [7:0], type [9:8] (0 = command),
    // protocol [17:10], token [27:18].
    return (message & 0xFFu) | ((protocol & 0xFFu) << 10) | ((token & 0x3FFu) << 18);
}

uint32_t cf_smt_compose(uint32_t *words, uint32_t header, const uint32_t *payload, uint32_t payload_words)
{
    // words[0] = flags (0x10), [1] = length (0x14), [2] = header (0x18),
    // then the payload from 0x1C. Length counts the header and payload.
    words[0] = 0;                                   // polled, no completion interrupt
    words[1] = 4 + 4 * payload_words;
    words[2] = header;
    for (uint32_t i = 0; i < payload_words; ++i) {
        words[3 + i] = payload[i];
    }
    return 3 + payload_words;
}
