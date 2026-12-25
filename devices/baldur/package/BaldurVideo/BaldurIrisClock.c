/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * GCC Video + VIDEO_CC (Taycan-EKO-T PLL0..3, RCGs, CBCRs, 5 GDSCs, ARES) Driver.
 */
#include "BaldurIrisClock.h"

#define BIT(n) (1U << (n))

/* Taycan-EKO-T PLL offsets (clk_lucid_evo_pll_configure) */
#define PLL_MODE           0x00U
#define PLL_OPMODE         0x04U
#define PLL_STATE          0x08U
#define PLL_L_VAL          0x10U
#define PLL_ALPHA_VAL      0x14U
#define PLL_USER_CTL       0x18U
#define PLL_USER_CTL_U     0x1CU
#define PLL_CONFIG_CTL     0x20U
#define PLL_CONFIG_CTL_U   0x24U
#define PLL_CONFIG_CTL_U1  0x28U

#define PLL_OUTCTRL        BIT(0)
#define PLL_RESET_N        BIT(2)
#define PLL_LOCK_DET       BIT(31)
#define PLL_OUT_MASK       0x7U /* MAIN | EVEN | ODD */

#define RCG_CMD            0x00U
#define RCG_CFG            0x04U
#define RCG_CMD_UPDATE     BIT(0)
#define RCG_CMD_ROOT_EN    BIT(1)
#define RCG_CMD_ROOT_OFF   BIT(31)
#define RCG_CFG_HW_CLK_CTL BIT(20)
#define RCG_CFG_MASK       (0x1FU | (0x7U << 8) | (0x3U << 12) | RCG_CFG_HW_CLK_CTL)

#define CBCR_ENABLE        BIT(0)
#define CBCR_HWCG          BIT(1)
#define CBCR_ARES          BIT(2)
#define CBCR_CLK_OFF       BIT(31)

#define GDSC_SW_COLLAPSE   BIT(0)
#define GDSC_HW_CONTROL    BIT(1)
#define GDSC_SW_OVERRIDE   BIT(2)
#define GDSC_RETAIN_FF_EN  BIT(11)
#define GDSC_PWR_ON_CFG    BIT(16) /* in gdscr + 0x04 */

static uint32_t r32(const struct baldur_iris_clk_ops *o, uint32_t reg, uint32_t off)
{
	return o->rd32(o->ctx, reg, off);
}

static void w32(const struct baldur_iris_clk_ops *o, uint32_t reg, uint32_t off, uint32_t val)
{
	o->wr32(o->ctx, reg, off, val);
}

static bool poll_bits(const struct baldur_iris_clk_ops *o, uint32_t reg, uint32_t off,
                      uint32_t mask, uint32_t want, uint32_t loops, uint32_t step_us)
{
	for (uint32_t i = 0U; i < loops; ++i) {
		if ((r32(o, reg, off) & mask) == want) return true;
		o->udelay(o->ctx, step_us);
	}
	return (r32(o, reg, off) & mask) == want;
}

static bool cbcr_enable(const struct baldur_iris_clk_ops *o, uint32_t reg, uint32_t off, bool skip_halt)
{
	uint32_t v = r32(o, reg, off);
	w32(o, reg, off, v | CBCR_ENABLE);
	/* Skip halt check when explicit or branch is in hardware clock-gating (HWCG) mode. */
	if (skip_halt || (v & CBCR_HWCG) != 0U) {
		o->udelay(o->ctx, 5U);
		return true;
	}
	return poll_bits(o, reg, off, CBCR_CLK_OFF, 0U, 200U, 5U);
}

static void cbcr_disable(const struct baldur_iris_clk_ops *o, uint32_t reg, uint32_t off)
{
	uint32_t v = r32(o, reg, off);
	w32(o, reg, off, v & ~CBCR_ENABLE);
	o->udelay(o->ctx, 5U);
}

static void pll_configure(const struct baldur_iris_clk_ops *o, uint32_t base,
                          uint32_t l_val, uint32_t alpha_val)
{
	/* Taycan-EKO-T / Lucid-EVO: cal_l = 0x48 << 16 (no <<24 ringosc bits). */
	w32(o, BALDUR_IRIS_REG_VIDEOCC, base + PLL_L_VAL,         l_val | (0x48U << 16));
	w32(o, BALDUR_IRIS_REG_VIDEOCC, base + PLL_ALPHA_VAL,     alpha_val);
	w32(o, BALDUR_IRIS_REG_VIDEOCC, base + PLL_CONFIG_CTL,    0x25C400E7U);
	w32(o, BALDUR_IRIS_REG_VIDEOCC, base + PLL_CONFIG_CTL_U,  0x0A8062E0U);
	w32(o, BALDUR_IRIS_REG_VIDEOCC, base + PLL_CONFIG_CTL_U1, 0xF51DEA20U);
	w32(o, BALDUR_IRIS_REG_VIDEOCC, base + PLL_USER_CTL,      0x00000008U);
	w32(o, BALDUR_IRIS_REG_VIDEOCC, base + PLL_USER_CTL_U,    0x00000002U);
}

static bool pll_enable(const struct baldur_iris_clk_ops *o, uint32_t base)
{
	w32(o, BALDUR_IRIS_REG_VIDEOCC, base + PLL_OPMODE, 0U); /* STANDBY */
	uint32_t mode = r32(o, BALDUR_IRIS_REG_VIDEOCC, base + PLL_MODE);
	w32(o, BALDUR_IRIS_REG_VIDEOCC, base + PLL_MODE, mode | PLL_RESET_N);
	o->udelay(o->ctx, 20U);
	w32(o, BALDUR_IRIS_REG_VIDEOCC, base + PLL_OPMODE, 1U); /* RUN */
	if (!poll_bits(o, BALDUR_IRIS_REG_VIDEOCC, base + PLL_MODE, PLL_LOCK_DET, PLL_LOCK_DET, 200U, 10U)) {
		return false;
	}
	uint32_t uc = r32(o, BALDUR_IRIS_REG_VIDEOCC, base + PLL_USER_CTL);
	w32(o, BALDUR_IRIS_REG_VIDEOCC, base + PLL_USER_CTL, uc | PLL_OUT_MASK);
	mode = r32(o, BALDUR_IRIS_REG_VIDEOCC, base + PLL_MODE);
	w32(o, BALDUR_IRIS_REG_VIDEOCC, base + PLL_MODE, mode | PLL_OUTCTRL);
	return true;
}

static void pll_disable(const struct baldur_iris_clk_ops *o, uint32_t base)
{
	uint32_t mode = r32(o, BALDUR_IRIS_REG_VIDEOCC, base + PLL_MODE);
	w32(o, BALDUR_IRIS_REG_VIDEOCC, base + PLL_MODE, mode & ~PLL_OUTCTRL);
	uint32_t uc = r32(o, BALDUR_IRIS_REG_VIDEOCC, base + PLL_USER_CTL);
	w32(o, BALDUR_IRIS_REG_VIDEOCC, base + PLL_USER_CTL, uc & ~PLL_OUT_MASK);
	w32(o, BALDUR_IRIS_REG_VIDEOCC, base + PLL_OPMODE, 0U); /* STANDBY */
}

static bool rcg_set(const struct baldur_iris_clk_ops *o, uint32_t base,
                    uint32_t src_sel, uint32_t hid_div, bool hw_clk_ctrl)
{
	/* Shared RCG2 protocol: force ROOT_EN, wait !ROOT_OFF, program CFG (with HW_CLK_CTL
	 * for Kaanapali video RCGs), latch UPDATE, wait !UPDATE, then clear ROOT_EN. */
	uint32_t cmd = r32(o, BALDUR_IRIS_REG_VIDEOCC, base + RCG_CMD);
	w32(o, BALDUR_IRIS_REG_VIDEOCC, base + RCG_CMD, cmd | RCG_CMD_ROOT_EN);
	bool ok = poll_bits(o, BALDUR_IRIS_REG_VIDEOCC, base + RCG_CMD, RCG_CMD_ROOT_OFF, 0U, 500U, 1U);
	if (ok) {
		const uint32_t prev = r32(o, BALDUR_IRIS_REG_VIDEOCC, base + RCG_CFG);
		const uint32_t cfg = (prev & ~RCG_CFG_MASK) |
		                     (hid_div & 0x1FU) | ((src_sel & 0x7U) << 8) |
		                     (hw_clk_ctrl ? RCG_CFG_HW_CLK_CTL : 0U);
		w32(o, BALDUR_IRIS_REG_VIDEOCC, base + RCG_CFG, cfg);
		cmd = r32(o, BALDUR_IRIS_REG_VIDEOCC, base + RCG_CMD);
		w32(o, BALDUR_IRIS_REG_VIDEOCC, base + RCG_CMD, cmd | RCG_CMD_UPDATE);
		ok = poll_bits(o, BALDUR_IRIS_REG_VIDEOCC, base + RCG_CMD, RCG_CMD_UPDATE, 0U, 500U, 1U);
	}
	cmd = r32(o, BALDUR_IRIS_REG_VIDEOCC, base + RCG_CMD);
	w32(o, BALDUR_IRIS_REG_VIDEOCC, base + RCG_CMD, cmd & ~RCG_CMD_ROOT_EN);
	return ok;
}

static void gdsc_init(const struct baldur_iris_clk_ops *o, uint32_t gdscr,
                      uint32_t en_few, uint32_t en_rest, uint32_t clk_dis)
{
	uint32_t v = r32(o, BALDUR_IRIS_REG_VIDEOCC, gdscr);
	/* Clear HW_CONTROL + SW_OVERRIDE; wait fields: en_rest[23:20], en_few[19:16], clk_dis[15:12]. */
	v &= ~(GDSC_HW_CONTROL | GDSC_SW_OVERRIDE | (0xFFFU << 12));
	v |= ((en_rest & 0xFU) << 20) | ((en_few & 0xFU) << 16) | ((clk_dis & 0xFU) << 12);
	w32(o, BALDUR_IRIS_REG_VIDEOCC, gdscr, v);
}

static bool gdsc_on(const struct baldur_iris_clk_ops *o, uint32_t gdscr)
{
	uint32_t v = r32(o, BALDUR_IRIS_REG_VIDEOCC, gdscr);
	v &= ~(GDSC_SW_COLLAPSE | GDSC_HW_CONTROL);
	w32(o, BALDUR_IRIS_REG_VIDEOCC, gdscr, v);
	if (!poll_bits(o, BALDUR_IRIS_REG_VIDEOCC, gdscr + 4U, GDSC_PWR_ON_CFG, GDSC_PWR_ON_CFG, 200U, 10U)) {
		return false;
	}
	o->udelay(o->ctx, 1U);
	v = r32(o, BALDUR_IRIS_REG_VIDEOCC, gdscr);
	w32(o, BALDUR_IRIS_REG_VIDEOCC, gdscr, v | GDSC_RETAIN_FF_EN);
	return true;
}

static bool gdsc_set_hw(const struct baldur_iris_clk_ops *o, uint32_t gdscr, bool hw)
{
	uint32_t v = r32(o, BALDUR_IRIS_REG_VIDEOCC, gdscr);
	if (hw) {
		w32(o, BALDUR_IRIS_REG_VIDEOCC, gdscr, v | GDSC_HW_CONTROL);
		o->udelay(o->ctx, 5U);
		return true;
	}
	w32(o, BALDUR_IRIS_REG_VIDEOCC, gdscr, v & ~GDSC_HW_CONTROL);
	return poll_bits(o, BALDUR_IRIS_REG_VIDEOCC, gdscr + 4U, GDSC_PWR_ON_CFG, GDSC_PWR_ON_CFG, 200U, 10U);
}

static void gdsc_off(const struct baldur_iris_clk_ops *o, uint32_t gdscr)
{
	uint32_t v = r32(o, BALDUR_IRIS_REG_VIDEOCC, gdscr);
	v &= ~GDSC_HW_CONTROL;
	v |= GDSC_SW_COLLAPSE;
	w32(o, BALDUR_IRIS_REG_VIDEOCC, gdscr, v);
	(void)poll_bits(o, BALDUR_IRIS_REG_VIDEOCC, gdscr + 4U, GDSC_PWR_ON_CFG, 0U, 200U, 10U);
}

bool baldur_iris_clock_configure(const struct baldur_iris_clk_ops *ops)
{
	if (!ops || !ops->rd32 || !ops->wr32 || !ops->udelay) return false;

	/* Enable GCC video AHB & XO branches before touching VIDEO_CC MMIO. */
	if (!cbcr_enable(ops, BALDUR_IRIS_REG_GCC, BALDUR_GCC_VIDEO_AHB_CBCR, false)) return false;
	if (!cbcr_enable(ops, BALDUR_IRIS_REG_GCC, BALDUR_GCC_VIDEO_XO_CBCR, false)) return false;

	/* Kaanapali videocc quirks: VIDEO_CC_SPARE1 bit0 + 5x ACCU_CFG_MASK (0x1f << 21). */
	w32(ops, BALDUR_IRIS_REG_VIDEOCC, BALDUR_VCC_SPARE1,
	    r32(ops, BALDUR_IRIS_REG_VIDEOCC, BALDUR_VCC_SPARE1) | BIT(0));
	static const uint32_t kAccuOffs[5] = { 0x8088U, 0x80B4U, 0x8100U, 0x812CU, 0x8158U };
	for (uint32_t i = 0U; i < 5U; ++i) {
		uint32_t v = r32(ops, BALDUR_IRIS_REG_VIDEOCC, kAccuOffs[i]);
		w32(ops, BALDUR_IRIS_REG_VIDEOCC, kAccuOffs[i], v | (0x1FU << 21));
	}

	/* Configure Taycan-EKO-T PLL0..PLL3 for NOM-safe Kaanapali OPP (666 MHz ctrl / 444 MHz core). */
	pll_configure(ops, BALDUR_VCC_PLL0_OFF, 0x22U, 0xB000U); /* 666 MHz */
	pll_configure(ops, BALDUR_VCC_PLL1_OFF, 0x2EU, 0x4000U); /* 888 MHz */
	pll_configure(ops, BALDUR_VCC_PLL2_OFF, 0x2EU, 0x4000U); /* 888 MHz */
	pll_configure(ops, BALDUR_VCC_PLL3_OFF, 0x2EU, 0x4000U); /* 888 MHz */

	/* Enable VIDEO_CC critical always-on branches. */
	if (!cbcr_enable(ops, BALDUR_IRIS_REG_VIDEOCC, BALDUR_VCC_AHB_CLK, false)) return false;
	(void)cbcr_enable(ops, BALDUR_IRIS_REG_VIDEOCC, BALDUR_VCC_SLEEP_CLK, true);
	(void)cbcr_enable(ops, BALDUR_IRIS_REG_VIDEOCC, BALDUR_VCC_TS_XO_CLK, true);
	(void)cbcr_enable(ops, BALDUR_IRIS_REG_VIDEOCC, BALDUR_VCC_XO_CLK, true);

	/* Initialize all 5 VIDEO_CC GDSCs with Kaanapali wait timings. */
	gdsc_init(ops, BALDUR_VCC_MVS0C_GDSCR, 2U, 2U, 6U);
	gdsc_init(ops, BALDUR_VCC_MVS0_GDSCR,  2U, 2U, 6U);
	gdsc_init(ops, BALDUR_VCC_VPP0_GDSCR,  2U, 2U, 0xFU);
	gdsc_init(ops, BALDUR_VCC_VPP1_GDSCR,  2U, 2U, 0xFU);
	gdsc_init(ops, BALDUR_VCC_MVS0A_GDSCR, 2U, 2U, 0xFU);
	return true;
}

bool baldur_iris_clock_controller_on(const struct baldur_iris_clk_ops *ops)
{
	if (!ops) return false;
	if (!gdsc_on(ops, BALDUR_VCC_MVS0C_GDSCR)) return false;
	if (!pll_enable(ops, BALDUR_VCC_PLL0_OFF)) return false;
	if (!rcg_set(ops, BALDUR_VCC_MVS0C_RCG, 1U, 1U, true)) return false; /* 666 MHz, HW_CLK_CTL */
	(void)cbcr_enable(ops, BALDUR_IRIS_REG_GCC, BALDUR_GCC_VIDEO_AXI1_CBCR, true);
	if (!cbcr_enable(ops, BALDUR_IRIS_REG_VIDEOCC, BALDUR_VCC_MVS0C_FREERUN_CLK, false)) return false;
	if (!cbcr_enable(ops, BALDUR_IRIS_REG_VIDEOCC, BALDUR_VCC_MVS0C_CLK, false)) return false;
	return true;
}

bool baldur_iris_clock_hardware_on(const struct baldur_iris_clk_ops *ops, uint32_t efuse)
{
	if (!ops) return false;
	if (!gdsc_on(ops, BALDUR_VCC_MVS0_GDSCR)) return false;
	if ((efuse & BALDUR_IRIS_EFUSE_DISABLE_VPP0) == 0U && !gdsc_on(ops, BALDUR_VCC_VPP0_GDSCR)) return false;
	if ((efuse & BALDUR_IRIS_EFUSE_DISABLE_VPP1) == 0U && !gdsc_on(ops, BALDUR_VCC_VPP1_GDSCR)) return false;

	if (!pll_enable(ops, BALDUR_VCC_PLL1_OFF)) return false;
	if (!pll_enable(ops, BALDUR_VCC_PLL2_OFF)) return false;
	if (!pll_enable(ops, BALDUR_VCC_PLL3_OFF)) return false;

	if (!rcg_set(ops, BALDUR_VCC_MVS0_RCG,  1U, 3U, true)) return false; /* 444 MHz, HW_CLK_CTL */
	if (!rcg_set(ops, BALDUR_VCC_MVS0B_RCG, 1U, 3U, true)) return false; /* 444 MHz, HW_CLK_CTL */
	if (!rcg_set(ops, BALDUR_VCC_MVS0A_RCG, 1U, 3U, true)) return false; /* 444 MHz, HW_CLK_CTL */

	(void)cbcr_enable(ops, BALDUR_IRIS_REG_GCC, BALDUR_GCC_VIDEO_AXI0_CBCR, true);

	/* MVS0_FREERUN_CLK inverted memory enable at 0x80E4: clear BIT(3) and poll 0xC00 == 0xC00. */
	uint32_t mem = r32(ops, BALDUR_IRIS_REG_VIDEOCC, BALDUR_VCC_MVS0_FREERUN_MEM);
	w32(ops, BALDUR_IRIS_REG_VIDEOCC, BALDUR_VCC_MVS0_FREERUN_MEM, mem & ~BIT(3));
	for (uint32_t i = 0U; i < 100U; ++i) {
		if ((r32(ops, BALDUR_IRIS_REG_VIDEOCC, BALDUR_VCC_MVS0_FREERUN_MEM) & 0xC00U) == 0xC00U) break;
		ops->udelay(ops->ctx, 10U);
	}
	if (!cbcr_enable(ops, BALDUR_IRIS_REG_VIDEOCC, BALDUR_VCC_MVS0_FREERUN_CLK, false)) return false;
	if (!cbcr_enable(ops, BALDUR_IRIS_REG_VIDEOCC, BALDUR_VCC_MVS0_CLK, false)) return false;
	if (!cbcr_enable(ops, BALDUR_IRIS_REG_VIDEOCC, BALDUR_VCC_MVS0B_CLK, false)) return false;
	if ((efuse & BALDUR_IRIS_EFUSE_DISABLE_VPP0) == 0U) {
		(void)cbcr_enable(ops, BALDUR_IRIS_REG_VIDEOCC, BALDUR_VCC_VPP0_CLK, false);
	}
	if ((efuse & BALDUR_IRIS_EFUSE_DISABLE_VPP1) == 0U) {
		(void)cbcr_enable(ops, BALDUR_IRIS_REG_VIDEOCC, BALDUR_VCC_VPP1_CLK, false);
	}
	if ((efuse & BALDUR_IRIS_EFUSE_DISABLE_APV) == 0U) {
		if (!gdsc_on(ops, BALDUR_VCC_MVS0A_GDSCR)) return false;
		(void)cbcr_enable(ops, BALDUR_IRIS_REG_VIDEOCC, BALDUR_VCC_MVS0A_CLK, false);
	}
	return true;
}

bool baldur_iris_clock_set_hwmode(const struct baldur_iris_clk_ops *ops, uint32_t efuse, bool hw_mode)
{
	if (!ops) return false;
	bool ok = gdsc_set_hw(ops, BALDUR_VCC_MVS0_GDSCR, hw_mode);
	if ((efuse & BALDUR_IRIS_EFUSE_DISABLE_VPP0) == 0U) {
		ok = gdsc_set_hw(ops, BALDUR_VCC_VPP0_GDSCR, hw_mode) && ok;
	}
	if ((efuse & BALDUR_IRIS_EFUSE_DISABLE_VPP1) == 0U) {
		ok = gdsc_set_hw(ops, BALDUR_VCC_VPP1_GDSCR, hw_mode) && ok;
	}
	if ((efuse & BALDUR_IRIS_EFUSE_DISABLE_APV) == 0U) {
		ok = gdsc_set_hw(ops, BALDUR_VCC_MVS0A_GDSCR, hw_mode) && ok;
	}
	return ok;
}

void baldur_iris_clock_hardware_off(const struct baldur_iris_clk_ops *ops, uint32_t efuse)
{
	if (!ops) return;
	if ((efuse & BALDUR_IRIS_EFUSE_DISABLE_APV) == 0U) {
		cbcr_disable(ops, BALDUR_IRIS_REG_VIDEOCC, BALDUR_VCC_MVS0A_CLK);
		gdsc_off(ops, BALDUR_VCC_MVS0A_GDSCR);
	}
	if ((efuse & BALDUR_IRIS_EFUSE_DISABLE_VPP1) == 0U) {
		cbcr_disable(ops, BALDUR_IRIS_REG_VIDEOCC, BALDUR_VCC_VPP1_CLK);
	}
	if ((efuse & BALDUR_IRIS_EFUSE_DISABLE_VPP0) == 0U) {
		cbcr_disable(ops, BALDUR_IRIS_REG_VIDEOCC, BALDUR_VCC_VPP0_CLK);
	}
	cbcr_disable(ops, BALDUR_IRIS_REG_VIDEOCC, BALDUR_VCC_MVS0B_CLK);
	cbcr_disable(ops, BALDUR_IRIS_REG_VIDEOCC, BALDUR_VCC_MVS0_CLK);
	cbcr_disable(ops, BALDUR_IRIS_REG_VIDEOCC, BALDUR_VCC_MVS0_FREERUN_CLK);
	uint32_t mem = r32(ops, BALDUR_IRIS_REG_VIDEOCC, BALDUR_VCC_MVS0_FREERUN_MEM);
	w32(ops, BALDUR_IRIS_REG_VIDEOCC, BALDUR_VCC_MVS0_FREERUN_MEM, mem | BIT(3));
	cbcr_disable(ops, BALDUR_IRIS_REG_GCC, BALDUR_GCC_VIDEO_AXI0_CBCR);

	(void)rcg_set(ops, BALDUR_VCC_MVS0A_RCG, 0U, 0U, false);
	(void)rcg_set(ops, BALDUR_VCC_MVS0B_RCG, 0U, 0U, false);
	(void)rcg_set(ops, BALDUR_VCC_MVS0_RCG,  0U, 0U, false);
	pll_disable(ops, BALDUR_VCC_PLL3_OFF);
	pll_disable(ops, BALDUR_VCC_PLL2_OFF);
	pll_disable(ops, BALDUR_VCC_PLL1_OFF);

	if ((efuse & BALDUR_IRIS_EFUSE_DISABLE_VPP1) == 0U) gdsc_off(ops, BALDUR_VCC_VPP1_GDSCR);
	if ((efuse & BALDUR_IRIS_EFUSE_DISABLE_VPP0) == 0U) gdsc_off(ops, BALDUR_VCC_VPP0_GDSCR);
	gdsc_off(ops, BALDUR_VCC_MVS0_GDSCR);
}

void baldur_iris_clock_controller_off(const struct baldur_iris_clk_ops *ops)
{
	if (!ops) return;
	cbcr_disable(ops, BALDUR_IRIS_REG_VIDEOCC, BALDUR_VCC_MVS0C_CLK);
	cbcr_disable(ops, BALDUR_IRIS_REG_VIDEOCC, BALDUR_VCC_MVS0C_FREERUN_CLK);
	cbcr_disable(ops, BALDUR_IRIS_REG_GCC, BALDUR_GCC_VIDEO_AXI1_CBCR);
	(void)rcg_set(ops, BALDUR_VCC_MVS0C_RCG, 0U, 0U, false);
	pll_disable(ops, BALDUR_VCC_PLL0_OFF);
	gdsc_off(ops, BALDUR_VCC_MVS0C_GDSCR);
}

void baldur_iris_clock_bulk_ares(const struct baldur_iris_clk_ops *ops)
{
	if (!ops) return;
	static const struct { uint32_t reg; uint32_t off; } kResets[4] = {
		{ BALDUR_IRIS_REG_GCC,     BALDUR_GCC_VIDEO_AXI0_CBCR },
		{ BALDUR_IRIS_REG_GCC,     BALDUR_GCC_VIDEO_AXI1_CBCR },
		{ BALDUR_IRIS_REG_VIDEOCC, BALDUR_VCC_MVS0C_FREERUN_CLK },
		{ BALDUR_IRIS_REG_VIDEOCC, BALDUR_VCC_MVS0_FREERUN_CLK },
	};
	for (uint32_t i = 0U; i < 4U; ++i) {
		uint32_t v = r32(ops, kResets[i].reg, kResets[i].off);
		w32(ops, kResets[i].reg, kResets[i].off, v | CBCR_ARES);
	}
	ops->udelay(ops->ctx, 50U);
	for (uint32_t i = 0U; i < 4U; ++i) {
		uint32_t v = r32(ops, kResets[i].reg, kResets[i].off);
		w32(ops, kResets[i].reg, kResets[i].off, v & ~CBCR_ARES);
	}
	ops->udelay(ops->ctx, 50U);
}
