/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Iris VPU 4.0 MMIO Core Sequences (bootup, IRQ, hwmode sync reset, LPI power-off).
 * Pure freestanding C11, host ASan/UBSan testable.
 */
#ifndef BALDUR_IRIS_VPU4X_H
#define BALDUR_IRIS_VPU4X_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct baldur_iris_vpu_ops {
	void     *ctx;
	uint32_t (*rd32)(void *ctx, uint32_t off);
	void     (*wr32)(void *ctx, uint32_t off, uint32_t val);
	void     (*udelay)(void *ctx, uint32_t us);
};

/* Verified SM8850P / Kaanapali Iris VPU 4.0 MMIO offsets from 0x02000000 */
#define BALDUR_VPU4X_VCODEC_IDLE_STAT     0x00070U
#define BALDUR_VPU4X_NOC_RESET_REQ        0x1F000U
#define BALDUR_VPU4X_NOC_RESET_ACK        0x1F004U
#define BALDUR_VPU4X_NOC_RESET_SYNCRST    0x1F008U

#define BALDUR_VPU4X_CPU_A2HSOFTINTCLR    0xA001CU
#define BALDUR_VPU4X_CPU_CTRL_INIT        0xA0048U
#define BALDUR_VPU4X_CPU_CTRL_STATUS      0xA004CU
#define BALDUR_VPU4X_CPU_SCIACMDARG1      0xA0050U
#define BALDUR_VPU4X_CPU_SCIACMDARG2      0xA0054U
#define BALDUR_VPU4X_CPU_SCIACMDARG3      0xA0058U
#define BALDUR_VPU4X_CPU_SFR_ADDR         0xA005CU
#define BALDUR_VPU4X_CPU_UC_REGION_ADDR   0xA0064U
#define BALDUR_VPU4X_CPU_UC_REGION_SIZE   0xA0068U
#define BALDUR_VPU4X_CPU_H2XSOFTINTEN     0xA0148U
#define BALDUR_VPU4X_CPU_IC_SOFTINT       0xA0150U
#define BALDUR_VPU4X_CPU_SYNCRST_CORE     0xA0160U
#define BALDUR_VPU4X_CPU_X2RPMH           0xA0168U
#define BALDUR_VPU4X_CPU_SYNCRST_APV      0xA0174U

#define BALDUR_VPU4X_WRAP_EFUSE_MON       0xB0008U
#define BALDUR_VPU4X_WRAP_INTR_STATUS     0xB000CU
#define BALDUR_VPU4X_WRAP_INTR_MASK       0xB0010U
#define BALDUR_VPU4X_WRAP_DBG_LPI_CTRL    0xB0054U
#define BALDUR_VPU4X_WRAP_DBG_LPI_STAT    0xB0058U
#define BALDUR_VPU4X_WRAP_CPU_LPI_CTRL    0xB005CU
#define BALDUR_VPU4X_WRAP_CPU_LPI_STAT    0xB0060U
#define BALDUR_VPU4X_WRAP_SPARE_0         0xB0078U
#define BALDUR_VPU4X_WRAP_CORE_PWR_STAT   0xB0080U
#define BALDUR_VPU4X_WRAP_PRESET          0xB0088U

#define BALDUR_VPU4X_AON_NOC_LPI_CTRL     0xE0000U
#define BALDUR_VPU4X_AON_NOC_LPI_STAT     0xE0004U
#define BALDUR_VPU4X_AON_CTL_LPI_CTRL     0xE002CU
#define BALDUR_VPU4X_AON_CTL_LPI_STAT     0xE0030U

uint32_t baldur_iris_vpu4x_read_efuse(const struct baldur_iris_vpu_ops *ops);
void     baldur_iris_vpu4x_preset_and_irq_init(const struct baldur_iris_vpu_ops *ops);
bool     baldur_iris_vpu4x_boot_firmware(const struct baldur_iris_vpu_ops *ops,
                                         uint32_t uc_iova, uint32_t uc_size,
                                         uint32_t sfr_iova, uint32_t *ctrl_status_out);
void     baldur_iris_vpu4x_sync_reset_for_hwmode(const struct baldur_iris_vpu_ops *ops, uint32_t efuse);
void     baldur_iris_vpu4x_raise_irq(const struct baldur_iris_vpu_ops *ops);
uint32_t baldur_iris_vpu4x_clear_irq(const struct baldur_iris_vpu_ops *ops, bool *wdog_out);
void     baldur_iris_vpu4x_power_off_hw(const struct baldur_iris_vpu_ops *ops, uint32_t efuse);
void     baldur_iris_vpu4x_power_off_controller(const struct baldur_iris_vpu_ops *ops);

#ifdef __cplusplus
}
#endif

#endif /* BALDUR_IRIS_VPU4X_H */
