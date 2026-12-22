/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Forwarding shim mapping shared GCC vote register arbiters to BaldurPlatformIpc.
 */
#ifndef WUJI_GCC_ARBITER_H
#define WUJI_GCC_ARBITER_H

#include "../BaldurPlatformIpc/BaldurGccArbiter.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WUJI_GCC_VOTE_REG_52008          BALDUR_GCC_VOTE_REG_52008
#define WUJI_GCC_VOTE_REG_52010          BALDUR_GCC_VOTE_REG_52010
#define WUJI_GCC_VOTE_REG_52018          BALDUR_GCC_VOTE_REG_52018
#define WUJI_GCC_VOTE_REG_52020          BALDUR_GCC_VOTE_REG_52020

#define WUJI_GCC_52008_PCIE0_BITS        BALDUR_GCC_52008_PCIE0_BITS
#define WUJI_GCC_52008_PCIE0_PIPE_BIT    BALDUR_GCC_52008_PCIE0_PIPE_BIT
#define WUJI_GCC_52008_PCIE0_ALL         BALDUR_GCC_52008_PCIE0_ALL

#define WUJI_GCC_52018_QUP3_COMMON       BALDUR_GCC_52018_QUP3_COMMON
#define WUJI_GCC_52018_QUP3_SIBLINGS     BALDUR_GCC_52018_QUP3_SIBLINGS
#define WUJI_GCC_52018_QUP3_SE5_BIT      BALDUR_GCC_52018_QUP3_SE5_BIT
#define WUJI_GCC_52018_BT_ALL            BALDUR_GCC_52018_BT_ALL
#define WUJI_GCC_52018_QUP4_TOUCH_ALL    BALDUR_GCC_52018_QUP4_TOUCH_ALL
#define WUJI_GCC_52018_PCIE0_PHY_AUX_BIT BALDUR_GCC_52018_PCIE0_PHY_AUX_BIT

#define WUJI_GCC_OWNER_NONE              BALDUR_GCC_OWNER_NONE
#define WUJI_GCC_OWNER_WIFI              BALDUR_GCC_OWNER_WIFI
#define WUJI_GCC_OWNER_AUDI              BALDUR_GCC_OWNER_AUDI
#define WUJI_GCC_OWNER_BT                BALDUR_GCC_OWNER_BT
#define WUJI_GCC_OWNER_TOUCH             BALDUR_GCC_OWNER_TOUCH

static inline int
wuji_gcc_52008_mmio_rmw(volatile uint32_t *reg_ptr, uint32_t owner_tag,
                        uint32_t set_mask, uint32_t clear_mask,
                        uint32_t *before_out, uint32_t *after_out)
{
	return baldur_gcc_52008_mmio_rmw(reg_ptr, owner_tag, set_mask, clear_mask,
	                                 before_out, after_out);
}

static inline int
wuji_gcc_52018_mmio_rmw(volatile uint32_t *reg_ptr, uint32_t owner_tag,
                        uint32_t set_mask, uint32_t clear_mask,
                        uint32_t *before_out, uint32_t *after_out)
{
	return baldur_gcc_52018_mmio_rmw(reg_ptr, owner_tag, set_mask, clear_mask,
	                                 before_out, after_out);
}

static inline uint32_t
wuji_gcc_52018_qup3_se5_release_mask(uint32_t saved_52018,
                                     uint32_t live_52018,
                                     bool gate_only)
{
	uint32_t want = gate_only ? WUJI_GCC_52018_QUP3_SE5_BIT : WUJI_GCC_52018_BT_ALL;
	if (!gate_only && (live_52018 & WUJI_GCC_52018_QUP3_SIBLINGS) != 0U) {
		want &= ~WUJI_GCC_52018_QUP3_COMMON;
	}
	return want & ~saved_52018;
}

#ifdef __cplusplus
}
#endif

#endif /* WUJI_GCC_ARBITER_H */
