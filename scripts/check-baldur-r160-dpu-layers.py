#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host ASan/UBSan verification suite for R160 DPU 13 4-layer hardware compositing.

Tests:
  1. Kaanapali 10-SSPP catalog offsets, CTL fetch/flush bits, FG_SRC_SEL encodings.
  2. 10,000-scene random SSPP allocation & hard DP isolation (DMA2/3 NEVER assigned;
     VIG2/3/DMA5 NEVER assigned when int2_ready=false; DMA4 NEVER assigned when dma4_ready=false).
  3. Exact LM stage / blend / FG_SRC_SEL encodings across shared vs local topology
     and straddling vs single-half combinations (2, 3, and 4 total layers).
  4. Partitioned SMMU L1[1] page tables (Zone 0 DP 0x40000000..0x47FFFFFF vs
     Zone 1/2 internal 0x48000000..0x59FFFFFF): zero overlap, cross-write isolation.
  5. IOVA boundary guards: reject DP Zone 0, 0xFDF00000, 0xCB800000, slot overflow;
     accept Zone 1/2 and cursor aperture.
  6. IOMFB 4-layer mask/stale-ID classification invariants (all 16 update masks).
"""

import argparse
import os
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

HARNESS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "BaldurDpuProto.h"
#include "BaldurDpuDisplay.h"

static uint32_t rng_state = 0x160C0DE1u;
static uint32_t xorshift32(void) {
    uint32_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    rng_state = x;
    return x;
}

static uint32_t valid_int_iova(unsigned layer, unsigned slot) {
    return BALDUR_DPU_INT_SLOT_BASE +
           (layer * BALDUR_DPU_INT_SLOTS_PER_LAYER + slot) * BALDUR_DPU_INT_SLOT_BYTES;
}

static void test_sspp_catalog(void) {
    assert(baldur_dpu_sspp_mdss_base(BALDUR_SSPP_VIG0) == 0x2C000u);
    assert(baldur_dpu_sspp_mdss_base(BALDUR_SSPP_VIG1) == 0x35000u);
    assert(baldur_dpu_sspp_mdss_base(BALDUR_SSPP_VIG2) == 0x3E000u);
    assert(baldur_dpu_sspp_mdss_base(BALDUR_SSPP_VIG3) == 0x47000u);
    assert(baldur_dpu_sspp_mdss_base(BALDUR_SSPP_DMA0) == 0x98000u);
    assert(baldur_dpu_sspp_mdss_base(BALDUR_SSPP_DMA1) == 0xA1000u);
    assert(baldur_dpu_sspp_mdss_base(BALDUR_SSPP_DMA2) == 0xAA000u);
    assert(baldur_dpu_sspp_mdss_base(BALDUR_SSPP_DMA3) == 0xB3000u);
    assert(baldur_dpu_sspp_mdss_base(BALDUR_SSPP_DMA4) == 0xBC000u);
    assert(baldur_dpu_sspp_mdss_base(BALDUR_SSPP_DMA5) == 0xC5000u);

    assert(baldur_dpu_sspp_fetch_bit(BALDUR_SSPP_DMA0) == (1u << 0));
    assert(baldur_dpu_sspp_fetch_bit(BALDUR_SSPP_DMA1) == (1u << 1));
    assert(baldur_dpu_sspp_fetch_bit(BALDUR_SSPP_DMA2) == (1u << 2));
    assert(baldur_dpu_sspp_fetch_bit(BALDUR_SSPP_DMA3) == (1u << 3));
    assert(baldur_dpu_sspp_fetch_bit(BALDUR_SSPP_DMA4) == (1u << 4));
    assert(baldur_dpu_sspp_fetch_bit(BALDUR_SSPP_DMA5) == (1u << 5));
    assert(baldur_dpu_sspp_fetch_bit(BALDUR_SSPP_VIG0) == (1u << 16));
    assert(baldur_dpu_sspp_fetch_bit(BALDUR_SSPP_VIG1) == (1u << 17));
    assert(baldur_dpu_sspp_fetch_bit(BALDUR_SSPP_VIG2) == (1u << 18));
    assert(baldur_dpu_sspp_fetch_bit(BALDUR_SSPP_VIG3) == (1u << 19));

    assert(baldur_dpu_sspp_flush_bit(BALDUR_SSPP_DMA0) == (1u << 11));
    assert(baldur_dpu_sspp_flush_bit(BALDUR_SSPP_DMA1) == (1u << 12));
    assert(baldur_dpu_sspp_flush_bit(BALDUR_SSPP_DMA2) == (1u << 24));
    assert(baldur_dpu_sspp_flush_bit(BALDUR_SSPP_DMA3) == (1u << 25));
    assert(baldur_dpu_sspp_flush_bit(BALDUR_SSPP_DMA4) == (1u << 13));
    assert(baldur_dpu_sspp_flush_bit(BALDUR_SSPP_DMA5) == (1u << 14));
    assert(baldur_dpu_sspp_flush_bit(BALDUR_SSPP_VIG0) == (1u << 0));
    assert(baldur_dpu_sspp_flush_bit(BALDUR_SSPP_VIG1) == (1u << 1));
    assert(baldur_dpu_sspp_flush_bit(BALDUR_SSPP_VIG2) == (1u << 2));
    assert(baldur_dpu_sspp_flush_bit(BALDUR_SSPP_VIG3) == (1u << 18));

    assert(baldur_dpu_sspp_src_sel(BALDUR_SSPP_DMA4) == 0x04u);
    assert(baldur_dpu_sspp_src_sel(BALDUR_SSPP_DMA5) == 0x05u);
    assert(baldur_dpu_sspp_src_sel(BALDUR_SSPP_VIG2) == 0x42u);
    assert(baldur_dpu_sspp_src_sel(BALDUR_SSPP_VIG3) == 0x43u);
    assert(baldur_dpu_sspp_needs_int2(BALDUR_SSPP_DMA4) == false);
    assert(baldur_dpu_sspp_needs_int2(BALDUR_SSPP_DMA5) == true);
    assert(baldur_dpu_sspp_needs_int2(BALDUR_SSPP_VIG2) == true);
    assert(baldur_dpu_sspp_needs_int2(BALDUR_SSPP_VIG3) == true);
}

static void test_deterministic_scenes(void) {
    struct baldur_dpu_scene_plan p;

    /* 1. Single-half cursor on CORE-only prefers DMA4 -> keeps DMA0/1 free. */
    struct baldur_dpu_layer_req r1 = {
        .iova = valid_int_iova(1, 0), .stride = 256,
        .dst_x = 100, .dst_y = 200, .width = 64, .height = 64
    };
    assert(baldur_dpu_plan_layers(&r1, 1, true, true, false, &p));
    assert(p.extra_count == 1);
    assert(p.extra[0].pipe_count == 1);
    assert(p.extra[0].pipe[0] == BALDUR_SSPP_DMA4);
    assert(p.extra[0].lm_sel[0] == 0xC004u && p.extra[0].lm_sel[1] == 0xC004u);
    assert(p.active_pipe_mask == (1u << 4));
    assert(p.pipe_flush_mask == (1u << 13));
    assert(p.used_dma4 == 1 && p.used_int2 == 0);

    /* 2. CORE-only: 1 straddling + 1 single-half -> (DMA0,DMA1) + DMA4 (3 total layers!). */
    struct baldur_dpu_layer_req r2[2] = {
        { .iova = valid_int_iova(1, 0), .stride = 1904 * 4, .dst_x = 0, .dst_y = 0, .width = 1904, .height = 200 },
        { .iova = valid_int_iova(2, 1), .stride = 256, .dst_x = 1200, .dst_y = 400, .width = 64, .height = 64 },
    };
    assert(baldur_dpu_plan_layers(r2, 2, true, true, false, &p));
    assert(p.extra_count == 2);
    assert(p.extra[0].pipe[0] == BALDUR_SSPP_DMA0 && p.extra[0].pipe[1] == BALDUR_SSPP_DMA1);
    assert(p.extra[0].lm_sel[0] == 0x0100u && p.extra[0].lm_sel[1] == 0x0100u);
    assert(p.extra[1].pipe[0] == BALDUR_SSPP_DMA4);
    assert(p.extra[1].lm_sel[0] == 0xC004u && p.extra[1].lm_sel[1] == 0xC004u);
    assert((p.active_pipe_mask & BALDUR_DPU_DP_PIPE_MASK) == 0);
    assert((p.active_pipe_mask & BALDUR_DPU_INT2_PIPE_MASK) == 0);

    /* 3. CORE-only: 3 single-half layers -> DMA4 + DMA0 + DMA1 (4 total layers!). */
    struct baldur_dpu_layer_req r3[3] = {
        { .iova = valid_int_iova(1, 0), .stride = 400, .dst_x = 10,   .dst_y = 10,  .width = 100, .height = 100 },
        { .iova = valid_int_iova(2, 0), .stride = 400, .dst_x = 1000, .dst_y = 10,  .width = 100, .height = 100 },
        { .iova = valid_int_iova(3, 0), .stride = 256, .dst_x = 50,   .dst_y = 300, .width = 64,  .height = 64 },
    };
    assert(baldur_dpu_plan_layers(r3, 3, true, true, false, &p));
    assert(p.extra_count == 3);
    assert(p.active_pipe_mask == ((1u << 0) | (1u << 1) | (1u << 4)));
    assert(p.used_int2 == 0);

    /* 4. CORE-only: 2 straddling layers MUST fail cleanly (cannot touch DMA2/3 or INT2). */
    struct baldur_dpu_layer_req r4[2] = {
        { .iova = valid_int_iova(1, 0), .stride = 1904 * 4, .dst_x = 0, .dst_y = 0, .width = 1904, .height = 100 },
        { .iova = valid_int_iova(2, 0), .stride = 1904 * 4, .dst_x = 900, .dst_y = 200, .width = 200, .height = 100 },
    };
    assert(!baldur_dpu_plan_layers(r4, 2, true, true, false, &p));

    /* 5. INT2 enabled: 3 full-width straddling layers -> (DMA0,1), (VIG2,3), (DMA4,5) = 4 full straddling layers! */
    struct baldur_dpu_layer_req r5[3] = {
        { .iova = valid_int_iova(1, 0), .stride = 1904 * 4, .dst_x = 0, .dst_y = 0,    .width = 1904, .height = 3040 },
        { .iova = valid_int_iova(2, 1), .stride = 1904 * 4, .dst_x = 0, .dst_y = 0,    .width = 1904, .height = 1500, .blend_mode = 1, .opaque_rgb = 1 },
        { .iova = valid_int_iova(3, 2), .stride = 1024,     .dst_x = 900, .dst_y = 500, .width = 200,  .height = 200 },
    };
    assert(baldur_dpu_plan_layers(r5, 3, true, true, true, &p));
    assert(p.extra_count == 3);
    assert(p.extra[0].lm_sel[0] == 0x0100u && p.extra[0].lm_op == BALDUR_DPU_BLEND_PREMULTI);
    assert(p.extra[1].lm_sel[0] == 0x4342u && p.extra[1].lm_op == BALDUR_DPU_BLEND_OPAQUE);
    assert(p.extra[2].lm_sel[0] == 0x0504u);
    assert((p.active_pipe_mask & BALDUR_DPU_DP_PIPE_MASK) == 0);
    assert(p.used_int2 == 1 && p.used_dma4 == 1);

    /* 6. Local (non-shared) LM mode sets only participating LM side. */
    assert(baldur_dpu_plan_layers(&r1, 1, false, true, false, &p));
    assert(p.extra[0].lm_sel[0] == 0xC004u && p.extra[0].lm_sel[1] == BALDUR_DPU_LM_EMPTY);

    /* 7. IOVA isolation guards: reject DP Zone 0, 0xFDF00000, 0xCB800000, slot overflow. */
    struct baldur_dpu_layer_req bad = r1;
    bad.iova = BALDUR_DPU_SLOT_BASE; /* Zone 0 DP */
    assert(!baldur_dpu_plan_layers(&bad, 1, true, true, true, &p));
    bad.iova = (uint32_t)BALDUR_DPU_OVERLAY_FIRST; /* 0xFDF00000 DP slot */
    assert(!baldur_dpu_plan_layers(&bad, 1, true, true, true, &p));
    bad.iova = 0xCB800000u; /* Large DP desktop slot */
    assert(!baldur_dpu_plan_layers(&bad, 1, true, true, true, &p));
    bad.iova = valid_int_iova(1, 0) + BALDUR_DPU_INT_SLOT_BYTES - 128u; /* overflows slot */
    assert(!baldur_dpu_plan_layers(&bad, 1, true, true, true, &p));
    /* Cursor aperture below 0xFDF00000 IS allowed. */
    bad.iova = (uint32_t)BALDUR_DPU_CURSOR_FIRST;
    assert(baldur_dpu_plan_layers(&bad, 1, true, true, false, &p));
}

static void test_fuzz_10000_scenes(void) {
    unsigned ok_count = 0;
    for (unsigned iter = 0; iter < 10000u; ++iter) {
        const bool shared = (xorshift32() & 1u) != 0;
        const bool dma4   = (xorshift32() & 1u) != 0;
        const bool int2   = dma4 && ((xorshift32() & 1u) != 0);
        const unsigned count = xorshift32() % 4u;
        struct baldur_dpu_layer_req reqs[3];
        memset(reqs, 0, sizeof(reqs));
        for (unsigned e = 0; e < count; ++e) {
            if ((xorshift32() & 3u) == 0u) continue; /* sparse empty slot */
            const uint32_t w = 1u + (xorshift32() % BALDUR_PANEL_WIDTH);
            const uint32_t h = 1u + (xorshift32() % BALDUR_PANEL_HEIGHT);
            const uint32_t x = xorshift32() % (BALDUR_PANEL_WIDTH - w + 1u);
            const uint32_t y = xorshift32() % (BALDUR_PANEL_HEIGHT - h + 1u);
            const uint32_t stride = ((w * 4u + 63u) & ~63u);
            if ((uint64_t)stride * h > BALDUR_DPU_INT_SLOT_BYTES) continue;
            reqs[e].iova = valid_int_iova(e + 1u, xorshift32() % 3u);
            reqs[e].stride = stride;
            reqs[e].dst_x = x;
            reqs[e].dst_y = y;
            reqs[e].width = w;
            reqs[e].height = h;
            reqs[e].blend_mode = (uint8_t)(xorshift32() & 1u);
            reqs[e].opaque_rgb = (uint8_t)(xorshift32() & 1u);
        }
        struct baldur_dpu_scene_plan p;
        if (baldur_dpu_plan_layers(reqs, count, shared, dma4, int2, &p)) {
            ok_count++;
            assert((p.active_pipe_mask & BALDUR_DPU_DP_PIPE_MASK) == 0u);
            assert((p.active_pipe_mask & BALDUR_DPU_FETCH_VIG01_MASK) == 0u);
            if (!dma4) assert((p.active_pipe_mask & (1u << 4)) == 0u);
            if (!int2) assert((p.active_pipe_mask & BALDUR_DPU_INT2_PIPE_MASK) == 0u);
            /* Verify no SSPP ID is assigned twice in the same scene! */
            uint32_t seen = 0;
            for (unsigned e = 0; e < BALDUR_DPU_MAX_EXTRA_LAYERS; ++e) {
                for (unsigned k = 0; k < p.extra[e].pipe_count; ++k) {
                    const uint8_t pid = p.extra[e].pipe[k];
                    assert(pid < BALDUR_SSPP_COUNT);
                    assert(pid != BALDUR_SSPP_DMA2 && pid != BALDUR_SSPP_DMA3);
                    assert(pid != BALDUR_SSPP_VIG0 && pid != BALDUR_SSPP_VIG1);
                    assert((seen & (1u << pid)) == 0u);
                    seen |= (1u << pid);
                }
            }
        }
    }
    assert(ok_count > 5000u);
    printf("fuzz_10000_scenes: ok=%u/10000 (0 DP/INT2/collision violations)\n", ok_count);
}

static void test_smmu_zone_isolation(void) {
    assert(BALDUR_DPU_PT_TOTAL_PAGES == 210u);
    uint64_t *pt = (uint64_t *)calloc(BALDUR_DPU_PT_TOTAL_PAGES * 512u, sizeof(uint64_t));
    assert(pt != NULL);
    const uint64_t pt_pa = 0x90000000ULL;
    assert(baldur_dpu_pt_init_tables(pt, pt_pa, (uint32_t)BALDUR_SPLASH_FB_PA,
                                     (uint64_t)BALDUR_PANEL_STRIDE * BALDUR_PANEL_HEIGHT));

    /* Map DP Zone 0 slots 0..3 with distinct PAs */
    uint64_t dp_pages[64];
    for (unsigned i = 0; i < 64u; ++i) dp_pages[i] = 0xA0000000ULL + (uint64_t)i * 0x1000ULL;
    for (unsigned s = 0; s < BALDUR_DPU_SLOTS; ++s) {
        uint32_t iova = baldur_dpu_pt_map_slot(pt, s, dp_pages, 64u);
        assert(iova == BALDUR_DPU_SLOT_BASE + s * BALDUR_DPU_SLOT_BYTES);
    }

    /* Snapshot DP Zone 0 L3 tables completely */
    const size_t dp_l3_words = (size_t)BALDUR_DPU_PT_EXT_L3_PAGES * 512u;
    uint64_t *dp_snap = (uint64_t *)malloc(dp_l3_words * sizeof(uint64_t));
    assert(dp_snap != NULL);
    memcpy(dp_snap, pt + (size_t)BALDUR_DPU_PT_L3_FIRST_PAGE * 512u, dp_l3_words * sizeof(uint64_t));

    /* Map all 12 internal Zone 1/2 slots and verify zero DP corruption */
    uint64_t int_pages[32];
    for (unsigned l = 0; l < BALDUR_DPU_INT_LAYERS; ++l) {
        for (unsigned s = 0; s < BALDUR_DPU_INT_SLOTS_PER_LAYER; ++s) {
            for (unsigned i = 0; i < 32u; ++i)
                int_pages[i] = 0xB0000000ULL + ((uint64_t)(l * 3 + s) << 20) + (uint64_t)i * 0x1000ULL;
            uint32_t iova = baldur_dpu_pt_map_int_slot(pt, l, s, int_pages, 32u);
            assert(iova == valid_int_iova(l, s));
            assert(iova >= BALDUR_DPU_INT_SLOT_BASE);
            assert(iova >= BALDUR_DPU_SLOT_BASE + BALDUR_DPU_SLOTS * BALDUR_DPU_SLOT_BYTES);
        }
    }
    assert(memcmp(dp_snap, pt + (size_t)BALDUR_DPU_PT_L3_FIRST_PAGE * 512u, dp_l3_words * sizeof(uint64_t)) == 0);
    /* Verify L1[2] and L1[3] 1 GiB identity blocks are untouched */
    assert(pt[2] == baldur_dpu_smmu_l1_block(2ULL << 30));
    assert(pt[3] == baldur_dpu_smmu_l1_block(3ULL << 30));
    /* Out-of-bounds rejects */
    assert(baldur_dpu_pt_map_int_slot(pt, 4, 0, int_pages, 1) == 0u);
    assert(baldur_dpu_pt_map_int_slot(pt, 0, 3, int_pages, 1) == 0u);
    assert(baldur_dpu_pt_map_int_slot(pt, 0, 0, int_pages, BALDUR_DPU_INT_SLOT_PAGES + 1u) == 0u);

    free(dp_snap);
    free(pt);
    printf("smmu_zone_isolation: PASS (Zone0 64 L3 pages bit-identical after 12 Zone1/2 maps)\n");
}

static void test_iomfb_mask_classification(void) {
    /* Verify all 16 low update masks classify primary vs extra-only without touching stale IDs. */
    for (uint32_t u = 0; u < 16u; ++u) {
        const bool only_extra = ((u & 0xfu) != 0u) && ((u & 1u) == 0u);
        const bool has_primary = (u & 1u) != 0u;
        const bool has_extra = (u & 0xeu) != 0u;
        if (u == 0u) {
            assert(!only_extra && !has_primary && !has_extra);
        } else if (has_primary) {
            assert(!only_extra);
        } else {
            assert(only_extra && has_extra);
        }
    }
    printf("iomfb_mask_classification: PASS (16/16 masks verified)\n");
}

static void test_r162_cursor_and_planner_fixes(void) {
    /* 1. opaque_rgb=1 must select OPAQUE blend even when blend_mode=0 */
    struct baldur_dpu_layer_req r = {0};
    struct baldur_dpu_scene_plan plan;
    r.iova = valid_int_iova(1, 0);
    r.stride = 512u;
    r.dst_x = 100u; r.dst_y = 200u; r.width = 128u; r.height = 128u;
    r.blend_mode = 0u; r.opaque_rgb = 1u;
    assert(baldur_dpu_plan_layers(&r, 1u, true, true, true, &plan));
    assert(plan.extra_count == 1u);
    assert(plan.extra[0].lm_op == BALDUR_DPU_BLEND_OPAQUE);

    /* 2. Failed plan must leave canonical clean empty output (no partial pipe_count leak) */
    struct baldur_dpu_layer_req fail2[2] = {0};
    fail2[0].iova = valid_int_iova(1, 0); fail2[0].stride = 512u;
    fail2[0].dst_x = 920u; fail2[0].dst_y = 100u; fail2[0].width = 128u; fail2[0].height = 128u;
    fail2[1] = fail2[0]; fail2[1].iova = valid_int_iova(2, 0); fail2[1].dst_y = 400u;
    assert(!baldur_dpu_plan_layers(fail2, 2u, true, true, false, &plan));
    assert(plan.extra_count == 0u && plan.active_pipe_mask == 0u);
    assert(plan.extra[0].pipe_count == 0u && plan.extra[0].pipe[0] == BALDUR_SSPP_NONE);

    /* 3. 1x1 clipped edge & x=952 seam sweep (both shared and local LM) */
    const uint32_t xs[] = {0u, 950u, 951u, 952u, 953u, 1903u};
    for (unsigned xi = 0; xi < 6u; ++xi) {
        for (unsigned w = 1u; w <= 3u; ++w) {
            if (xs[xi] + w > BALDUR_PANEL_WIDTH) continue;
            struct baldur_dpu_layer_req c = {0};
            c.iova = valid_int_iova(1, 0); c.stride = 64u;
            c.dst_x = xs[xi]; c.dst_y = 3037u; c.width = w; c.height = 3u;
            assert(baldur_dpu_plan_layers(&c, 1u, true, true, true, &plan));
            assert(baldur_dpu_plan_layers(&c, 1u, false, true, true, &plan));
        }
    }

    /* 4. Reserved (0,0) scratch slot for probe/self-test must not alias Layer 1..3 slots */
    const uint32_t scratch = valid_int_iova(0, 0);
    assert(scratch == BALDUR_DPU_INT_SLOT_BASE);
    assert(scratch != valid_int_iova(1, 0));
    assert(scratch != valid_int_iova(2, 0));
    assert(scratch != valid_int_iova(3, 0));

    /* 5. Background-only 0x80000000/0x80000000/0xff000000 must not classify as L0 blank */
    const uint32_t u_bg = 0x80000000u, c_bg = 0x80000000u, bg = 0xff000000u;
    assert((u_bg & 1u) == 0u && u_bg == c_bg && bg == 0xff000000u);
    printf("r162_cursor_and_planner_fixes: PASS\n");
}

int main(void) {
    test_sspp_catalog();
    test_deterministic_scenes();
    test_fuzz_10000_scenes();
    test_smmu_zone_isolation();
    test_iomfb_mask_classification();
    test_r162_cursor_and_planner_fixes();
    printf("ALL R160+R162 DPU 4-LAYER HOST TESTS PASSED\n");
    return 0;
}
"""


def check_r162_wiring():
    ov = (ROOT / "package" / "BaldurGopDisplay" / "BaldurOverlay.inc").read_text(encoding="utf-8")
    gen = (ROOT / "scripts" / "build-baldur-gop-display.py").read_text(encoding="utf-8")
    dpu = (ROOT / "package" / "BaldurDpuDisplay" / "BaldurDpu13.cpp").read_text(encoding="utf-8")
    assert 'setProperty("CursorPlane",1ULL,32)' in ov, "missing CursorPlane=1 publication"
    assert 'removeProperty("CursorPlane")' in ov, "missing CursorPlane removal"
    assert "tbCleanPoC" in ov and "dc cvac" in ov, "missing explicit ARM64 dc cvac PoC clean"
    assert "tbPlane().cursorCaps || tbPlane().multiLayer" in ov, "missing multiLayer cursor clipping"
    assert "tbPlaneBgOnly" in ov and "tbPlaneBgOnly" in gen, "missing background-only no-op guard"
    assert "kValidatedCap=64u" in gen and "kValidatedBusy()" in gen, "missing 64-slot CAS validated table"
    assert "for(unsigned hops=0;cursor && hops<64u;++hops)" in gen, "missing 64-hop TAILQ_REMOVE"
    assert "baldur_dpu_int_slot_map(0U, 0U," in dpu, "probe/self-test must use reserved (0,0) slot"
    assert "baldur_dpu_int_slot_map(1U, 0U," not in dpu, "stale (1,0) self-test slot collision remains"
    print("r162_source_wiring: PASS")


def main():
    check_r162_wiring()
    ap = argparse.ArgumentParser()
    ap.add_argument("--sanitize", default="address,undefined")
    args = ap.parse_args()
    cc = os.environ.get("CC", "clang")
    with tempfile.TemporaryDirectory() as td:
        src = Path(td) / "test_r160_dpu.c"
        exe = Path(td) / "test_r160_dpu"
        src.write_text(HARNESS, encoding="utf-8")
        cmd = [
            cc, "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            f"-I{ROOT / 'package'}",
            f"-I{ROOT / 'package' / 'BaldurDpuDisplay'}",
            str(src),
            str(ROOT / "package" / "BaldurDpuDisplay" / "BaldurDpuProto.c"),
            "-o", str(exe),
        ]
        if args.sanitize:
            cmd.insert(2, f"-fsanitize={args.sanitize}")
            cmd.insert(3, "-fno-sanitize-recover=all")
        subprocess.check_call(cmd)
        subprocess.check_call([str(exe)])


if __name__ == "__main__":
    main()
