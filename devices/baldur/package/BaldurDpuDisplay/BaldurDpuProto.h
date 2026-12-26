/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * SM8850P (TB323FU / baldur, Kaanapali) DPU v13.0 + Apps-SMMU v500 + AW99706A
 * pure freestanding C11 register definitions and protocol helpers.
 *
 * Register offsets verified against:
 *   - torvalds/linux drivers/gpu/drm/msm/disp/dpu1/catalog/dpu_13_0_kaanapali.h
 *   - torvalds/linux drivers/gpu/drm/msm/disp/dpu1/dpu_hw_ctl.c & dpu_hw_intf.c
 *   - torvalds/linux drivers/gpu/drm/msm/registers/display/dsi.xml
 *   - torvalds/linux drivers/video/backlight/aw99706.c
 *   - joonhoekim/tb323fu-linux baldur-display.dtsi, baldur-backlight.dtsi, patches 0028/0065/0109/0142
 */
#ifndef BALDUR_DPU_PROTO_H
#define BALDUR_DPU_PROTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "BaldurHardware.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- SM8850P MDSS / DPU v13.0 offsets relative to MDSS (0x09800000) ---- */
#define BALDUR_DPU_MDSS_PA              BALDUR_MDSS_PA
#define BALDUR_DPU_MDSS_SIZE            0x001C9000ULL

/* VIG0..3 / DMA0..5 SSPP bases relative to MDSS (MDP base +0x1000, step 0x9000, REC0 +0x1000) */
#define BALDUR_DPU_VIG0                 0x0002C000U
#define BALDUR_DPU_VIG_STEP             0x00009000U
#define BALDUR_DPU_SSPP_REC0            0x00001000U
#define BALDUR_DPU_SSPP_CMN_CLK_CTRL    0x0000U
#define BALDUR_DPU_VIG0_REC0            0x0002D000U
#define BALDUR_DPU_VIG1_REC0            0x00036000U
#define BALDUR_DPU_DISPCC_INT2_GDSCR    0x0000B000U
#define BALDUR_DPU_DP_PIPE_MASK         ((1U << 2) | (1U << 3))
#define BALDUR_DPU_INT2_PIPE_MASK       ((1U << 18) | (1U << 19) | (1U << 5))
#define BALDUR_DPU_BLEND_OPAQUE         0x40000100U
#define BALDUR_DPU_BLEND_PREMULTI       0x40000600U
#define BALDUR_DPU_BLEND_COVERAGE       0x40000602U
#define BALDUR_DPU_CONST_ALPHA_OPAQUE   0x03FF0000U
#define BALDUR_DPU_MAX_EXTRA_LAYERS     3U

enum baldur_dpu_sspp_id {
	BALDUR_SSPP_DMA0 = 0U,
	BALDUR_SSPP_DMA1 = 1U,
	BALDUR_SSPP_DMA2 = 2U, /* PERMANENTLY RESERVED: External DP CTL1/LM4 */
	BALDUR_SSPP_DMA3 = 3U, /* PERMANENTLY RESERVED: External DP CTL1/LM5 */
	BALDUR_SSPP_DMA4 = 4U, /* CORE GDSC: single-half / Layer 3 left */
	BALDUR_SSPP_DMA5 = 5U, /* INT2 GDSC: Layer 3 right */
	BALDUR_SSPP_VIG0 = 6U, /* CORE GDSC: ABL primary Layer 0 left */
	BALDUR_SSPP_VIG1 = 7U, /* CORE GDSC: ABL primary Layer 0 right */
	BALDUR_SSPP_VIG2 = 8U, /* INT2 GDSC: Layer 2 left */
	BALDUR_SSPP_VIG3 = 9U, /* INT2 GDSC: Layer 2 right */
	BALDUR_SSPP_COUNT = 10U,
	BALDUR_SSPP_NONE = 0xFFU,
};
#define BALDUR_DPU_REC_SIZE             0x0014U /* SRC_SIZE: (height << 16) | pipe_width */
#define BALDUR_DPU_REC_XY               0x0018U /* SRC_XY:   (y << 16) | x */
#define BALDUR_DPU_REC_OUT_SIZE         0x001CU
#define BALDUR_DPU_REC_OUT_XY           0x0020U
#define BALDUR_DPU_REC_ADDR             0x004CU /* SRC0_ADDR */
#define BALDUR_DPU_REC_CURRENT_ADDR     0x0064U /* DPU13 CURRENT_SRC0_ADDR, read only */
#define BALDUR_DPU_REC_STRIDE           0x005CU /* SRC_YSTRIDE0 */

/* CTL0..CTL5 relative to MDSS (MDP + 0x1F000 -> MDSS + 0x20000, step 0x1000) */
#define BALDUR_DPU_CTL_BASE             0x00020000U
#define BALDUR_DPU_CTL_STEP             0x00001000U
#define BALDUR_DPU_CTL_COUNT            6U
#define BALDUR_DPU_CTL_LAYER0           0x0000U
#define BALDUR_DPU_CTL_LAYER1           0x0004U
#define BALDUR_DPU_CTL_TOP              0x0014U
#define BALDUR_DPU_CTL_FLUSH            0x0018U
#define BALDUR_DPU_CTL_START            0x001CU
#define BALDUR_DPU_CTL_INTF_ACTIVE      0x00F4U
#define BALDUR_DPU_CTL_FETCH_ACTIVE     0x00FCU
#define BALDUR_DPU_CTL_INTF_FLUSH       0x0110U
#define BALDUR_DPU_CTL_PIPE_ACTIVE      0x012CU
#define BALDUR_DPU_CTL_LAYER_ACTIVE     0x0130U

/* dpu_13_0_kaanapali.h + MDP offset 0x1000, dpu_hw_lm.c v12+,
 * Kaanapali mixer sub-block in dpu_hw_catalog.c. */
#define BALDUR_DPU_LM0                  0x00104000U
#define BALDUR_DPU_LM_STEP              0x00008000U
#define BALDUR_DPU_LM_SIZE              0x04U
#define BALDUR_DPU_LM_BG                0x14U
#define BALDUR_DPU_LM_STAGE0            0x40U
#define BALDUR_DPU_LM_STAGE_STEP        0x30U
#define BALDUR_DPU_LM_STAGES            11U
#define BALDUR_DPU_LM_SRC               0x04U
#define BALDUR_DPU_LM_EMPTY             0xC0C0U

/* Kaanapali DMA SSPP0/1, REC0 and shared CTL flush bits. See Linux
 * dpu_hw_sspp_v13.c, dpu_hw_ctl.c and dpu_hw_catalog.c _DMA_SBLK_V13. */
#define BALDUR_DPU_DMA0                 0x00098000U
#define BALDUR_DPU_DMA_STEP             0x00009000U
#define BALDUR_DPU_DMA_REC0             0x00001000U
#define BALDUR_DPU_FLUSH_LM01           ((1U << 6) | (1U << 7))
#define BALDUR_DPU_DMA_FLUSH_SHIFT      11U
#define BALDUR_DPU_OVERLAY_FIRST        (BALDUR_SPLASH_FB_PA + 0x01700000ULL)
#define BALDUR_DPU_OVERLAY_SLOT_BYTES   0x00A00000U
/* Zero-conflict cursor aperture inside cont_splash, strictly above the primary
 * panel FB [0xFC800000, 0xFDE1F800) and strictly below DP Slot 0 (0xFDF00000). */
#define BALDUR_DPU_CURSOR_FIRST         (BALDUR_SPLASH_FB_PA + 0x01620000ULL) /* 0xFDE20000 */
#define BALDUR_DPU_CURSOR_SLOT_BYTES    0x00060000U /* 384 KiB per slot (2 slots -> 0xFDEE0000) */
#define BALDUR_DPU_CURSOR_SLOTS         2U

#define BALDUR_DPU_FLUSH_VIG01          ((1U << 0) | (1U << 1))
#define BALDUR_DPU_FLUSH_CTL            (1U << 17)
#define BALDUR_DPU_FLUSH_INTF_SUMMARY   (1U << 31)
#define BALDUR_DPU_FLUSH_VIG01_CTL      (BALDUR_DPU_FLUSH_VIG01 | BALDUR_DPU_FLUSH_CTL)
#define BALDUR_DPU_FETCH_VIG01_MASK     ((1U << 16) | (1U << 17))

/* INTF0..INTF3 relative to MDSS (MDP + 0x18D000 -> MDSS + 0x18E000, step 0x1000) */
#define BALDUR_DPU_INTF_BASE            0x0018E000U
#define BALDUR_DPU_INTF_STEP            0x00001000U
#define BALDUR_DPU_INTF_COUNT           4U
#define BALDUR_DPU_INTF0_BASE           (BALDUR_DPU_INTF_BASE + 0U * BALDUR_DPU_INTF_STEP) /* 0x18E000 DP0 */
#define BALDUR_DPU_INTF1_BASE           (BALDUR_DPU_INTF_BASE + 1U * BALDUR_DPU_INTF_STEP) /* 0x18F000 DSI0 */
#define BALDUR_DPU_INTF2_BASE           (BALDUR_DPU_INTF_BASE + 2U * BALDUR_DPU_INTF_STEP) /* 0x190000 DSI1 */
#define BALDUR_DPU_INTF_TIMING_EN       0x0000U
#define BALDUR_DPU_INTF_CONFIG          0x0004U
#define BALDUR_DPU_INTF_HSYNC_CTL       0x0008U
#define BALDUR_DPU_INTF_VSYNC_PERIOD_F0 0x000CU
#define BALDUR_DPU_INTF_VSYNC_PULSE_F0  0x0014U
#define BALDUR_DPU_INTF_DISP_V_START_F0 0x001CU
#define BALDUR_DPU_INTF_DISP_V_END_F0   0x0024U
#define BALDUR_DPU_INTF_ACT_V_START_F0  0x002CU
#define BALDUR_DPU_INTF_ACT_V_END_F0    0x0034U
#define BALDUR_DPU_INTF_DISP_HCTL       0x003CU
#define BALDUR_DPU_INTF_ACT_HCTL        0x0040U
#define BALDUR_DPU_INTF_HSYNC_SKEW      0x004CU
#define BALDUR_DPU_INTF_POLARITY_CTL    0x0050U
#define BALDUR_DPU_INTF_CONFIG2         0x0060U
#define BALDUR_DPU_INTF_DISP_DATA_HCTL  0x0064U
#define BALDUR_DPU_INTF_ACT_DATA_HCTL   0x0068U
#define BALDUR_DPU_INTF_FRAME_COUNT     0x00ACU
#define BALDUR_DPU_INTF_LINE_COUNT      0x00B0U
#define BALDUR_DPU_INTF_PROG_FETCH_START 0x0170U
#define BALDUR_DPU_INTF_PROG_FLUSH_SNAP 0x01B0U
#define BALDUR_DPU_INTF_INTR_EN         0x01C0U
#define BALDUR_DPU_INTF_INTR_STATUS     0x01C4U
#define BALDUR_DPU_INTF_INTR_CLEAR      0x01C8U
#define BALDUR_DPU_INTF_MUX             0x025CU /* low nibble selects PP, 0xf disconnects */
#define BALDUR_DPU_INTF_STATUS          0x026CU
#define BALDUR_DPU_INTF_AVR_CONTROL     0x0270U
#define BALDUR_DPU_INTF_PROG_DR_START   0x0420U

#define BALDUR_INTF_CFG_FLUSH_SNAPSHOT  (1U << 14)
#define BALDUR_INTF_CFG_ACTIVE_H        (1U << 29)
#define BALDUR_INTF_CFG_ACTIVE_V        (1U << 30)
#define BALDUR_INTF_CFG_PROG_FETCH      (1U << 31)
#define BALDUR_INTF_CFG2_WIDEBUS        (1U << 0)
#define BALDUR_INTF_CFG2_DATA_HCTL      (1U << 4)
#define BALDUR_INTF_CFG2_DSC            (1U << 12)

/* SM8850P DPU v13.0 Video-Mode Interrupts (dpu_13_0_kaanapali.h, GICv3 SPI 83 / INTID 115) */
#define BALDUR_DPU_MDSS_INTID           (BALDUR_MDSS_SPI + 32U) /* 115 */
#define BALDUR_DPU_MDSS_HW_INTR_STATUS  0x000010U
#define BALDUR_DPU_MDSS_HW_INTR_MDP     (1U << 0)
#define BALDUR_DPU_MDSS_HW_INTR_DSI0    (1U << 4)
#define BALDUR_DPU_MDSS_HW_INTR_DSI1    (1U << 5)
#define BALDUR_DPU_MDSS_HW_INTR_DP0     (1U << 12)

#define BALDUR_DPU_MDP_INTR2_EN         0x001008U
#define BALDUR_DPU_MDP_INTR2_STATUS     0x00100CU
#define BALDUR_DPU_MDP_INTR2_CLEAR      0x00102CU
#define BALDUR_DPU_MDP_INTR_EN          0x001010U
#define BALDUR_DPU_MDP_INTR_STATUS      0x001014U
#define BALDUR_DPU_MDP_INTR_CLEAR       0x001018U
#define BALDUR_DPU_MDP_HIST_INTR_EN     0x00101CU
#define BALDUR_DPU_MDP_HIST_INTR_STATUS 0x001020U
#define BALDUR_DPU_MDP_HIST_INTR_CLEAR  0x001024U
#define BALDUR_DPU_INTF1_TEAR_INTR_EN   0x0018F800U
#define BALDUR_DPU_INTF1_TEAR_INTR_CLR  0x0018F808U
#define BALDUR_DPU_INTF2_TEAR_INTR_EN   0x00190800U
#define BALDUR_DPU_INTF2_TEAR_INTR_CLR  0x00190808U

/* Exact kaanapali_intf[] bits in MDP_SSPP_TOP0_INTR (MDSS + 0x1010/0x1014/0x1018) */
#define BALDUR_DPU_IRQ_INTF0_UNDERRUN   (1U << 24) /* External DP0 */
#define BALDUR_DPU_IRQ_INTF0_VSYNC      (1U << 25) /* External DP0 */
#define BALDUR_DPU_IRQ_INTF1_UNDERRUN   (1U << 26) /* Internal CSOT NT36523 DSI0 */
#define BALDUR_DPU_IRQ_INTF1_VSYNC      (1U << 27) /* Internal CSOT NT36523 DSI0 */
#define BALDUR_DPU_IRQ_INTF2_UNDERRUN   (1U << 28) /* Internal CSOT NT36523 DSI1 */
#define BALDUR_DPU_IRQ_INTF2_VSYNC      (1U << 29) /* Internal CSOT NT36523 DSI1 */

/* DSI v2.10 controller offsets (6G shift +4 already included) */
#define BALDUR_DSI_HW_VERSION_OFF       0x0000U
#define BALDUR_DSI_CTRL_OFF             0x0004U
#define BALDUR_DSI_STATUS_OFF           0x0008U
#define BALDUR_DSI_FIFO_STATUS_OFF      0x000CU
#define BALDUR_DSI_VIDEO_MODE_CTRL_OFF  0x0010U
#define BALDUR_DSI_VIDEO_DATA_CTRL_OFF  0x0020U
#define BALDUR_DSI_ACTIVE_H_OFF         0x0024U
#define BALDUR_DSI_ACTIVE_V_OFF         0x0028U
#define BALDUR_DSI_TOTAL_OFF            0x002CU
#define BALDUR_DSI_HSYNC_OFF            0x0030U
#define BALDUR_DSI_VSYNC_HPOS_OFF       0x0034U
#define BALDUR_DSI_VSYNC_VPOS_OFF       0x0038U
#define BALDUR_DSI_ERR_INT_MASK0_OFF    0x010CU
#define BALDUR_DSI_INT_CTRL_OFF         0x0110U
#define BALDUR_DSI_INT_CTRL_W1C_MASK    0x51115501U
#define BALDUR_DSI_TIMING_FLUSH_OFF     0x01E4U
#define BALDUR_DSI_TIMING_DB_MODE_OFF   0x01E8U
#define BALDUR_DSI_VIDEO_COMP_CTRL_OFF  0x02A0U
#define BALDUR_DSI_FIFO_VIDEO_ERR_MASK  0x00000009U

/* Apps SMMU v500 (0x15000000) — NEVER write CB_TLBIALL (0x618)! */
#define BALDUR_DPU_SMMU_PA              BALDUR_APPS_SMMU_PA
#define BALDUR_DPU_SMMU_SIZE            0x00200000ULL
/* BALDUR_DPU_SMMU_SID (0x0800U) comes from BaldurHardware.h */
#define BALDUR_DPU_SMMU_SID_ALT         0x1000U
#define BALDUR_DPU_SMMU_BYPASS_BANK     0xFFFFFFFEU
#define BALDUR_DPU_SMMU_FSR_FAULT       (0x000001FEU | (1U << 30) | (1U << 31))
#define BALDUR_DPU_SMMU_CBA2R_VA64      1U
#define BALDUR_DPU_SMMU_CBAR_S1_BYP     ((1U << 16) | (0xFU << 12) | (3U << 8))
#define BALDUR_DPU_SMMU_SCTLR_ON        ((1U << 12) | (1U << 5) | (1U << 2) | (1U << 1) | (1U << 0))
#define BALDUR_DPU_SMMU_TCR_64GB        ((2U << 30) | (1U << 23) | (2U << 12) | 28U)
#define BALDUR_DPU_SMMU_TCR2_PA(oas)    (((uint32_t)(oas) & 7U) | (1U << 4) | (7U << 15))
#define BALDUR_DPU_SMMU_TCR2_40BIT      BALDUR_DPU_SMMU_TCR2_PA(2U)
#define BALDUR_DPU_SMMU_MAIR0           (0x44U | (0xFFU << 8) | (0x04U << 16) | (0xF4U << 24))
#define BALDUR_DPU_SMMU_ASID            0U
#define BALDUR_DPU_SMMU_CB_TLBIASID     0x0610U
#define BALDUR_DPU_SMMU_CB_TLBSYNC      0x07F0U
#define BALDUR_DPU_SMMU_CB_TLBSTATUS    0x07F4U

/* Direct scanout IOVA window in L1[1] (0x40000000..0x7FFFFFFF) so BOTH L1[2]
 * (0x80000000..0xBFFFFFFF) and L1[3] (0xC0000000..0xFFFFFFFF) stay full 1 GiB
 * identity blocks covering all <4 GiB UEFI/splash/DP/DMA buffers:
 *   Zone 0 (External DP):  L2[0..63]   0x40000000..0x47FFFFFF  4 x 32 MiB (64 L3 pages)
 *   Zone 1/2 (Int L0..L3): L2[64..207] 0x48000000..0x59FFFFFF 12 x 24 MiB (144 L3 pages) */
#define BALDUR_DPU_SLOT_BASE            0x40000000U
#define BALDUR_DPU_SLOT_BYTES           (32U << 20)
#define BALDUR_DPU_SLOTS                4U
#define BALDUR_DPU_SLOT_PAGES           (BALDUR_DPU_SLOT_BYTES / 0x1000U)
#define BALDUR_DPU_SLOT_L3_PER_SLOT     (BALDUR_DPU_SLOT_BYTES >> 21)
#define BALDUR_DPU_PT_L3_FIRST_PAGE     2U
#define BALDUR_DPU_PT_EXT_L3_PAGES      (BALDUR_DPU_SLOTS * BALDUR_DPU_SLOT_L3_PER_SLOT) /* 64 */
#define BALDUR_DPU_INT_SLOT_BASE        0x48000000U
#define BALDUR_DPU_INT_SLOT_BYTES       (24U << 20)
#define BALDUR_DPU_INT_SLOT_PAGES       (BALDUR_DPU_INT_SLOT_BYTES / 0x1000U) /* 6144 */
#define BALDUR_DPU_INT_SLOT_L3_PER_SLOT (BALDUR_DPU_INT_SLOT_BYTES >> 21)     /* 12 */
#define BALDUR_DPU_INT_LAYERS           4U
#define BALDUR_DPU_INT_SLOTS_PER_LAYER  3U
#define BALDUR_DPU_INT_TOTAL_SLOTS      (BALDUR_DPU_INT_LAYERS * BALDUR_DPU_INT_SLOTS_PER_LAYER) /* 12 */
#define BALDUR_DPU_PT_INT_L3_FIRST_PAGE (BALDUR_DPU_PT_L3_FIRST_PAGE + BALDUR_DPU_PT_EXT_L3_PAGES) /* 66 */
#define BALDUR_DPU_PT_INT_L3_PAGES      (BALDUR_DPU_INT_TOTAL_SLOTS * BALDUR_DPU_INT_SLOT_L3_PER_SLOT) /* 144 */
#define BALDUR_DPU_PT_TOTAL_PAGES       (BALDUR_DPU_PT_INT_L3_FIRST_PAGE + BALDUR_DPU_PT_INT_L3_PAGES) /* 210 */

#define BALDUR_DPU_VSYNC_STORM_LIMIT    64U

/* AW99706A brightness range (2..600 nits typical HBM 28 mA on TB323FU LCD) */
#define BALDUR_BL_NITS_MIN              2U
#define BALDUR_BL_NITS_MID              180U
#define BALDUR_BL_NITS_MAX              600U

struct baldur_dpu_vig_regs {
	uint32_t addr;
	uint32_t stride;
	uint32_t size;
	uint32_t xy;
};

struct baldur_dpu_overlay;
struct baldur_dpu_overlay_rect {
	uint32_t size, src, dst;
};
/* Returns the participating DMA pipe mask, or zero on invalid geometry. */
uint32_t baldur_dpu_split_overlay(const struct baldur_dpu_overlay *plane, bool shared,
                                  struct baldur_dpu_overlay_rect out[2]);

/* R160 Multi-layer (up to 4 total layers: Layer 0 VIG0/1 + 3 extra layers) pure planner. */
struct baldur_dpu_layer_req {
	uint32_t iova;
	uint32_t stride;
	uint32_t src_x, src_y, dst_x, dst_y, width, height;
	uint8_t  blend_mode; /* 0 = premulti (0x40000600), 1 = opaque (0x40000100) */
	uint8_t  opaque_rgb; /* 0 = ARGB8888 (0x237FF), 1 = XRGB8888 (0x236FF) */
	uint8_t  reserved[2];
};

struct baldur_dpu_layer_plan {
	uint8_t  pipe[2];    /* [0]=left or lone SSPP, [1]=right SSPP (BALDUR_SSPP_NONE if unused) */
	uint8_t  lm_side[2]; /* 0=LM0, 1=LM1 for each pipe */
	uint8_t  pipe_count; /* 0, 1, or 2 */
	uint8_t  opaque_rgb;
	uint8_t  reserved[2];
	struct baldur_dpu_overlay_rect rect[2];
	uint32_t iova;
	uint32_t stride;
	uint32_t lm_sel[2];  /* LM0 / LM1 FG_SRC_SEL */
	uint32_t lm_op;
	uint32_t lm_alpha;
};

struct baldur_dpu_scene_plan {
	struct baldur_dpu_layer_plan extra[BALDUR_DPU_MAX_EXTRA_LAYERS];
	uint32_t active_pipe_mask; /* CTL FETCH/PIPE_ACTIVE bits for extra layers ONLY */
	uint32_t pipe_flush_mask;  /* CTL_FLUSH bits for extra layers ONLY */
	uint8_t  extra_count;      /* active non-empty extra layers (0..3) */
	uint8_t  used_dma4;
	uint8_t  used_int2;
	uint8_t  reserved;
};

uint32_t baldur_dpu_sspp_mdss_base(uint8_t id);
uint32_t baldur_dpu_sspp_fetch_bit(uint8_t id);
uint32_t baldur_dpu_sspp_flush_bit(uint8_t id);
uint8_t  baldur_dpu_sspp_src_sel(uint8_t id);
bool     baldur_dpu_sspp_is_vig(uint8_t id);
bool     baldur_dpu_sspp_needs_int2(uint8_t id);
bool     baldur_dpu_plan_layers(const struct baldur_dpu_layer_req *layers, unsigned count,
                                bool shared, bool dma4_ready, bool int2_ready,
                                struct baldur_dpu_scene_plan *out);

struct baldur_dpu_ctl_regs {
	uint32_t layer0;
	uint32_t layer1;
	uint32_t top;
	uint32_t flush;
	uint32_t intf_active;
	uint32_t fetch_active;
};

struct baldur_dpu_vsync_stats {
	uint32_t storm_limit;
	uint32_t spurious_streak;
	uint32_t spurious_total;
	uint32_t storm_tripped;
	uint32_t dt_samples;
	uint32_t dt_last_us;
	uint32_t dt_min_us;
	uint32_t dt_max_us;
	uint64_t count;
	uint64_t last_abs;
	uint64_t last_cont;
	uint32_t last_frame;
};

uint64_t baldur_dpu_smmu_leaf(uint64_t pa);
uint64_t baldur_dpu_smmu_l1_block(uint64_t pa_1g);
bool     baldur_dpu_validate_vig_pair(uint32_t width, uint32_t height, uint32_t stride,
                                      uint32_t panel_pa, const struct baldur_dpu_vig_regs vig[2]);
int      baldur_dpu_pick_active_ctl(const struct baldur_dpu_ctl_regs ctls[BALDUR_DPU_CTL_COUNT]);
uint32_t baldur_dpu_find_smr_bank(const uint32_t *smrs, const uint32_t *s2crs,
                                  uint32_t nsmr, uint32_t ncb, uint16_t sid,
                                  uint32_t *out_smr_idx, uint32_t *out_s2cr);
uint32_t baldur_dpu_smmu_s2cr_for_bank(uint32_t old_s2cr, uint32_t new_bank);
uint32_t baldur_dpu_pick_free_bank(const uint32_t *smrs, const uint32_t *s2crs,
                                   uint32_t nsmr, const uint32_t *cb_sctlr, uint32_t ncb);

/* Triple-buffered internal panel hardware page-flip state machine (pure C).
 * Guarantees scanout, pending (latched for next VSync), and writing slots are
 * always mutually distinct so a producer never tears an active scanout buffer. */
#define BALDUR_DPU_PANEL_FLIP_SLOTS     3U
#define BALDUR_DPU_PANEL_FLIP_NONE      0xFFU
struct baldur_dpu_panel_flip {
	uint32_t iova[BALDUR_DPU_PANEL_FLIP_SLOTS];
	uint32_t stride;
	uint8_t  scanout;
	uint8_t  pending;
	uint8_t  writing;
	uint8_t  ready;
	bool     active;
};
bool baldur_dpu_panel_flip_init(struct baldur_dpu_panel_flip *f,
                                const uint32_t iovas[BALDUR_DPU_PANEL_FLIP_SLOTS],
                                uint32_t stride);
int  baldur_dpu_panel_flip_acquire(struct baldur_dpu_panel_flip *f);
bool baldur_dpu_panel_flip_submit(struct baldur_dpu_panel_flip *f, int slot, uint32_t *program_iova);
bool baldur_dpu_panel_flip_vblank(struct baldur_dpu_panel_flip *f, uint32_t hw_current_iova,
                                  uint32_t *program_iova);
bool     baldur_dpu_pt_init_tables(uint64_t *pt_va, uint64_t pt_pa,
                                   uint32_t panel_pa, uint64_t panel_bytes);
uint32_t baldur_dpu_pt_map_slot(uint64_t *pt_va, unsigned slot,
                                const uint64_t *pages, unsigned count);
uint32_t baldur_dpu_pt_map_int_slot(uint64_t *pt_va, unsigned layer, unsigned slot,
                                    const uint64_t *pages, unsigned count);
uint32_t baldur_dpu_compute_vfp_vtotal(uint32_t base_vtotal, uint32_t base_hz, uint32_t target_hz);
uint32_t baldur_dpu_ticks_to_us(uint64_t dt_ticks, uint64_t ticks_per_sec);
bool     baldur_dpu_line_in_unsafe_window(uint32_t line, uint32_t vt, uint32_t guard_end, uint32_t guard_start);

/* R165: Stock TB323FU CSOT NT36523 fixed-link-clock dfps_custom (30/60/90/120/144/165 Hz). */
#define BALDUR_DPU_DFPS_MODE_COUNT      6U
#define BALDUR_DPU_DFPS_DSC_W           254U /* DIV_ROUND_UP(952 * 8, 30) */
#define BALDUR_DPU_DFPS_WIDEBUS_D       159U /* DIV_ROUND_UP(952, 6) */

struct baldur_dpu_dfps_mode {
	uint32_t hz;
	uint32_t hbp;
	uint32_t hfp;
	uint32_t hpw;
	uint32_t vbp;
	uint32_t vfp;
	uint32_t vpw;
	uint32_t htotal;
	uint32_t vtotal;
	uint32_t fetch_lines;
};

struct baldur_dpu_dsi_timing {
	uint32_t hw_version;
	uint32_t ctrl;
	uint32_t status;
	uint32_t fifo_status;
	uint32_t video_ctrl;
	uint32_t data_ctrl;
	uint32_t active_h;
	uint32_t active_v;
	uint32_t total;
	uint32_t hsync;
	uint32_t vsync_hpos;
	uint32_t vsync_vpos;
	uint32_t db_mode;
	uint32_t comp_ctrl;
};

struct baldur_dpu_intf_timing {
	uint32_t timing_en;
	uint32_t config;
	uint32_t config2;
	uint32_t hsync_ctl;
	uint32_t vsync_period;
	uint32_t vsync_pulse;
	uint32_t disp_v_start;
	uint32_t disp_v_end;
	uint32_t act_v_start;
	uint32_t act_v_end;
	uint32_t disp_hctl;
	uint32_t act_hctl;
	uint32_t disp_data_hctl;
	uint32_t act_data_hctl;
	uint32_t hsync_skew;
	uint32_t polarity_ctl;
	uint32_t prog_fetch_start;
	uint32_t prog_flush_snap;
	uint32_t prog_dr_start;
	uint32_t avr_control;
};

struct baldur_dpu_dfps_plan {
	uint32_t target_hz;
	uint32_t htotal;
	uint32_t vtotal;
	uint32_t fetch_lines;
	uint32_t dsi_active_h;
	uint32_t dsi_active_v;
	uint32_t dsi_total;
	uint32_t intf_config;
	uint32_t intf_hsync_ctl;
	uint32_t intf_vsync_period;
	uint32_t intf_vsync_pulse;
	uint32_t intf_v_start;
	uint32_t intf_v_end;
	uint32_t intf_hctl;
	uint32_t intf_data_hctl;
	uint32_t intf_prog_fetch_start;
	uint32_t intf_prog_dr_start;
	uint32_t intf_prog_flush_snap;
	bool     has_active_h;
	bool     has_active_v;
	bool     has_data_hctl;
	bool     has_act_data_hctl;
	bool     has_prog_fetch;
	bool     has_flush_snap;
	bool     valid;
};

const struct baldur_dpu_dfps_mode *baldur_dpu_dfps_lookup(uint32_t hz);
uint32_t baldur_dpu_dfps_snap_hz(uint32_t measured_millihz);
bool     baldur_dpu_dfps_validate_baseline(const struct baldur_dpu_dsi_timing dsi[2],
                                           const struct baldur_dpu_intf_timing intf[2],
                                           uint32_t *out_w, uint32_t *out_d,
                                           uint32_t *out_mismatch);
bool     baldur_dpu_dfps_plan(const struct baldur_dpu_dsi_timing *base_dsi,
                              const struct baldur_dpu_intf_timing *base_intf,
                              uint32_t target_hz,
                              struct baldur_dpu_dfps_plan *out);
bool     baldur_dpu_dfps_watchdog_ok(uint32_t target_hz, uint64_t elapsed_us,
                                     uint32_t df1, uint32_t df2,
                                     uint32_t ur1_delta, uint32_t ur2_delta,
                                     uint32_t fifo_err_mask, uint32_t flush_pending);

/* Read-only snapshot. Caller holds the current HPD generation and DP pixel clock. */
void baldur_dpu_log_dp_route(uint32_t generation);

/* Isolated two-slot DP test. The sole DP worker fills both 10 MiB splash
 * slots before begin (slot 0). Keep PIXEL0 and MDSS clocked until end,
 * including failed setup and HPD loss. No call from interrupt context. */
bool baldur_dpu_dp_available(void);
bool baldur_dpu_dp_sample(uint32_t *frame, uint32_t *line);
bool baldur_dpu_dp_position(uint32_t *frame, uint32_t *line);
uint64_t baldur_dpu_dp_vblank_abs(void);
bool baldur_dpu_dp_check_feed(void);
bool baldur_dpu_dp_feed_lost(void);
bool baldur_dpu_dp_flip(uint32_t slot);
bool baldur_dpu_dp_flip_ext(uint32_t target_addr, uint32_t target_stride, uint32_t slot_tag);
void baldur_dpu_dp_end(void);

/* Pure-C 4-slot LRU IOVA cache for external DP SMMU zero-copy scanout.
 * Guarantees shown_slot and pending_slot are NEVER evicted on cache miss,
 * and rejects same-slot hits against shown_slot so DMA2/3 never scans a
 * re-submitted surface in place. */
struct baldur_dpu_zc_entry {
	uint64_t cookie;
	uint64_t base_off;
	uint64_t pa_hash;
	uint64_t last_use;
	uint32_t page_count;
	uint32_t iova;
	bool     valid;
};

struct baldur_dpu_zc_cache {
	struct baldur_dpu_zc_entry slots[BALDUR_DPU_SLOTS];
	uint64_t clock;
	int      shown_slot;
	int      pending_slot;
	uint64_t hits;
	uint64_t misses;
	uint64_t evictions;
	uint64_t same_slot_rejects;
};

uint64_t baldur_dpu_zc_hash_pages(const uint64_t *pages, uint32_t page_count);
void     baldur_dpu_zc_init(struct baldur_dpu_zc_cache *c);
int      baldur_dpu_zc_lookup_or_pick(struct baldur_dpu_zc_cache *c,
                                      uint64_t cookie, uint64_t base_off, uint32_t page_count,
                                      uint64_t pa_hash, bool *out_hit);
bool     baldur_dpu_zc_commit(struct baldur_dpu_zc_cache *c, int slot,
                              uint64_t cookie, uint64_t base_off, uint32_t page_count,
                              uint64_t pa_hash, uint32_t iova);
int      baldur_dpu_zc_on_latched(struct baldur_dpu_zc_cache *c, int latched_slot);
void     baldur_dpu_zc_cancel_pending(struct baldur_dpu_zc_cache *c);
void     baldur_dpu_zc_invalidate_all(struct baldur_dpu_zc_cache *c);
unsigned baldur_dpu_zc_active_count(const struct baldur_dpu_zc_cache *c);

/* Runtime-controlled External DP SMMU Phase 1 (takeover) & Phase 2A (zero-copy) */
int      baldur_dpu_ext_smmu_set(int mode);
int      baldur_dpu_ext_smmu_get(void);
bool     baldur_dpu_ext_smmu_zc_ready(void);
size_t   baldur_dpu_ext_smmu_format(char *buf, size_t cap);
bool     baldur_dpu_ext_zc_map(uint64_t cookie, uint64_t base_off,
                               const uint64_t *pages, uint32_t page_count,
                               uint32_t *out_iova, int *out_slot);
void     baldur_dpu_ext_zc_latched(int latched_slot);
void     baldur_dpu_ext_zc_cancel(void);
void     baldur_dpu_ext_zc_reset_active(void);

/* Backlight curve helpers (16.16 fixed-point nits / milliNits / slider -> 12-bit 0..4095) */
uint16_t baldur_bl_nits_to_level(int32_t fixed_nits_16_16, uint32_t max_nits);
uint16_t baldur_bl_millinits_to_level(int32_t milli_nits, uint32_t max_nits);
uint16_t baldur_bl_slider_to_level(int32_t fixed_frac_16_16);

#ifdef __cplusplus
}
#endif

#endif /* BALDUR_DPU_PROTO_H */
