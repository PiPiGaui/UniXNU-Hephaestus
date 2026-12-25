/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Iris VPU 4.0 MMIO Core Sequences (bootup, IRQ, hwmode sync reset, LPI power-off).
 */
#include "BaldurIrisVpu4x.h"
#include "BaldurIrisClock.h"

#define BIT(n) (1U << (n))

static bool vpu_poll(const struct baldur_iris_vpu_ops *o, uint32_t off,
                     uint32_t mask, uint32_t want, uint32_t loops, uint32_t step_us)
{
	for (uint32_t i = 0U; i < loops; ++i) {
		if ((o->rd32(o->ctx, off) & mask) == want) return true;
		o->udelay(o->ctx, step_us);
	}
	return (o->rd32(o->ctx, off) & mask) == want;
}

uint32_t baldur_iris_vpu4x_read_efuse(const struct baldur_iris_vpu_ops *ops)
{
	if (!ops || !ops->rd32) return 0U;
	return ops->rd32(ops->ctx, BALDUR_VPU4X_WRAP_EFUSE_MON);
}

void baldur_iris_vpu4x_preset_and_irq_init(const struct baldur_iris_vpu_ops *ops)
{
	if (!ops || !ops->rd32 || !ops->wr32) return;
	/* Kaanapali VPU 4.0 preset: clear WRAPPER_CORE_CLOCK_CONFIG (0xB0088) only.
	 * Do NOT write VPU 3.3 SM8650 QoS/CPU registers (0x13030..0x13838 / 0xA013C). */
	ops->wr32(ops->ctx, BALDUR_VPU4X_WRAP_PRESET, 0x00000000U);
	uint32_t mask = ops->rd32(ops->ctx, BALDUR_VPU4X_WRAP_INTR_MASK);
	mask &= ~(BIT(3) | BIT(2)); /* unmask A2H & watchdog */
	ops->wr32(ops->ctx, BALDUR_VPU4X_WRAP_INTR_MASK, mask);
}

bool baldur_iris_vpu4x_boot_firmware(const struct baldur_iris_vpu_ops *ops,
                                     uint32_t uc_iova, uint32_t uc_size,
                                     uint32_t sfr_iova, uint32_t *ctrl_status_out)
{
	if (ctrl_status_out) *ctrl_status_out = 0U;
	if (!ops || !ops->rd32 || !ops->wr32 || !ops->udelay) return false;

	ops->wr32(ops->ctx, BALDUR_VPU4X_CPU_CTRL_STATUS,    0U);
	ops->wr32(ops->ctx, BALDUR_VPU4X_CPU_UC_REGION_ADDR, uc_iova);
	ops->wr32(ops->ctx, BALDUR_VPU4X_CPU_UC_REGION_SIZE, uc_size);
	ops->wr32(ops->ctx, BALDUR_VPU4X_CPU_SCIACMDARG2,    uc_iova);
	ops->wr32(ops->ctx, BALDUR_VPU4X_CPU_SCIACMDARG1,    1U);
	ops->wr32(ops->ctx, BALDUR_VPU4X_CPU_SFR_ADDR,       sfr_iova + 1U);

	/* Mandatory VPU 4.0 bootup spare bit before CTRL_INIT=1. */
	ops->wr32(ops->ctx, BALDUR_VPU4X_WRAP_SPARE_0, 1U);

	ops->wr32(ops->ctx, BALDUR_VPU4X_CPU_CTRL_INIT,   1U);
	ops->wr32(ops->ctx, BALDUR_VPU4X_CPU_SCIACMDARG3, 1U);

	uint32_t st = 0U;
	bool ok = false;
	for (uint32_t i = 0U; i < 1000U; ++i) {
		st = ops->rd32(ops->ctx, BALDUR_VPU4X_CPU_CTRL_STATUS);
		if (st != 0U) {
			/* Mainline iris_vpu_boot_firmware: CTRL_ERROR_STATUS_M = 0xFE;
			 * bit 0 set with bits [7:1] == 0 indicates clean Xtensa boot. */
			ok = ((st & 0xFEU) == 0U) && ((st & 0x1U) != 0U);
			break;
		}
		ops->udelay(ops->ctx, 50U);
	}
	if (ctrl_status_out) *ctrl_status_out = st;
	if (!ok) return false;

	ops->wr32(ops->ctx, BALDUR_VPU4X_CPU_H2XSOFTINTEN, 1U);
	ops->wr32(ops->ctx, BALDUR_VPU4X_CPU_X2RPMH,       0U);
	return true;
}

void baldur_iris_vpu4x_sync_reset_for_hwmode(const struct baldur_iris_vpu_ops *ops, uint32_t efuse)
{
	if (!ops || !ops->wr32 || !ops->udelay) return;
	if ((efuse & BALDUR_IRIS_EFUSE_DISABLE_APV) == 0U) {
		ops->wr32(ops->ctx, BALDUR_VPU4X_CPU_SYNCRST_APV, 3U);
		ops->udelay(ops->ctx, 10U);
		ops->wr32(ops->ctx, BALDUR_VPU4X_CPU_SYNCRST_APV, 2U);
		ops->udelay(ops->ctx, 10U);
		ops->wr32(ops->ctx, BALDUR_VPU4X_CPU_SYNCRST_APV, 0U);
	}
	ops->wr32(ops->ctx, BALDUR_VPU4X_CPU_SYNCRST_CORE, 3U);
	ops->udelay(ops->ctx, 10U);
	ops->wr32(ops->ctx, BALDUR_VPU4X_CPU_SYNCRST_CORE, 2U);
	ops->udelay(ops->ctx, 10U);
	ops->wr32(ops->ctx, BALDUR_VPU4X_CPU_SYNCRST_CORE, 0U);
}

void baldur_iris_vpu4x_raise_irq(const struct baldur_iris_vpu_ops *ops)
{
	if (!ops || !ops->wr32) return;
	ops->wr32(ops->ctx, BALDUR_VPU4X_CPU_IC_SOFTINT, 1U);
}

uint32_t baldur_iris_vpu4x_clear_irq(const struct baldur_iris_vpu_ops *ops, bool *wdog_out)
{
	if (wdog_out) *wdog_out = false;
	if (!ops || !ops->rd32 || !ops->wr32) return 0U;
	const uint32_t st = ops->rd32(ops->ctx, BALDUR_VPU4X_WRAP_INTR_STATUS);
	if (wdog_out) *wdog_out = (st & BIT(3)) != 0U;
	ops->wr32(ops->ctx, BALDUR_VPU4X_CPU_A2HSOFTINTCLR, 1U);
	return st;
}

static void lpi_handshake_and_clear(const struct baldur_iris_vpu_ops *ops,
                                    uint32_t ctrl_off, uint32_t stat_off)
{
	ops->wr32(ops->ctx, ctrl_off, 1U);
	(void)vpu_poll(ops, stat_off, 1U, 1U, 200U, 10U);
	/* Patch 0088: MUST release LPI control back to 0 after handshake. */
	ops->wr32(ops->ctx, ctrl_off, 0U);
	(void)vpu_poll(ops, stat_off, 1U, 0U, 200U, 10U);
}

void baldur_iris_vpu4x_power_off_hw(const struct baldur_iris_vpu_ops *ops, uint32_t efuse)
{
	if (!ops || !ops->rd32 || !ops->wr32 || !ops->udelay) return;

	lpi_handshake_and_clear(ops, BALDUR_VPU4X_AON_NOC_LPI_CTRL, BALDUR_VPU4X_AON_NOC_LPI_STAT);

	const uint32_t rst_mask = ((efuse & BALDUR_IRIS_EFUSE_DISABLE_APV) == 0U)
	    ? (0x080200U | 0x070103U) : 0x070103U;
	ops->wr32(ops->ctx, BALDUR_VPU4X_NOC_RESET_REQ, rst_mask);
	(void)vpu_poll(ops, BALDUR_VPU4X_NOC_RESET_ACK, rst_mask, rst_mask, 200U, 10U);
	ops->wr32(ops->ctx, BALDUR_VPU4X_NOC_RESET_SYNCRST, 0U);
	ops->wr32(ops->ctx, BALDUR_VPU4X_NOC_RESET_REQ, 0U);
	(void)vpu_poll(ops, BALDUR_VPU4X_NOC_RESET_ACK, rst_mask, 0U, 200U, 10U);
}

void baldur_iris_vpu4x_power_off_controller(const struct baldur_iris_vpu_ops *ops)
{
	if (!ops || !ops->rd32 || !ops->wr32 || !ops->udelay) return;

	lpi_handshake_and_clear(ops, BALDUR_VPU4X_WRAP_CPU_LPI_CTRL, BALDUR_VPU4X_WRAP_CPU_LPI_STAT);
	lpi_handshake_and_clear(ops, BALDUR_VPU4X_AON_CTL_LPI_CTRL,  BALDUR_VPU4X_AON_CTL_LPI_STAT);
	(void)ops->rd32(ops->ctx, BALDUR_VPU4X_WRAP_CORE_PWR_STAT);
}
