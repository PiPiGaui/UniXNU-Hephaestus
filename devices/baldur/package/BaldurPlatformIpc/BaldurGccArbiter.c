/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Lock-free atomic CAS arbiters for GCC+0x52008, GCC+0x52010, and GCC+0x52018.
 */
#include "BaldurGccArbiter.h"

volatile uint32_t baldur_gcc_52008_owner = BALDUR_GCC_OWNER_NONE;
volatile uint32_t baldur_gcc_52010_owner = BALDUR_GCC_OWNER_NONE;
volatile uint32_t baldur_gcc_52018_owner = BALDUR_GCC_OWNER_NONE;

static inline void
arbiter_cpu_relax(void)
{
#if defined(__aarch64__)
	__asm__ volatile("yield" ::: "memory");
#else
	__asm__ volatile("" ::: "memory");
#endif
}

static uint32_t
arbiter_mmio_rd32(volatile uint32_t *p)
{
	uint32_t v = *p;
#if defined(__aarch64__)
	__asm__ volatile("dsb ld" ::: "memory");
#endif
	return v;
}

static void
arbiter_mmio_wr32(volatile uint32_t *p, uint32_t v)
{
#if defined(__aarch64__)
	__asm__ volatile("dsb st" ::: "memory");
	*p = v;
	__asm__ volatile("dsb sy" ::: "memory");
#else
	*p = v;
#endif
}

static int
arbiter_rmw_mmio(volatile uint32_t *lock,
                 volatile uint32_t *reg_ptr,
                 uint32_t owner_tag,
                 uint32_t allowed,
                 uint32_t set_mask,
                 uint32_t clear_mask,
                 uint32_t *before_out,
                 uint32_t *after_out)
{
	if (!lock || !reg_ptr || owner_tag == BALDUR_GCC_OWNER_NONE || allowed == 0U) {
		return -22;
	}
	if (((set_mask | clear_mask) & ~allowed) != 0U) {
		return -22;
	}
	bool locked = false;
	for (uint32_t i = 0U; i < 1000000U; ++i) {
		uint32_t expected = BALDUR_GCC_OWNER_NONE;
		if (__atomic_compare_exchange_n(lock, &expected, owner_tag, false,
		                                __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
			locked = true;
			break;
		}
		arbiter_cpu_relax();
	}
	if (!locked) {
		return -110;
	}

	uint32_t before = arbiter_mmio_rd32(reg_ptr);
	uint32_t after  = (before & ~clear_mask) | set_mask;
	if (after != before) {
		arbiter_mmio_wr32(reg_ptr, after);
	}

	uint32_t expected = owner_tag;
	(void)__atomic_compare_exchange_n(lock, &expected, BALDUR_GCC_OWNER_NONE, false,
	                                  __ATOMIC_RELEASE, __ATOMIC_RELAXED);

	if (before_out) *before_out = before;
	if (after_out)  *after_out  = after;
	return 0;
}

int
baldur_gcc_52008_mmio_rmw(volatile uint32_t *reg_ptr, uint32_t owner_tag,
                          uint32_t set_mask, uint32_t clear_mask,
                          uint32_t *before_out, uint32_t *after_out)
{
	uint32_t allowed = 0U;
	switch (owner_tag) {
	case BALDUR_GCC_OWNER_WIFI: allowed = BALDUR_GCC_52008_PCIE0_ALL;    break;
	case BALDUR_GCC_OWNER_AUDI: allowed = BALDUR_GCC_52008_AUDIO_ALL;    break;
	case BALDUR_GCC_OWNER_USBC: allowed = BALDUR_GCC_52008_USBC_MUX_ALL; break;
	default: return -22;
	}
	return arbiter_rmw_mmio(&baldur_gcc_52008_owner, reg_ptr, owner_tag, allowed,
	                        set_mask, clear_mask, before_out, after_out);
}

int
baldur_gcc_52010_mmio_rmw(volatile uint32_t *reg_ptr, uint32_t owner_tag,
                          uint32_t set_mask, uint32_t clear_mask,
                          uint32_t *before_out, uint32_t *after_out)
{
	uint32_t allowed = (owner_tag == BALDUR_GCC_OWNER_BLIT) ? BALDUR_GCC_52010_BACKLIGHT_ALL : 0U;
	return arbiter_rmw_mmio(&baldur_gcc_52010_owner, reg_ptr, owner_tag, allowed,
	                        set_mask, clear_mask, before_out, after_out);
}

int
baldur_gcc_52018_mmio_rmw(volatile uint32_t *reg_ptr, uint32_t owner_tag,
                          uint32_t set_mask, uint32_t clear_mask,
                          uint32_t *before_out, uint32_t *after_out)
{
	uint32_t allowed = 0U;
	switch (owner_tag) {
	case BALDUR_GCC_OWNER_BT:    allowed = BALDUR_GCC_52018_BT_ALL;            break;
	case BALDUR_GCC_OWNER_TOUCH: allowed = BALDUR_GCC_52018_QUP4_TOUCH_ALL;    break;
	case BALDUR_GCC_OWNER_WIFI:  allowed = BALDUR_GCC_52018_PCIE0_PHY_AUX_BIT; break;
	default: return -22;
	}
	return arbiter_rmw_mmio(&baldur_gcc_52018_owner, reg_ptr, owner_tag, allowed,
	                        set_mask, clear_mask, before_out, after_out);
}
