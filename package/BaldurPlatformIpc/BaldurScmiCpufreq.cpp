/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * ARM SCMI Performance Protocol (0x13) over qcom,pdp0@0x19980000 + pdp-sram@0x81f08000
 * Dual-Cluster Oryon (6x Perf + 2x Prime) Automatic CPU Frequency & Thermal Governor.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "BaldurPlatformIpc.h"
#include "BaldurScmiCpufreqProto.h"

extern "C" {
uint32_t baldur_a840_issued(void) __attribute__((weak_import));
}

namespace {

struct FcMap {
	IOMemoryDescriptor *desc;
	IOMemoryMap        *map;
	volatile uint32_t  *va32;
	volatile uint64_t  *va64;
};

struct BaldurCpuFreqState {
	IOMemoryDescriptor *txDesc;
	IOMemoryMap        *txMap;
	IOMemoryDescriptor *shmDesc;
	IOMemoryMap        *shmMap;
	volatile uint32_t  *txBase;
	volatile struct wuji_scmi_shmem *shm;
	thread_call_t       govCall;

	FcMap               fcSetVal[WUJI_SCMI_MAX_DOMAINS];
	FcMap               fcSetDb[WUJI_SCMI_MAX_DOMAINS];
	FcMap               fcGetVal[WUJI_SCMI_MAX_DOMAINS];
	FcMap               tsensWin[WUJI_SCMI_MAX_DOMAINS];
	int32_t             cpuTempDc[WUJI_SCMI_MAX_DOMAINS];
	uint32_t            fcWrites[WUJI_SCMI_MAX_DOMAINS];

	volatile uint32_t   started;
	volatile uint32_t   ready;
	volatile uint32_t   govRunning;
	volatile uint32_t   govRerun;
	uint64_t            lastTouchKickAbs;
	int32_t             probeRc;
	int32_t             lastScmiSt;
	uint32_t            protoVer;
	uint32_t            numDomains;
	struct wuji_scmi_domain domains[WUJI_SCMI_MAX_DOMAINS];
	struct wuji_cpufreq_gov gov;
};

static BaldurCpuFreqState gCf = {};

bool mapFcReg(uint64_t pa, FcMap *out)
{
	if (!out || pa == 0ULL || pa > 0x000000FFFFFFFFFFULL) return false;
	uint64_t page = pa & ~0xFFFULL;
	uint64_t off  = pa & 0xFFFULL;
	if (off > 0xFFCULL) return false;
	IOMemoryDescriptor *d = IOMemoryDescriptor::withPhysicalAddress(
	    (IOPhysicalAddress)page, 0x1000ULL, kIODirectionInOut);
	if (!d) return false;
	IOMemoryMap *m = d->map(kIOMapInhibitCache);
	if (!m) { d->release(); return false; }
	uintptr_t va = m->getVirtualAddress() + (uintptr_t)off;
	out->desc = d;
	out->map  = m;
	out->va32 = reinterpret_cast<volatile uint32_t *>(va);
	out->va64 = ((off <= 0xFF8ULL) && ((va & 7U) == 0U)) ? reinterpret_cast<volatile uint64_t *>(va) : nullptr;
	return true;
}

int pdpScmiXfer(void *ctx, uint32_t header,
                const uint32_t *tx_words, uint32_t tx_nwords,
                uint32_t *rx_words, uint32_t rx_cap, uint32_t *rx_nwords)
{
	BaldurCpuFreqState *s = static_cast<BaldurCpuFreqState *>(ctx);
	if (!s || !s->txBase || !s->shm || tx_nwords > 20U) return -1;

	for (unsigned w = 0; w < 500U; w++) {
		if (s->shm->channel_status & WUJI_SCMI_SHMEM_STAT_FREE) break;
		if (w == 499U) return -2;
		IODelay(20);
	}

	s->shm->channel_status = 0U;
	s->shm->flags = 0U;
	s->shm->length = 4U + tx_nwords * 4U;
	s->shm->msg_header = header;
	for (uint32_t i = 0U; i < tx_nwords; i++) {
		s->shm->msg_payload[i] = tx_words[i];
	}
	__asm__ volatile("dsb sy" ::: "memory");

	s->txBase[WUJI_PDP0_TX_CMD_OFF / 4U] = 0U;
	s->txBase[WUJI_PDP0_TX_CMD_TRIG_OFF / 4U] = 0U;
	__asm__ volatile("dsb sy" ::: "memory");

	uint32_t st = 0U;
	for (unsigned w = 0; w < 1500U; w++) {
		st = s->shm->channel_status;
		if (st & WUJI_SCMI_SHMEM_STAT_FREE) break;
		IODelay(20);
	}
	__asm__ volatile("dsb sy" ::: "memory");
	if (!(st & WUJI_SCMI_SHMEM_STAT_FREE)) return -3;
	if (st & WUJI_SCMI_SHMEM_STAT_ERROR) return -4;

	uint32_t len = s->shm->length;
	if (len < 4U || len > WUJI_PDP_SCMI_SHMEM_SIZE - 0x14U) return -5;
	uint32_t nw = (len - 4U) / 4U;
	if (nw > rx_cap) nw = rx_cap;
	for (uint32_t i = 0U; i < nw; i++) rx_words[i] = s->shm->msg_payload[i];
	if (rx_nwords) *rx_nwords = nw;
	return 0;
}

int applyDomainPerf(uint32_t d, uint32_t arg, const struct wuji_scmi_transport *tr, int32_t *st_out)
{
	if (d >= WUJI_SCMI_MAX_DOMAINS) return -1;
	const struct wuji_scmi_fastchannel *fc = &gCf.domains[d].fc_set;
	if (fc->valid && gCf.fcSetVal[d].va32 != nullptr) {
		*gCf.fcSetVal[d].va32 = arg;
		__asm__ volatile("dsb sy" ::: "memory");
		if (fc->has_db && gCf.fcSetDb[d].va32 != nullptr) {
			if (fc->db_width == 1U && gCf.fcSetDb[d].va64 != nullptr) {
				uint64_t dbv = fc->db_set_mask;
				if (fc->db_preserve_mask) dbv |= (*gCf.fcSetDb[d].va64 & fc->db_preserve_mask);
				*gCf.fcSetDb[d].va64 = dbv;
			} else {
				uint32_t dbv  = (uint32_t)fc->db_set_mask;
				uint32_t pres = (uint32_t)fc->db_preserve_mask;
				if (pres) dbv |= (*gCf.fcSetDb[d].va32 & pres);
				*gCf.fcSetDb[d].va32 = dbv;
			}
			__asm__ volatile("dsb sy" ::: "memory");
		}
		gCf.fcWrites[d]++;
		if (st_out) *st_out = 0;
		return 0;
	}
	return wuji_scmi_perf_set(tr, d, arg, st_out);
}

uint64_t nowMs(void)
{
	uint64_t ns = 0ULL;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000ULL;
}

void govCallback(thread_call_param_t, thread_call_param_t)
{
	if (__atomic_exchange_n(&gCf.govRunning, 1U, __ATOMIC_ACQ_REL) != 0U) {
		__atomic_store_n(&gCf.govRerun, 1U, __ATOMIC_SEQ_CST);
		return;
	}
	__atomic_store_n(&gCf.govRerun, 0U, __ATOMIC_RELAXED);

	if (!__atomic_load_n(&gCf.ready, __ATOMIC_ACQUIRE)) {
		uint32_t mode = 2U;
		PE_parse_boot_argn("baldur-cpufreq", &mode, sizeof(mode));

		gCf.txDesc = IOMemoryDescriptor::withPhysicalAddress(
		    (IOPhysicalAddress)WUJI_PDP0_TX_MBOX_BASE, WUJI_PDP0_TX_MBOX_SIZE, kIODirectionInOut);
		gCf.shmDesc = IOMemoryDescriptor::withPhysicalAddress(
		    (IOPhysicalAddress)WUJI_PDP_SRAM_BASE, WUJI_PDP_SRAM_SIZE, kIODirectionInOut);
		if (!gCf.txDesc || !gCf.shmDesc) {
			gCf.probeRc = -100;
			__atomic_store_n(&gCf.govRunning, 0U, __ATOMIC_RELEASE);
			return;
		}
		gCf.txMap  = gCf.txDesc->map(kIOMapInhibitCache);
		gCf.shmMap = gCf.shmDesc->map(kIOMapInhibitCache);
		if (!gCf.txMap || !gCf.shmMap) {
			gCf.probeRc = -101;
			__atomic_store_n(&gCf.govRunning, 0U, __ATOMIC_RELEASE);
			return;
		}
		gCf.txBase = reinterpret_cast<volatile uint32_t *>(gCf.txMap->getVirtualAddress());
		gCf.shm    = reinterpret_cast<volatile struct wuji_scmi_shmem *>(
		    gCf.shmMap->getVirtualAddress() + WUJI_PDP_SCMI_TX_OFF);

		struct wuji_scmi_transport tr = { &gCf, pdpScmiXfer };
		gCf.probeRc = wuji_scmi_probe_perf(&tr, &gCf.protoVer, &gCf.numDomains,
		                                   gCf.domains, &gCf.lastScmiSt);
		if (gCf.probeRc != 0 || gCf.numDomains == 0U) {
			baldur_boot_log("BALDUR-CPUFREQ: SCMI probe failed rc=%d st=%d\n",
			                gCf.probeRc, gCf.lastScmiSt);
			__atomic_store_n(&gCf.govRunning, 0U, __ATOMIC_RELEASE);
			return;
		}

		wuji_cpufreq_gov_init(&gCf.gov, mode, gCf.domains, gCf.numDomains);
		(void)mapFcReg(WUJI_TSENS1_PA, &gCf.tsensWin[0]);
		(void)mapFcReg(WUJI_TSENS3_PA, &gCf.tsensWin[1]);
		gCf.cpuTempDc[0] = WUJI_TSENS_INVALID_DC;
		gCf.cpuTempDc[1] = WUJI_TSENS_INVALID_DC;

		for (uint32_t d = 0U; d < gCf.numDomains; d++) {
			struct wuji_scmi_domain *dom = &gCf.domains[d];
			if (dom->fc_set.valid) {
				(void)mapFcReg(dom->fc_set.chan_addr, &gCf.fcSetVal[d]);
				if (dom->fc_set.has_db && dom->fc_set.db_addr) {
					(void)mapFcReg(dom->fc_set.db_addr, &gCf.fcSetDb[d]);
				}
			}
			if (dom->fc_get.valid) {
				(void)mapFcReg(dom->fc_get.chan_addr, &gCf.fcGetVal[d]);
			}
			if (mode != 0U && dom->opp_count > 0U) {
				uint32_t top = dom->opp_count - 1U;
				int32_t lst = 0;
				(void)wuji_scmi_perf_limits_set(&tr, d, dom->opp_perf[top], dom->opp_perf[0], &lst);
				(void)applyDomainPerf(d, wuji_scmi_domain_set_arg(dom, top), &tr, &lst);
				gCf.gov.cur_idx[d] = top;
				dom->cur_idx = top;
				dom->cur_mhz = dom->opp_mhz[top];
			}
		}
		gCf.gov.touch_hold_until_ms = nowMs() + 8000ULL;
		__atomic_store_n(&gCf.ready, 1U, __ATOMIC_RELEASE);
		baldur_boot_log("BALDUR-CPUFREQ: SCMI v0x%x online dom=%u d0=%u/%uMHz d1=%u/%uMHz mode=%u\n",
		                gCf.protoVer, gCf.numDomains,
		                gCf.domains[0].boot_mhz,
		                gCf.domains[0].opp_count ? gCf.domains[0].opp_mhz[gCf.domains[0].opp_count - 1U] : 0U,
		                gCf.numDomains > 1U ? gCf.domains[1].boot_mhz : 0U,
		                (gCf.numDomains > 1U && gCf.domains[1].opp_count)
		                    ? gCf.domains[1].opp_mhz[gCf.domains[1].opp_count - 1U] : 0U,
		                mode);
	}

	struct wuji_scmi_transport tr = { &gCf, pdpScmiXfer };
	uint32_t touchEv = __atomic_load_n(&baldur_input_touch_events, __ATOMIC_ACQUIRE);
	uint32_t gpuSub  = baldur_a840_issued ? baldur_a840_issued() : 0U;
	uint32_t tflags  = 0U;

	static const uint32_t kTsensCnt[2] = { WUJI_TSENS1_COUNT, WUJI_TSENS3_COUNT };
	int32_t maxTemp = WUJI_TSENS_INVALID_DC;
	for (uint32_t td = 0U; td < WUJI_SCMI_MAX_DOMAINS; td++) {
		int32_t hottest = WUJI_TSENS_INVALID_DC;
		if (gCf.tsensWin[td].va32) {
			for (uint32_t s = 0U; s < kTsensCnt[td]; s++) {
				int32_t dc = wuji_tsens_decode_status(gCf.tsensWin[td].va32[(WUJI_TSENS_STATUS_OFF / 4U) + s]);
				if (dc > hottest) hottest = dc;
			}
		}
		gCf.cpuTempDc[td] = hottest;
		if (hottest > maxTemp) maxTemp = hottest;
	}
	if ((__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1U) != 0U) {
		tflags |= WUJI_THERM_SCREEN_OFF;
	}

	uint32_t want[WUJI_SCMI_MAX_DOMAINS] = { 0U, 0U };
	wuji_cpufreq_gov_step(&gCf.gov, gCf.domains, gCf.numDomains, nowMs(),
	                      touchEv, gpuSub, maxTemp, tflags, want);

	for (uint32_t d = 0U; d < gCf.numDomains; d++) {
		if (gCf.domains[d].opp_count == 0U) continue;
		uint32_t wi = want[d];
		if (wi >= gCf.domains[d].opp_count) wi = gCf.domains[d].opp_count - 1U;
		if (wi != gCf.gov.cur_idx[d]) {
			int32_t st = 0;
			uint32_t arg = wuji_scmi_domain_set_arg(&gCf.domains[d], wi);
			if (applyDomainPerf(d, arg, &tr, &st) == 0) {
				gCf.gov.cur_idx[d] = wi;
				gCf.domains[d].cur_idx = wi;
				gCf.domains[d].cur_mhz = gCf.domains[d].opp_mhz[wi];
				gCf.gov.set_ok++;
			} else {
				gCf.gov.set_err++;
			}
		}
	}

	if (gCf.govCall && gCf.gov.mode != 0U) {
		uint32_t periodMs = (tflags & WUJI_THERM_SCREEN_OFF) ? 250U : 40U;
		uint64_t dl = 0ULL;
		clock_interval_to_deadline(periodMs, NSEC_PER_MSEC, &dl);
		thread_call_enter_delayed(gCf.govCall, dl);
	}
	__atomic_store_n(&gCf.govRunning, 0U, __ATOMIC_SEQ_CST);
	if (__atomic_exchange_n(&gCf.govRerun, 0U, __ATOMIC_SEQ_CST) != 0U && gCf.govCall && gCf.gov.mode != 0U) {
		(void)thread_call_enter(gCf.govCall);
	}
}

} /* namespace */

extern "C" void
baldur_cpufreq_schedule_start(void)
{
	if (__atomic_exchange_n(&gCf.started, 1U, __ATOMIC_ACQ_REL) != 0U) return;
	gCf.govCall = thread_call_allocate(govCallback, nullptr);
	if (gCf.govCall) {
		uint64_t dl = 0ULL;
		clock_interval_to_deadline(1200U, NSEC_PER_MSEC, &dl);
		thread_call_enter_delayed(gCf.govCall, dl);
	}
}

extern "C" void
baldur_cpufreq_kick_touch(void)
{
	if (!__atomic_load_n(&gCf.ready, __ATOMIC_ACQUIRE) || !gCf.govCall || gCf.gov.mode == 0U) return;
	uint64_t nowAbs = 0ULL;
	clock_get_uptime(&nowAbs);
	uint64_t lastAbs = __atomic_load_n(&gCf.lastTouchKickAbs, __ATOMIC_RELAXED);
	if (lastAbs != 0ULL && nowAbs >= lastAbs) {
		uint64_t dtNs = 0ULL;
		absolutetime_to_nanoseconds(nowAbs - lastAbs, &dtNs);
		if (dtNs < 50000000ULL) return;
	}
	__atomic_store_n(&gCf.lastTouchKickAbs, nowAbs, __ATOMIC_RELAXED);
	__atomic_store_n(&gCf.govRerun, 1U, __ATOMIC_SEQ_CST);
	(void)thread_call_enter(gCf.govCall);
}

extern "C" void
baldur_cpufreq_wake_now(void)
{
	if (!__atomic_load_n(&gCf.ready, __ATOMIC_ACQUIRE) || !gCf.govCall || gCf.gov.mode == 0U) return;
	__atomic_store_n(&gCf.govRerun, 1U, __ATOMIC_SEQ_CST);
	(void)thread_call_enter(gCf.govCall);
}

extern "C" void
baldur_cpufreq_set_mode(uint32_t mode)
{
	if (mode > 2U) mode = 2U;
	gCf.gov.mode = mode;
}

extern "C" size_t
baldur_cpufreq_format_diag(char *buf, size_t cap)
{
	if (!buf || cap < 32U) return 0U;
	int n = snprintf(buf, cap, "BALDUR-CPUFREQ: ready=%u d0=%uMHz d1=%uMHz t=%d/%ddC tier=%u",
	                 (unsigned)__atomic_load_n(&gCf.ready, __ATOMIC_ACQUIRE),
	                 gCf.domains[0].cur_mhz,
	                 gCf.numDomains > 1U ? gCf.domains[1].cur_mhz : 0U,
	                 (int)gCf.cpuTempDc[0], (int)gCf.cpuTempDc[1], (unsigned)gCf.gov.therm_tier);
	return (n > 0) ? ((size_t)n < cap ? (size_t)n : cap - 1U) : 0U;
}
