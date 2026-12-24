/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Forwarding shim for BaldurAudio -> BaldurPlatformIpc GCC+0x52008 arbiter.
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

#define WUJI_GCC_52008_QUP1_COMMON       BALDUR_GCC_52008_QUP1_COMMON
#define WUJI_GCC_52008_QUP1_SE4_BIT      BALDUR_GCC_52008_QUP1_SE4_BIT
#define WUJI_GCC_52008_AUDIO_ALL         BALDUR_GCC_52008_AUDIO_ALL
#define WUJI_GCC_52008_QUP1_SIBLINGS_SE4 0x1BC00000U
#define WUJI_GCC_52010_QUP1_SE7_BIT      BALDUR_GCC_52010_QUP1_SE7_BIT
#define WUJI_GCC_OWNER_NONE              BALDUR_GCC_OWNER_NONE
#define WUJI_GCC_OWNER_AUDI              BALDUR_GCC_OWNER_AUDI
#define WUJI_GCC_ARBITER_DEFAULT_SPINS   1000000U

typedef uint32_t (*wuji_gcc_rd32_fn)(void *ctx, uint32_t reg_off);
typedef void     (*wuji_gcc_wr32_fn)(void *ctx, uint32_t reg_off, uint32_t val);

static inline int
wuji_gcc_52008_rmw(volatile uint32_t *owner_word, uint32_t owner_tag,
                   uint32_t reg_off, uint32_t set_mask, uint32_t clear_mask,
                   uint32_t max_spins, wuji_gcc_rd32_fn rd, wuji_gcc_wr32_fn wr,
                   void *ctx, uint32_t *before_out, uint32_t *after_out)
{
	volatile uint32_t *lock = owner_word ? owner_word : &baldur_gcc_52008_owner;
	if (!rd || !wr || owner_tag == WUJI_GCC_OWNER_NONE) return -22;
	bool acquired = false;
	for (uint32_t i = 0; i < (max_spins ? max_spins : WUJI_GCC_ARBITER_DEFAULT_SPINS); ++i) {
		uint32_t exp = WUJI_GCC_OWNER_NONE;
		if (__atomic_compare_exchange_n(lock, &exp, owner_tag, false,
		                                __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
			acquired = true;
			break;
		}
#if defined(__aarch64__)
		__asm__ volatile("yield" ::: "memory");
#endif
	}
	if (!acquired) return -110;
	uint32_t before = rd(ctx, reg_off);
	uint32_t after  = (before & ~clear_mask) | set_mask;
	if (after != before) wr(ctx, reg_off, after);
	uint32_t exp = owner_tag;
	(void)__atomic_compare_exchange_n(lock, &exp, WUJI_GCC_OWNER_NONE, false,
	                                  __ATOMIC_RELEASE, __ATOMIC_RELAXED);
	if (before_out) *before_out = before;
	if (after_out)  *after_out  = after;
	return 0;
}

static inline uint32_t
wuji_gcc_52008_qup1_se4_release_mask(uint32_t saved_52008, uint32_t live_52008, uint32_t live_52010)
{
	uint32_t drop = WUJI_GCC_52008_AUDIO_ALL;
	if ((live_52008 & WUJI_GCC_52008_QUP1_SIBLINGS_SE4) != 0U ||
	    (live_52010 & WUJI_GCC_52010_QUP1_SE7_BIT) != 0U) {
		drop &= ~WUJI_GCC_52008_QUP1_COMMON;
	}
	return drop & ~saved_52008;
}

#ifdef __cplusplus
}
#endif

#endif /* WUJI_GCC_ARBITER_H */
