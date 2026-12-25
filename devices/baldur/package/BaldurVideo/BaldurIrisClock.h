/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * GCC Video + VIDEO_CC (Taycan-EKO-T PLL0..3, RCGs, CBCRs, 5 GDSCs, ARES) Driver.
 * Pure freestanding C11, host ASan/UBSan testable.
 */
#ifndef BALDUR_IRIS_CLOCK_H
#define BALDUR_IRIS_CLOCK_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum baldur_iris_clk_region {
	BALDUR_IRIS_REG_GCC     = 0U,
	BALDUR_IRIS_REG_VIDEOCC = 1U,
};

struct baldur_iris_clk_ops {
	void     *ctx;
	uint32_t (*rd32)(void *ctx, uint32_t region, uint32_t off);
	void     (*wr32)(void *ctx, uint32_t region, uint32_t off, uint32_t val);
	void     (*udelay)(void *ctx, uint32_t us);
};

/* GCC offsets (0x00100000) */
#define BALDUR_GCC_VIDEO_AHB_CBCR         0x32004U
#define BALDUR_GCC_VIDEO_AXI0_CBCR        0x32018U
#define BALDUR_GCC_VIDEO_AXI1_CBCR        0x3202CU
#define BALDUR_GCC_VIDEO_XO_CBCR          0x32040U

/* VIDEO_CC offsets (0x020F0000) */
#define BALDUR_VCC_PLL0_OFF               0x0000U /* 360 MHz (MVS0C) */
#define BALDUR_VCC_PLL1_OFF               0x1000U /* 480 MHz (MVS0)  */
#define BALDUR_VCC_PLL2_OFF               0x2000U /* 480 MHz (MVS0B) */
#define BALDUR_VCC_PLL3_OFF               0x3000U /* 480 MHz (MVS0A) */

#define BALDUR_VCC_MVS0A_RCG              0x8000U
#define BALDUR_VCC_MVS0B_RCG              0x8018U
#define BALDUR_VCC_MVS0_RCG               0x8030U
#define BALDUR_VCC_MVS0C_RCG              0x8048U

#define BALDUR_VCC_MVS0A_GDSCR            0x807CU
#define BALDUR_VCC_MVS0A_CLK              0x8090U
#define BALDUR_VCC_MVS0_GDSCR             0x80A8U
#define BALDUR_VCC_MVS0B_CLK              0x80BCU
#define BALDUR_VCC_MVS0_CLK               0x80D0U
#define BALDUR_VCC_MVS0_FREERUN_CLK       0x80E0U
#define BALDUR_VCC_MVS0_FREERUN_MEM       0x80E4U
#define BALDUR_VCC_VPP1_GDSCR             0x80F4U
#define BALDUR_VCC_VPP1_CLK               0x8108U
#define BALDUR_VCC_VPP1_FREERUN_CLK       0x8118U
#define BALDUR_VCC_VPP0_GDSCR             0x8120U
#define BALDUR_VCC_VPP0_CLK               0x8134U
#define BALDUR_VCC_VPP0_FREERUN_CLK       0x8144U
#define BALDUR_VCC_MVS0C_GDSCR            0x814CU
#define BALDUR_VCC_MVS0C_CLK              0x8164U
#define BALDUR_VCC_MVS0C_FREERUN_CLK      0x8174U
#define BALDUR_VCC_AHB_CLK                0x817CU
#define BALDUR_VCC_XO_CLK                 0x81ACU
#define BALDUR_VCC_TS_XO_CLK              0x81B0U
#define BALDUR_VCC_SLEEP_CLK              0x81BCU
#define BALDUR_VCC_SPARE1                 0x9F24U

/* Efuse disable masks from WRAPPER_EFUSE_MONITOR (0xB0008) */
#define BALDUR_IRIS_EFUSE_DISABLE_APV     (1U << 27)
#define BALDUR_IRIS_EFUSE_DISABLE_VPP1    (1U << 28)
#define BALDUR_IRIS_EFUSE_DISABLE_VPP0    (1U << 29)

bool baldur_iris_clock_configure(const struct baldur_iris_clk_ops *ops);
bool baldur_iris_clock_controller_on(const struct baldur_iris_clk_ops *ops);
bool baldur_iris_clock_hardware_on(const struct baldur_iris_clk_ops *ops, uint32_t efuse);
bool baldur_iris_clock_set_hwmode(const struct baldur_iris_clk_ops *ops, uint32_t efuse, bool hw_mode);
void baldur_iris_clock_hardware_off(const struct baldur_iris_clk_ops *ops, uint32_t efuse);
void baldur_iris_clock_controller_off(const struct baldur_iris_clk_ops *ops);
void baldur_iris_clock_bulk_ares(const struct baldur_iris_clk_ops *ops);

#ifdef __cplusplus
}
#endif

#endif /* BALDUR_IRIS_CLOCK_H */
