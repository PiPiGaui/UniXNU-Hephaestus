/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * SM8850P (Kaanapali) TrustZone SIP SCM PAS client with QCOM_SCM_INTERRUPTED
 * and WAITQ_SLEEP/GET_WQ_CTX/RESUME + WAITQ_WAKE/ACK handling.
 * HARD INVARIANT: NEVER add or invoke PAS_SHUTDOWN on ADSP (resets Kaanapali SoC).
 */
#ifndef BALDUR_PAS_SCM_H
#define BALDUR_PAS_SCM_H

#include <stdint.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum BaldurPasScmStatus {
	BaldurPasScmOk      = 0,
	BaldurPasScmErr     = -1,
	BaldurPasScmTimeout = -60,
} BaldurPasScmStatus;

typedef struct BaldurPasSmcResult {
	int64_t  x0;
	uint64_t x1;
	uint64_t x2;
	uint64_t x3;
	uint32_t calls;
	uint32_t waitq;
} BaldurPasSmcResult;

typedef struct BaldurPasScm {
	IOLock  *lock;
	uint32_t budget_us;
} BaldurPasScm;

#define BALDUR_SCM_FN(svc, cmd)  ((1ULL << 30) | (2ULL << 24) | (((uint64_t)(svc) & 0xffULL) << 8) | ((uint64_t)(cmd) & 0xffULL))
#define BALDUR_SCM_ARGS(n)       ((uint64_t)(n) & 0xfULL)
#define BALDUR_SCM_RW            2ULL
#define BALDUR_SCM_WAITQ_SLEEP   2LL
#define BALDUR_SCM_WAITQ_WAKE    3LL
#define BALDUR_SCM_SVC_WAITQ     0x24U
#define BALDUR_SCM_WAITQ_ACK     0x01U
#define BALDUR_SCM_WAITQ_RESUME  0x02U
#define BALDUR_SCM_WAITQ_GET_CTX 0x03U
#define BALDUR_SCM_WAKE_ONE      1ULL

static inline void
baldur_pas_scm_init(BaldurPasScm *scm, IOLock *lock)
{
	scm->lock = lock;
	scm->budget_us = 10U * 1000000U;
}

static inline void
baldur_pas_smc_raw(uint64_t fn, uint64_t arginfo,
                   uint64_t x2, uint64_t x3, uint64_t x4, uint64_t x5,
                   BaldurPasSmcResult *res)
{
	uint64_t a0 = fn, a6 = 0;
	for (;;) {
		register uint64_t r0 __asm__("x0") = a0;
		register uint64_t r1 __asm__("x1") = arginfo;
		register uint64_t r2 __asm__("x2") = x2;
		register uint64_t r3 __asm__("x3") = x3;
		register uint64_t r4 __asm__("x4") = x4;
		register uint64_t r5 __asm__("x5") = x5;
		register uint64_t r6 __asm__("x6") = a6;
		register uint64_t r7 __asm__("x7") = 0;
		__asm__ volatile("smc #0"
		    : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3), "+r"(r4), "+r"(r5), "+r"(r6), "+r"(r7)
		    :
		    : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
		res->calls++;
		res->x0 = (int64_t)r0;
		res->x1 = r1;
		res->x2 = r2;
		res->x3 = r3;
		if (r0 != 1ULL) {
			return;
		}
		a0 = 1ULL;
		a6 = r6;
	}
}

static inline BaldurPasScmStatus
baldur_pas_smc_call(BaldurPasScm *scm, uint64_t fn, uint64_t arginfo,
                    uint64_t x2, uint64_t x3, uint64_t x4, uint64_t x5,
                    BaldurPasSmcResult *res)
{
	res->x0 = 0; res->x1 = 0; res->x2 = 0; res->x3 = 0;
	res->calls = 0; res->waitq = 0;
	if (scm && scm->lock) IOLockLock(scm->lock);
	for (unsigned retry = 0; retry < 32U; ++retry) {
		baldur_pas_smc_raw(fn, arginfo, x2, x3, x4, x5, res);
		for (unsigned n = 0;
		     (res->x0 == BALDUR_SCM_WAITQ_SLEEP || res->x0 == BALDUR_SCM_WAITQ_WAKE) && n < 64U;
		     ++n) {
			res->waitq++;
			if (res->x0 == BALDUR_SCM_WAITQ_WAKE) {
				uint64_t wake_ctx = res->x2 & 0xffffffffULL;
				baldur_pas_smc_raw(BALDUR_SCM_FN(BALDUR_SCM_SVC_WAITQ, BALDUR_SCM_WAITQ_ACK),
				                   BALDUR_SCM_ARGS(1), wake_ctx, 0, 0, 0, res);
				continue;
			}
			uint64_t call_id = res->x2;
			BaldurPasSmcResult w = {0, 0, 0, 0, 0, 0};
			for (unsigned ms = 0; ms < 5000U; ++ms) {
				baldur_pas_smc_raw(BALDUR_SCM_FN(BALDUR_SCM_SVC_WAITQ, BALDUR_SCM_WAITQ_GET_CTX),
				                   BALDUR_SCM_ARGS(0), 0, 0, 0, 0, &w);
				if (w.x0 == 0 && w.x2 == BALDUR_SCM_WAKE_ONE) {
					break;
				}
				IOSleep(1);
			}
			baldur_pas_smc_raw(BALDUR_SCM_FN(BALDUR_SCM_SVC_WAITQ, BALDUR_SCM_WAITQ_RESUME),
			                   BALDUR_SCM_ARGS(1), call_id, 0, 0, 0, res);
		}
		if (res->x0 == -12LL) { /* QCOM_SCM_V2_EBUSY */
			IOSleep(2);
			continue;
		}
		break;
	}
	if (scm && scm->lock) IOLockUnlock(scm->lock);
	return (res->x0 == 0) ? BaldurPasScmOk : BaldurPasScmErr;
}

static inline BaldurPasScmStatus
baldur_pas_init_image(BaldurPasScm *scm, uint32_t pas_id, uint64_t meta_phys,
                      BaldurPasSmcResult *res)
{
	return baldur_pas_smc_call(scm, BALDUR_SCM_FN(2U, 1U),
	                           BALDUR_SCM_ARGS(2) | (BALDUR_SCM_RW << 6),
	                           pas_id, meta_phys, 0, 0, res);
}

static inline BaldurPasScmStatus
baldur_pas_mem_setup(BaldurPasScm *scm, uint32_t pas_id, uint64_t pa, uint64_t size,
                     BaldurPasSmcResult *res)
{
	return baldur_pas_smc_call(scm, BALDUR_SCM_FN(2U, 2U),
	                           BALDUR_SCM_ARGS(3),
	                           pas_id, pa, size, 0, res);
}

static inline BaldurPasScmStatus
baldur_pas_auth_and_reset(BaldurPasScm *scm, uint32_t pas_id, BaldurPasSmcResult *res)
{
	return baldur_pas_smc_call(scm, BALDUR_SCM_FN(2U, 5U),
	                           BALDUR_SCM_ARGS(1),
	                           pas_id, 0, 0, 0, res);
}

#ifdef __cplusplus
}
#endif

#endif /* BALDUR_PAS_SCM_H */
