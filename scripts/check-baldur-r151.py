#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host ASan+UBSan verification for R151 freestanding protocol & state machines.

Tests the REAL production sources directly (no duplicated logic):
  1. package/BaldurPlatformIpc/BaldurScmiCpufreqProto.c (CPU Joint DVFS + per-cluster T1)
  2. package/BaldurUsbDp/BaldurBatteryProtocol.h        (PD DEF-PD-01..06 + fast-restore)
  3. package/BaldurAudio/wuji_aw88480_proto.c           (AW882xx 0x2308 SmartPA + ext I2C)
  4. package/BaldurA840/BaldurA840Core.c                (R67 GPUSS smoothing + TSENS5 DDR)
"""
import argparse
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

CPUFREQ_TEST = r"""
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "BaldurScmiCpufreqProto.h"

static void init_domains(struct wuji_scmi_domain doms[WUJI_SCMI_MAX_DOMAINS]) {
    memset(doms, 0, sizeof(struct wuji_scmi_domain) * WUJI_SCMI_MAX_DOMAINS);
    for (uint32_t d = 0; d < 2; ++d) {
        doms[d].domain_id = d;
        doms[d].opp_count = 20;
        for (uint32_t i = 0; i < 20; ++i) {
            doms[d].opp_perf[i] = 100 + i * 10;
            doms[d].opp_mhz[i]  = (d == 0 ? 1000 : 1200) + i * 150;
        }
        doms[d].cur_idx = 0;
    }
}

int main(void) {
    struct wuji_scmi_domain doms[WUJI_SCMI_MAX_DOMAINS];
    init_domains(doms);
    struct wuji_cpufreq_gov g;
    uint32_t out[WUJI_SCMI_MAX_DOMAINS] = {0, 0};
    uint16_t busy_hi[2] = {900, 900};
    uint16_t busy_mid[2] = {300, 300};
    uint16_t busy_idle[2] = {0, 0};

    /* 1. Default policy=0: legacy global Tier 1 caps BOTH dom0 and dom1 when hottest >= 70C */
    wuji_cpufreq_gov_init(&g, 3, doms, 2);
    assert(g.joint_policy == 0U);
    g.dom_temp_dc[0] = 600;
    g.dom_temp_dc[1] = 720;
    wuji_cpufreq_gov_step_ex(&g, doms, 2, 1000, 0, 0, 720, WUJI_THERM_VALID, busy_hi, out);
    assert(g.therm_tier == 1U);
    assert(g.dom_tier[0] == 1U && g.dom_tier[1] == 1U);
    assert(out[0] < g.max_idx[0] && out[1] < g.max_idx[1]);

    /* 2. Per-cluster Tier 1 (bit 0): dom1 hot (72C), dom0 cool (60C) -> dom0 stays Tier 0! */
    wuji_cpufreq_gov_init(&g, 3, doms, 2);
    g.joint_policy = WUJI_CPU_JOINT_PER_CLUSTER_T1;
    g.dom_temp_dc[0] = 600;
    g.dom_temp_dc[1] = 720;
    wuji_cpufreq_gov_step_ex(&g, doms, 2, 1000, 0, 0, 720, WUJI_THERM_VALID, busy_hi, out);
    assert(g.therm_tier == 1U);
    assert(g.dom_tier[1] == 1U);
    assert(g.dom_tier[0] == 0U); /* sibling 72.0 - 6.0 = 66.0 < 70.0 */
    assert(out[0] == g.max_idx[0]);
    assert(out[1] < g.max_idx[1]);

    /* 2b. Sibling coupling (-6.0 C): dom1 at 75.5C -> eff_dc[0]=69.5C (still T0); dom1 at 76.0C -> global T2 hard wall */
    g.dom_temp_dc[0] = 600;
    g.dom_temp_dc[1] = 755;
    wuji_cpufreq_gov_step_ex(&g, doms, 2, 1100, 0, 0, 755, WUJI_THERM_VALID, busy_hi, out);
    assert(g.therm_tier == 1U && g.dom_tier[0] == 0U && g.dom_tier[1] == 1U);

    g.dom_temp_dc[0] = 600;
    g.dom_temp_dc[1] = 760;
    wuji_cpufreq_gov_step_ex(&g, doms, 2, 1200, 0, 0, 760, WUJI_THERM_VALID, busy_hi, out);
    assert(g.therm_tier == 2U && g.dom_tier[0] == 2U && g.dom_tier[1] == 2U);

    /* 2c. Per-domain R95 dom_hold_cool prevents dom1 from relaxing below Tier 1 */
    wuji_cpufreq_gov_init(&g, 3, doms, 2);
    g.joint_policy = WUJI_CPU_JOINT_PER_CLUSTER_T1;
    g.dom_temp_dc[0] = 600;
    g.dom_temp_dc[1] = 710;
    wuji_cpufreq_gov_step_ex(&g, doms, 2, 2000, 0, 0, 710, WUJI_THERM_VALID, busy_hi, out);
    assert(g.dom_tier[1] == 1U);
    g.dom_temp_dc[1] = 650;
    g.dom_hold_cool[1] = 1U;
    wuji_cpufreq_gov_step_ex(&g, doms, 2, 2100, 0, 0, 650, WUJI_THERM_VALID, busy_hi, out);
    assert(g.dom_tier[1] == 1U);
    g.dom_hold_cool[1] = 0U;
    wuji_cpufreq_gov_step_ex(&g, doms, 2, 2200, 0, 0, 650, WUJI_THERM_VALID, busy_hi, out);
    assert(g.dom_tier[1] == 0U);

    /* 2d. Emergency / Limited / unmeasured are always hard walls */
    g.dom_temp_dc[0] = 500;
    g.dom_temp_dc[1] = 500;
    wuji_cpufreq_gov_step_ex(&g, doms, 2, 2300, 0, 0, 500, WUJI_THERM_VALID | WUJI_THERM_EMERGENCY, busy_hi, out);
    assert(g.therm_tier == 3U && g.dom_tier[0] == 3U && g.dom_tier[1] == 3U);

    /* 3. Display activity boost (bit 1): smooth ramp at busy=300 (>=60%/50%) and full at busy=500 (>=65%/60%) */
    wuji_cpufreq_gov_init(&g, 3, doms, 2);
    g.joint_policy = WUJI_CPU_JOINT_DISP_BOOST;
    g.dom_temp_dc[0] = 500; g.dom_temp_dc[1] = 500;
    wuji_cpufreq_gov_step_ex(&g, doms, 2, 3000, 0, 0, 500, WUJI_THERM_VALID | WUJI_THERM_EXT_ACTIVE, busy_mid, out);
    assert(out[0] >= (g.max_idx[0] * 60U) / 100U);
    assert(out[1] >= (g.max_idx[1] * 50U) / 100U);
    uint16_t busy_500[2] = {500, 500};
    wuji_cpufreq_gov_step_ex(&g, doms, 2, 3020, 0, 0, 500, WUJI_THERM_VALID | WUJI_THERM_EXT_ACTIVE, busy_500, out);
    assert(out[0] >= (g.max_idx[0] * 65U) / 100U);
    assert(out[1] >= (g.max_idx[1] * 60U) / 100U);

    /* Idle busy=0 + no touch -> no display boost pin */
    wuji_cpufreq_gov_init(&g, 3, doms, 2);
    g.joint_policy = WUJI_CPU_JOINT_DISP_BOOST;
    wuji_cpufreq_gov_step_ex(&g, doms, 2, 4000, 0, 0, 500, WUJI_THERM_VALID | WUJI_THERM_EXT_ACTIVE, busy_idle, out);
    assert(out[0] < (g.max_idx[0] * 65U) / 100U);

    /* Screen off clears display hold and ignores busy */
    wuji_cpufreq_gov_step_ex(&g, doms, 2, 4050, 0, 0, 500, WUJI_THERM_VALID | WUJI_THERM_SCREEN_OFF | WUJI_THERM_EXT_ACTIVE, busy_hi, out);
    assert(g.disp_hold_until_ms == 0ULL && g.ext_hold_until_ms == 0ULL);

    puts("PASS CPUFREQ Joint DVFS (legacy, per-cluster T1, -6C sibling, T2/T3 wall, dom_hold_cool, disp boost, screen_off)");
    return 0;
}
"""

BATTERY_TEST = r"""
#include <cassert>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "BaldurBatteryProtocol.h"

static void set_base(BaldurBatteryProtocol &p, int fcc, int max_fcc, int temp, int ma, int uv, int adapter) {
    p.valid = (1u << BaldurBatteryProtocol::Count) - 1u;
    p.raw[BaldurBatteryProtocol::Capacity]    = 8000u;
    p.raw[BaldurBatteryProtocol::Status]      = 1u; /* charging */
    p.raw[BaldurBatteryProtocol::Online]      = 1u;
    p.raw[BaldurBatteryProtocol::Voltage]     = 4200000u;
    p.raw[BaldurBatteryProtocol::Current]     = uint32_t(-ma * 1000);
    p.raw[BaldurBatteryProtocol::Temperature] = uint32_t(temp);
    p.raw[BaldurBatteryProtocol::UsbVoltage]  = uint32_t(uv);
    p.raw[BaldurBatteryProtocol::UsbCurrent]  = 3000000u;
    p.raw[BaldurBatteryProtocol::UsbType]     = 1u;
    p.raw[BaldurBatteryProtocol::Adapter]     = uint32_t(adapter);
    p.raw[BaldurBatteryProtocol::Maximum]     = uint32_t(max_fcc);
    p.raw[BaldurBatteryProtocol::Limit]       = uint32_t(fcc);
    p.percent    = 80;
    p.charging   = 1;
    p.external   = 1;
    p.millivolts = 4200;
    p.milliamps  = ma;
}

static int dummy_send(const void *, uint32_t) { return 0; }

int main() {
    /* 1. DEF-PD-01: hot-reset orphan 100 mA FCC automatically recovered to firmware max */
    {
        BaldurBatteryProtocol p = {};
        p.enabled = true;
        p.path = 1;
        set_base(p, 100000, 5000000, 3000, 0, 9000000, 8);
        const char *st = p.policy();
        assert(strcmp(st, "restoring") == 0);
        assert(p.bootChecked);
        assert(p.saved == 5000000u);
        assert(p.pending == 5000000u);
    }

    /* 2. DEF-PD-02: JEITA lowered max clamps restore target */
    {
        BaldurBatteryProtocol p = {};
        p.enabled = true;
        p.path = 1;
        p.ownerPath = 1;
        p.bootChecked = true;
        p.saved = 5000000u;
        p.restoring = true;
        set_base(p, 100000, 3200000, 4400, 0, 9000000, 8);
        const char *st = p.policy();
        assert(strcmp(st, "restoring") == 0);
        assert(p.pending == 3200000u);
    }

    /* 3. Fast-restore on heavy discharge (<-500 mA) triggers in 1 poll + exponential cooldown */
    {
        BaldurBatteryProtocol p = {};
        p.enabled = true;
        p.path = 1;
        p.ownerPath = 1;
        p.bootChecked = true;
        p.saved = 5000000u;
        set_base(p, 100000, 5000000, 3000, -600, 9000000, 8);
        const char *st = p.policy();
        assert(strcmp(st, "restoring") == 0);
        assert(p.deficit == 3u && p.deficitTrips == 1u && p.cooldown == 12u);
        assert(p.pending == 5000000u);
    }

    /* 4. 3 deficit trips -> adapter-weak latch until sink changes */
    {
        BaldurBatteryProtocol p = {};
        p.enabled = true;
        p.path = 1;
        p.bootChecked = true;
        p.deficitTrips = 3u;
        set_base(p, 5000000, 5000000, 3000, 1200, 9000000, 8);
        assert(strcmp(p.policy(), "adapter-weak") == 0);
        assert(p.pending == 0u);
        /* Sink change clears deficitTrips */
        p.tick(1, dummy_send, true, 2u);
        assert(p.deficitTrips == 0u);
    }

    /* 5. Dual PD sinks (path == 3) rejected as no-fast-pd and forces restore if held */
    {
        BaldurBatteryProtocol p = {};
        p.enabled = true;
        p.path = 3;
        p.bootChecked = true;
        set_base(p, 5000000, 5000000, 3000, 1200, 9000000, 8);
        assert(strcmp(p.policy(), "no-fast-pd") == 0);
        p.saved = 5000000u;
        p.ownerPath = 1u;
        set_base(p, 100000, 5000000, 3000, 0, 9000000, 8);
        assert(strcmp(p.policy(), "restoring") == 0);
    }

    puts("PASS BATTERY PD Protocol (DEF-PD-01 orphan recovery, DEF-PD-02 JEITA clamp, <-500mA fast-restore, adapter-weak, sinks==3)");
    return 0;
}
"""

AUDIO_TEST = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "wuji_aw88480_proto.h"

/* Assert that external I2C4 routing never touches direct GENI SE4 / GCC_52008 fallback */
volatile uint32_t baldur_gcc_52008_owner = 0U;
int wuji_geni_i2c_init(struct wuji_geni_i2c *g) {
    (void)g; abort();
}
int wuji_geni_i2c_set_bus_khz(struct wuji_geni_i2c *i2c, uint32_t khz) {
    (void)i2c; (void)khz; abort();
}
int wuji_geni_i2c_write(struct wuji_geni_i2c *i2c, uint8_t addr, const uint8_t *tx, size_t len) {
    (void)i2c; (void)addr; (void)tx; (void)len; abort();
}
int wuji_geni_i2c_write_read(struct wuji_geni_i2c *i2c, uint8_t addr,
                             const uint8_t *tx, size_t tx_len, uint8_t *rx, size_t rx_len) {
    (void)i2c; (void)addr; (void)tx; (void)tx_len; (void)rx; (void)rx_len; abort();
}

struct mock_pa {
    uint16_t regs[2][256];
    unsigned ext_ensures, ext_reads, ext_writes;
    uint32_t tlmm_io[2];
};

static int pa_idx(uint8_t addr) {
    if (addr == WUJI_AW88480_ADDR_LEFT)  return 0;
    if (addr == WUJI_AW88480_ADDR_RIGHT) return 1;
    return -1;
}

static int mock_ensure(void *ctx, uint32_t khz) {
    struct mock_pa *m = (struct mock_pa *)ctx;
    assert(khz == 400U);
    m->ext_ensures++;
    return 0;
}

static int mock_r16(void *ctx, uint8_t addr, uint8_t reg, uint16_t *out) {
    struct mock_pa *m = (struct mock_pa *)ctx;
    int idx = pa_idx(addr);
    assert(idx >= 0);
    m->ext_reads++;
    if (reg == WUJI_AW88480_REG_ID) {
        *out = WUJI_AW88480_CHIP_ID;
        return 0;
    }
    if (reg == WUJI_AW88480_REG_SYSST) {
        *out = WUJI_AW88480_SYSST_FULL_READY;
        return 0;
    }
    *out = m->regs[idx][reg];
    return 0;
}

static int mock_w16(void *ctx, uint8_t addr, uint8_t reg, uint16_t val) {
    struct mock_pa *m = (struct mock_pa *)ctx;
    int idx = pa_idx(addr);
    assert(idx >= 0);
    m->ext_writes++;
    m->regs[idx][reg] = val;
    return 0;
}

static void mock_delay(void *ctx, uint32_t us) { (void)ctx; (void)us; }

static uint32_t rst_rd(void *ctx, uint32_t off) {
    uint32_t *slot = (uint32_t *)ctx;
    return (off == WUJI_AUD_TLMM_IO_OFF) ? *slot : 0U;
}
static void rst_wr(void *ctx, uint32_t off, uint32_t val) {
    uint32_t *slot = (uint32_t *)ctx;
    if (off == WUJI_AUD_TLMM_IO_OFF) *slot = val;
}

int main(void) {
    /* Hardware invariants (TB323FU) */
    assert(WUJI_AW88480_ADDR_LEFT  == 0x34U);
    assert(WUJI_AW88480_ADDR_RIGHT == 0x37U);
    assert(WUJI_AW88480_CHIP_ID    == 0x2308U);
    assert(WUJI_AUD_GPIO_RST_L     == 114U);
    assert(WUJI_AUD_GPIO_RST_R     == 71U);
    assert(WUJI_AUD_TLMM_PA        == 0x0F100000ULL);
    assert(WUJI_AW88480_MIN_ATTEN_CAP == 48U);

    /* Safety attenuation floor & volume curve */
    assert(wuji_aw88480_clamp_atten(0U)   == 48U);
    assert(wuji_aw88480_clamp_atten(47U)  == 48U);
    assert(wuji_aw88480_clamp_atten(48U)  == 48U);
    assert(wuji_aw88480_clamp_atten(9999U)== WUJI_AW88480_VOL_MUTE);
    assert(wuji_aw88480_vol_pct_to_atten(0U)   == WUJI_AW88480_VOL_MUTE);
    assert(wuji_aw88480_vol_pct_to_atten(100U) == 48U);

    /* External I2C4 orchestrator bring-up, start, volume/mute, stop */
    struct mock_pa m;
    memset(&m, 0, sizeof(m));
    struct wuji_aw88480_hw hw;
    struct wuji_aw88480_hw_ops ops;
    memset(&ops, 0, sizeof(ops));
    ops.tlmm_rst_l.ctx  = &m.tlmm_io[0]; ops.tlmm_rst_l.rd32 = rst_rd; ops.tlmm_rst_l.wr32 = rst_wr;
    ops.tlmm_rst_r.ctx  = &m.tlmm_io[1]; ops.tlmm_rst_r.rd32 = rst_rd; ops.tlmm_rst_r.wr32 = rst_wr;
    ops.delay_us        = mock_delay;
    ops.ext_i2c_ctx     = &m;
    ops.ext_i2c_ensure  = mock_ensure;
    ops.ext_reg_read16  = mock_r16;
    ops.ext_reg_write16 = mock_w16;

    wuji_aw88480_hw_init_struct(&hw, &ops);
    assert(wuji_aw88480_hw_bringup(&hw, false, NULL, 0, 32U) == 0);
    assert(hw.ext_i2c_active);
    assert(hw.ready_mask == WUJI_AUD_CH_BOTH);
    assert(m.ext_ensures >= 1U && m.ext_reads >= 2U && m.ext_writes >= 4U);
    assert((m.tlmm_io[0] & WUJI_AUD_TLMM_IO_OUT_BIT) != 0U);
    assert((m.tlmm_io[1] & WUJI_AUD_TLMM_IO_OUT_BIT) != 0U);

    assert(wuji_aw88480_hw_start_amps(&hw) == 0);
    assert(hw.left.state == WUJI_AW88480_ST_RUNNING && hw.right.state == WUJI_AW88480_ST_RUNNING);
    assert(wuji_aw88480_hw_set_volume(&hw, 100U) == 0);
    assert(hw.left.cur_atten == 48U && hw.right.cur_atten == 48U);
    assert(wuji_aw88480_hw_set_mute(&hw, true) == 0);
    assert(hw.muted && (m.regs[0][WUJI_AW88480_REG_SYSCTRL] & WUJI_AW88480_SYSCTRL_HMUTE));
    assert(wuji_aw88480_hw_stop_amps(&hw) == 0);
    assert((m.regs[0][WUJI_AW88480_REG_SYSCTRL] & WUJI_AW88480_SYSCTRL_PWDN) != 0U);

    puts("PASS AUDIO AW88480/0x2308 SmartPA (TB323FU pins, ext I2C4 routing, -6 dB safety clamp, start/mute/stop)");
    return 0;
}
"""

GPUSS_HOST = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define MIN(a,b) ((a)<(b)?(a):(b))
#define MAX(a,b) ((a)>(b)?(a):(b))
#define SYSCTL_HANDLER_ARGS (void *oidp, void *arg1, int arg2, struct sysctl_req *req)
#define SYSCTL_PROC(...)
#define VM_PROT_READ 1
struct sysctl_req { void *newptr; size_t newlen; };
static int sysctl_io_number(struct sysctl_req *req, int val, size_t sz, int *out, int *chg) {
    (void)req; (void)sz; *out = val; *chg = 0; return 0;
}
typedef uintptr_t vm_offset_t;

static volatile uint32_t baldur_screen_state;
static uint32_t gpu_bw_policy;
#define GPU_BW_POLICY_DDR_DECOUPLE (1u << 1)

static const struct { uint32_t hz, level; } gpu_opps[] = {
    { 160000000, 0x32 }, { 191000000, 0x33 }, { 222000000, 0x34 }, { 282000000, 0x36 },
    { 342000000, 0x38 }, { 382000000, 0x3c }, { 422000000, 0x40 }, { 461000000, 0x4c },
    { 500000000, 0x50 }, { 578000000, 0x80 }, { 646000000, 0x90 }, { 726000000, 0xc0 },
    { 826000000, 0xe0 }, { 902000000, 0x100 }, { 1000000000, 0x180 }, { 1050000000, 0x1a0 },
    { 1100000000, 0x1b0 }, { 1200000000, 0x1c0 },
};

static uint32_t fake_tsens5[12];
static uint64_t fake_clock_ns = 1000000000ULL;
static int32_t fake_cpu_dc = 500;
static uint32_t fake_therm_settings = (70u << 8);

static uint64_t mach_absolute_time(void) { fake_clock_ns += 50000000ULL; return fake_clock_ns; }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *out) { *out = t; }
static vm_offset_t ml_io_map_with_prot(uint64_t pa, uint32_t sz, int prot) {
    (void)sz; (void)prot;
    assert(pa == 0x0c22e000ull);
    return (vm_offset_t)fake_tsens5;
}
static uint32_t gpu_rd(vm_offset_t base, uint32_t off) {
    assert(base == (vm_offset_t)fake_tsens5);
    assert(off >= 0xa0u && off < 0xa0u + 12u * 4u);
    return fake_tsens5[(off - 0xa0u) / 4u];
}
static uint32_t baldur_thermal_settings_fn(void) { return fake_therm_settings; }
static int32_t baldur_cpu_temp_dc_fn(void) { return fake_cpu_dc; }
static uint32_t (*baldur_thermal_settings)(void) = baldur_thermal_settings_fn;
static int32_t (*baldur_cpu_temp_dc)(void) = baldur_cpu_temp_dc_fn;
"""

GPUSS_TEST = r"""
static void set_gpuss_all(int32_t dc, unsigned valid_mask) {
    for (unsigned i = 0; i < 11; ++i) {
        fake_tsens5[i] = (valid_mask & (1u << i)) ? ((1u << 21) | ((uint32_t)dc & 0xfffu)) : 0u;
    }
}
static void set_ddr_ch11(int32_t dc, bool valid) {
    fake_tsens5[11] = valid ? ((1u << 21) | ((uint32_t)dc & 0xfffu)) : 0u;
}

int main(void) {
    (void)&gpuss_smooth_ctl;
    struct gpu_thermal_state s;
    memset(&s, 0, sizeof(s));
    const uint32_t top = (uint32_t)(sizeof(gpu_opps) / sizeof(gpu_opps[0]));

    /* Enable mode 2 GPUSS independent control + R67 smoothing + DDR ch11 polling */
    gpuss_request = 0x102u;
    gpuss_smooth_enabled = 1u;
    gpu_bw_policy = GPU_BW_POLICY_DDR_DECOUPLE;

    /* Tick 1 & 2: seed IIR at 65.0 C; DDR at 68.0 C -> cool */
    set_gpuss_all(650, GPUSS_ALL);
    set_ddr_ch11(680, true);
    gpu_thermal_sample(&s, top);
    gpu_thermal_sample(&s, top);
    assert(s.tier == 0u && s.filt_valid && s.filt_dc == 650);
    assert(s.ddr_valid && !s.ddr_hot);

    /* Single-tick spike to 71.0 C smoothed -> (3*650 + 710 + 2)/4 = 665 < 700 => NO Tier 1 chatter! */
    set_gpuss_all(710, GPUSS_ALL);
    gpu_thermal_sample(&s, top);
    assert(s.tier == 0u && s.filt_dc == 665);

    /* Sustained 72.0 C enters Tier 1 with 15-tick dwell */
    set_gpuss_all(720, GPUSS_ALL);
    for (int k = 0; k < 8 && s.tier == 0u; ++k) gpu_thermal_sample(&s, top);
    assert(s.tier == 1u && s.hold_ticks == 15u);

    /* Immediate cooling to 64.0 C MUST stay in Tier 1 during 15-tick dwell + 3-tick confirm */
    set_gpuss_all(640, GPUSS_ALL);
    for (int k = 0; k < 15; ++k) {
        gpu_thermal_sample(&s, top);
        assert(s.tier == 1u);
    }
    /* Incomplete (<11 ch) scan MUST NEVER relax Tier 1 */
    set_gpuss_all(600, GPUSS_ALL & ~(1u << 3));
    for (int k = 0; k < 5; ++k) {
        gpu_thermal_sample(&s, top);
        assert(s.tier == 1u);
    }
    /* Full 11-ch scan <= 67.0 C relaxes only after 3 consecutive cool ticks */
    set_gpuss_all(640, GPUSS_ALL);
    gpu_thermal_sample(&s, top); assert(s.tier == 1u && s.cool_streak == 1u);
    gpu_thermal_sample(&s, top); assert(s.tier == 1u && s.cool_streak == 2u);
    gpu_thermal_sample(&s, top); assert(s.tier == 0u && s.cool_streak == 0u);

    /* Safety invariant: raw peak >= 76.0 C escalates to Tier 2 with ZERO delay! */
    set_gpuss_all(765, GPUSS_ALL);
    gpu_thermal_sample(&s, top);
    assert(s.tier == 2u);

    /* Safety invariant: raw peak >= 82.0 C escalates to Tier 3 with ZERO delay! */
    set_gpuss_all(825, GPUSS_ALL);
    gpu_thermal_sample(&s, top);
    assert(s.tier == 3u);

    /* TSENS5 ch11 DDR hysteresis: >=70.0C sets ddr_hot, 68.0C stays hot, <=67.0C clears, invalid keeps fail-closed */
    set_gpuss_all(500, GPUSS_ALL);
    set_ddr_ch11(700, true); gpu_thermal_sample(&s, top); assert(s.ddr_valid && s.ddr_hot);
    set_ddr_ch11(680, true); gpu_thermal_sample(&s, top); assert(s.ddr_valid && s.ddr_hot);
    set_ddr_ch11(670, true); gpu_thermal_sample(&s, top); assert(s.ddr_valid && !s.ddr_hot);
    set_ddr_ch11(705, true); gpu_thermal_sample(&s, top); assert(s.ddr_hot);
    set_ddr_ch11(500, false); gpu_thermal_sample(&s, top); assert(!s.ddr_valid && s.ddr_hot);

    puts("PASS GPUSS R67 Smoothing & TSENS5 DDR (IIR, 15-tick dwell, 3-tick confirm, <11ch block, 0-delay T2/T3, DDR 70/67C)");
    return 0;
}
"""


def gpuss_source() -> str:
    core = (ROOT / "package/BaldurA840/BaldurA840Core.c").read_text(encoding="utf-8")
    a = core.index("#define GPUSS_ALL 0x7ffu")
    b = core.index("static uint32_t\ngpu_thermal_limit(", a)
    return GPUSS_HOST + core[a:b] + GPUSS_TEST


def run_test(name: str, compiler: str, std: str, sources: list[str], extra_flags: list[str], stdin_src: str | None = None):
    with tempfile.TemporaryDirectory(prefix=f"baldur-{name}-") as td:
        bin_path = Path(td) / name
        cmd = [compiler, std, "-O1", "-g", "-Wall", "-Wextra", "-Werror", *extra_flags, *sources, "-o", str(bin_path)]
        if stdin_src is not None:
            cmd[-2:-2] = ["-x", "c++" if compiler == "c++" else "c", "-"]
        subprocess.run(cmd, input=stdin_src, text=True if stdin_src is not None else False, check=True)
        subprocess.run([str(bin_path)], check=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--sanitize", action="store_true")
    args = ap.parse_args()
    san = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"] if args.sanitize else []

    # 1. CPU Joint DVFS
    with tempfile.TemporaryDirectory(prefix="baldur-cpufreq-") as td:
        main_c = Path(td) / "test_cpufreq.c"
        main_c.write_text(CPUFREQ_TEST, encoding="utf-8")
        run_test(
            "cpufreq", "cc", "-std=gnu11",
            [str(ROOT / "package/BaldurPlatformIpc/BaldurScmiCpufreqProto.c"), str(main_c)],
            [*san, "-I", str(ROOT / "package/BaldurPlatformIpc")],
        )

    # 2. Battery PD protocol
    run_test(
        "battery", "c++", "-std=c++17",
        [],
        [*san, "-I", str(ROOT / "package/BaldurUsbDp")],
        stdin_src=BATTERY_TEST,
    )

    # 3. Audio AW88480 / 0x2308 SmartPA
    with tempfile.TemporaryDirectory(prefix="baldur-audio-") as td:
        main_c = Path(td) / "test_audio.c"
        main_c.write_text(AUDIO_TEST, encoding="utf-8")
        run_test(
            "audio", "cc", "-std=gnu11",
            [
                str(ROOT / "package/BaldurAudio/wuji_aw88480_proto.c"),
                str(main_c),
            ],
            [*san, "-I", str(ROOT / "package/BaldurAudio"), "-I", str(ROOT / "package/BaldurPlatformIpc")],
        )

    # 4. GPUSS R67 smoothing + TSENS5 DDR
    run_test("gpuss", "cc", "-std=gnu11", [], san, stdin_src=gpuss_source())


if __name__ == "__main__":
    main()
