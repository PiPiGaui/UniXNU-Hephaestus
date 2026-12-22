/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * SM8850P (Kaanapali) QMP v8 USB3-DP Combo PHY (0x088E8000, size 0x4000)
 * verified offsets (`qmp_combo_offsets_v8`) and 4 nm DP SERDES/TX/rate tables
 * (`qmp_v6_n4_dp_serdes_tbl`, `qmp_v6_dp_tx_tbl`, `qmp_v6_dp_serdes_tbl_*`,
 * swing/pre-emphasis tables) from mainline Linux `phy-qcom-qmp-combo.c` +
 * TB323FU patch `0096-phy-qcom-qmp-combo-Add-Kaanapali-USB3-DP-PHY.patch`.
 */
#ifndef BALDUR_QMP_V8_TABLES_H
#define BALDUR_QMP_V8_TABLES_H

#include <stdint.h>

#ifdef __APPLE__
#define BALDUR_QMP_RO __attribute__((section("__DATA_CONST,__const")))
#else
#define BALDUR_QMP_RO
#endif

/* Kaanapali qmp_combo_offsets_v8 (base 0x088E8000, size 0x4000) */
#define BALDUR_QMP8_COM_OFF          0x0000U
#define BALDUR_QMP8_USB3_SERDES_OFF  0x1000U
#define BALDUR_QMP8_USB3_TXA_OFF     0x1400U
#define BALDUR_QMP8_USB3_RXA_OFF     0x1600U
#define BALDUR_QMP8_USB3_TXB_OFF     0x1800U
#define BALDUR_QMP8_USB3_RXB_OFF     0x1A00U
#define BALDUR_QMP8_USB3_PCS_MISC    0x1C00U
#define BALDUR_QMP8_USB3_PCS_OFF     0x1E00U
#define BALDUR_QMP8_USB3_PCS_AON     0x2000U
#define BALDUR_QMP8_USB3_PCS_USB     0x2100U
#define BALDUR_QMP8_DP_SERDES_OFF    0x3000U
#define BALDUR_QMP8_DP_TX0_OFF       0x3400U
#define BALDUR_QMP8_DP_TX1_OFF       0x3800U
#define BALDUR_QMP8_DP_PHY_OFF       0x3C00U

/* QMP COM registers (relative to COM_OFF) */
#define BALDUR_QMP_COM_PHY_MODE_CTRL   0x000U
#define BALDUR_QMP_COM_SW_RESET        0x004U
#define BALDUR_QMP_COM_POWER_DOWN_CTRL 0x008U
#define BALDUR_QMP_COM_SWI_CTRL        0x00CU
#define BALDUR_QMP_COM_TYPEC_CTRL      0x010U
#define BALDUR_QMP_COM_RESET_OVRD_CTRL 0x01CU

/* QMP DP SERDES / TX / PHY registers */
#define BALDUR_QMP_SERDES_BIAS_CLKBUF    0x0DCU
#define BALDUR_QMP_SERDES_RESETSM_CNTRL  0x118U
#define BALDUR_QMP_SERDES_CMN_STATUS     0x1D0U
#define BALDUR_QMP_SERDES_C_READY_STATUS 0x1F8U

#define BALDUR_QMP_TX_EMP_POST1_LVL      0x00CU
#define BALDUR_QMP_TX_DRV_LVL            0x014U
#define BALDUR_QMP_TX_TRANS_BIAS_EN      0x054U
#define BALDUR_QMP_TX_HIGHZ_DRVR_EN      0x058U
#define BALDUR_QMP_TX_POL_INV            0x05CU

#define BALDUR_QMP_DP_PHY_CFG            0x010U
#define BALDUR_QMP_DP_PHY_CFG1           0x014U
#define BALDUR_QMP_DP_PHY_PD_CTL         0x018U
#define BALDUR_QMP_DP_PHY_MODE           0x01CU
#define BALDUR_QMP_DP_PHY_AUX_CFG0       0x020U
#define BALDUR_QMP_DP_PHY_AUX_CFG1       0x024U
#define BALDUR_QMP_DP_PHY_AUX_CFG2       0x028U
#define BALDUR_QMP_DP_PHY_AUX_CFG3       0x02CU
#define BALDUR_QMP_DP_PHY_AUX_CFG4       0x030U
#define BALDUR_QMP_DP_PHY_AUX_CFG5       0x034U
#define BALDUR_QMP_DP_PHY_AUX_CFG6       0x038U
#define BALDUR_QMP_DP_PHY_AUX_CFG7       0x03CU
#define BALDUR_QMP_DP_PHY_AUX_CFG8       0x040U
#define BALDUR_QMP_DP_PHY_AUX_CFG9       0x044U
#define BALDUR_QMP_DP_PHY_AUX_INT_MASK   0x054U
#define BALDUR_QMP_DP_PHY_AUX_INT_CLR    0x058U
#define BALDUR_QMP_DP_PHY_VCO_DIV        0x070U
#define BALDUR_QMP_DP_PHY_TX01_LANE_CTL  0x078U
#define BALDUR_QMP_DP_PHY_TX23_LANE_CTL  0x09CU
#define BALDUR_QMP_DP_PHY_AUX_INT_STAT   0x0E0U
#define BALDUR_QMP_DP_PHY_STATUS         0x0E4U

struct BaldurQmpRegPair {
	uint16_t off;
	uint8_t  val;
};

/* qmp_v6_n4_dp_serdes_tbl (4 nm Kaanapali: PLL_IVCO = 0x07) */
static const struct BaldurQmpRegPair kBaldurQmpN4DpSerdes[22] BALDUR_QMP_RO = {
	{ 0x17CU, 0x15U }, /* SVS_MODE_CLK_SEL */
	{ 0x110U, 0x3BU }, /* SYSCLK_EN_SEL */
	{ 0x0E4U, 0x02U }, /* SYS_CLK_CTRL */
	{ 0x0E0U, 0x0CU }, /* CLK_ENABLE1 */
	{ 0x0E8U, 0x06U }, /* SYSCLK_BUF_ENABLE */
	{ 0x164U, 0x30U }, /* CLK_SELECT */
	{ 0x0F4U, 0x07U }, /* PLL_IVCO (4nm = 0x07) */
	{ 0x078U, 0x36U }, /* PLL_CCTRL_MODE0 */
	{ 0x074U, 0x16U }, /* PLL_RCTRL_MODE0 */
	{ 0x070U, 0x06U }, /* CP_CTRL_MODE0 */
	{ 0x088U, 0x34U }, /* DEC_START_MODE0 */
	{ 0x090U, 0x00U }, /* DIV_FRAC_START1_MODE0 */
	{ 0x094U, 0xC0U }, /* DIV_FRAC_START2_MODE0 */
	{ 0x174U, 0x12U }, /* CMN_CONFIG_1 */
	{ 0x0A0U, 0x3FU }, /* INTEGLOOP_GAIN0_MODE0 */
	{ 0x0A4U, 0x00U }, /* INTEGLOOP_GAIN1_MODE0 */
	{ 0x140U, 0x00U }, /* VCO_TUNE_MAP */
	{ 0x0BCU, 0x0AU }, /* BG_TIMER */
	{ 0x07CU, 0x14U }, /* PLL_CORE_CLK_DIV_MODE0 */
	{ 0x13CU, 0x00U }, /* VCO_TUNE_CTRL */
	{ 0x0DCU, 0x17U }, /* PLL_BIAS_EN_CLK_BUFLR_EN */
	{ 0x170U, 0x0FU }, /* CORE_CLK_EN */
};

static const struct BaldurQmpRegPair kBaldurQmpV6DpTx[11] BALDUR_QMP_RO = {
	{ 0x0C8U, 0x40U }, { 0x020U, 0x30U }, { 0x02CU, 0x3BU },
	{ 0x008U, 0x0FU }, { 0x01CU, 0x03U }, { 0x0C0U, 0x0FU },
	{ 0x060U, 0x00U }, { 0x0C4U, 0x00U }, { 0x03CU, 0x0CU },
	{ 0x040U, 0x0CU }, { 0x024U, 0x04U },
};

static const struct BaldurQmpRegPair kBaldurQmpDpRbr[9] BALDUR_QMP_RO = {
	{ 0x03CU, 0x05U }, { 0x088U, 0x34U }, { 0x094U, 0xC0U },
	{ 0x098U, 0x0BU }, { 0x080U, 0x37U }, { 0x084U, 0x04U },
	{ 0x120U, 0x04U }, { 0x058U, 0x71U }, { 0x05CU, 0x0CU },
};

static const struct BaldurQmpRegPair kBaldurQmpDpHbr[9] BALDUR_QMP_RO = {
	{ 0x03CU, 0x03U }, { 0x088U, 0x34U }, { 0x094U, 0xC0U },
	{ 0x098U, 0x0BU }, { 0x080U, 0x07U }, { 0x084U, 0x07U },
	{ 0x120U, 0x08U }, { 0x058U, 0x71U }, { 0x05CU, 0x0CU },
};

static const struct BaldurQmpRegPair kBaldurQmpDpHbr2[9] BALDUR_QMP_RO = {
	{ 0x03CU, 0x01U }, { 0x088U, 0x46U }, { 0x094U, 0x00U },
	{ 0x098U, 0x05U }, { 0x080U, 0x0FU }, { 0x084U, 0x0EU },
	{ 0x120U, 0x08U }, { 0x058U, 0x97U }, { 0x05CU, 0x10U },
};

static const struct BaldurQmpRegPair kBaldurQmpDpHbr3[9] BALDUR_QMP_RO = {
	{ 0x03CU, 0x00U }, { 0x088U, 0x34U }, { 0x094U, 0xC0U },
	{ 0x098U, 0x0BU }, { 0x080U, 0x17U }, { 0x084U, 0x15U },
	{ 0x120U, 0x08U }, { 0x058U, 0x71U }, { 0x05CU, 0x0CU },
};

static const uint8_t kBaldurDpSwingHbrRbr[4][4] BALDUR_QMP_RO = {
	{ 0x28U, 0x2FU, 0x36U, 0x3FU },
	{ 0x31U, 0x3EU, 0x3FU, 0xFFU },
	{ 0x36U, 0x3FU, 0xFFU, 0xFFU },
	{ 0x3FU, 0xFFU, 0xFFU, 0xFFU },
};

static const uint8_t kBaldurDpPreHbrRbr[4][4] BALDUR_QMP_RO = {
	{ 0x20U, 0x2DU, 0x34U, 0x3AU },
	{ 0x20U, 0x2EU, 0x35U, 0xFFU },
	{ 0x20U, 0x2EU, 0xFFU, 0xFFU },
	{ 0x22U, 0xFFU, 0xFFU, 0xFFU },
};

static const uint8_t kBaldurDpSwingHbr23[4][4] BALDUR_QMP_RO = {
	{ 0x22U, 0x32U, 0x36U, 0x3AU },
	{ 0x29U, 0x39U, 0x3FU, 0xFFU },
	{ 0x30U, 0x3FU, 0xFFU, 0xFFU },
	{ 0x3FU, 0xFFU, 0xFFU, 0xFFU },
};

static const uint8_t kBaldurDpPreHbr23[4][4] BALDUR_QMP_RO = {
	{ 0x20U, 0x2CU, 0x35U, 0x3BU },
	{ 0x22U, 0x2EU, 0x36U, 0xFFU },
	{ 0x22U, 0x31U, 0xFFU, 0xFFU },
	{ 0x24U, 0xFFU, 0xFFU, 0xFFU },
};

#endif /* BALDUR_QMP_V8_TABLES_H */
