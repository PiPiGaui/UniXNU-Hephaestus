// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
// SM8850P DPU v13.0 Zero-Copy Direct Scanout, Video-Mode Hardware VBlank IRQ Mux
// (Internal Dual-DSI CSOT NT36523 INTF_1 + External DP0 INTF_0 on GICv3 SPI 83 / INTID 115),
// and Seamless In-Place VFP Refresh Switching (30 / 60 / 90 / 120 / 144 / 164 / 165 Hz).
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "BaldurDpuDisplay.h"
#include "BaldurDpuProto.h"
#include "BaldurPlatformIpc.h"

extern "C" {
uint64_t mach_continuous_time(void);
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *readback, uint64_t *router) __attribute__((weak_import));
IOReturn armcpu_spi_mask(uint32_t intid, bool masked) __attribute__((weak_import));
uint64_t armcpu_spi_count(uint32_t intid) __attribute__((weak_import));

volatile uint32_t native_ufs_dpu_state = 0U;
volatile uint32_t native_external_display_active = 0U;
}

namespace {

struct MapWin {
	IOMemoryMap *map = nullptr;
	uintptr_t va = 0;
};

bool mapMmio(MapWin &w, uint64_t pa, uint64_t sz)
{
	if (w.va) {
		return true;
	}
	IODeviceMemory *m = IODeviceMemory::withRange(pa, sz);
	w.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
	if (m) {
		m->release();
	}
	w.va = w.map ? static_cast<uintptr_t>(w.map->getVirtualAddress()) : 0;
	return w.va != 0;
}

inline uint32_t rd(uintptr_t b, uint32_t o)
{
	uint32_t v = *reinterpret_cast<volatile uint32_t *>(b + o);
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
}

inline void wr(uintptr_t b, uint32_t o, uint32_t v)
{
	*reinterpret_cast<volatile uint32_t *>(b + o) = v;
	__asm__ volatile("dsb sy" ::: "memory");
}

void cleanRange(uintptr_t va, size_t size)
{
	for (uintptr_t l = va & ~63ULL; l < va + size; l += 64U) {
		__asm__ volatile("dc civac, %0" :: "r"(l) : "memory");
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

struct BaldurDpuState {
	MapWin mdss;
	MapWin smmu;
	MapWin dsi[2];
	uintptr_t cbVa = 0;
	IOBufferMemoryDescriptor *ptBuf = nullptr;
	uintptr_t ptVa = 0;
	uint64_t  ptPa = 0;
	uint32_t  panel = (uint32_t)BALDUR_SPLASH_FB_PA;
	uint32_t  stride = BALDUR_PANEL_STRIDE;
	uint32_t  width = BALDUR_PANEL_WIDTH;
	uint32_t  height = BALDUR_PANEL_HEIGHT;
	uint32_t  oldBank = 0U;
	uint32_t  newBank = 0U;
	uint32_t  smrIdx = 0U;
	uint32_t  oldS2cr = 0U;
	int       ctlIdx = -1;
	uint32_t  ctlOff = BALDUR_DPU_CTL_BASE;
	uint32_t  flushMask = BALDUR_DPU_FLUSH_VIG01;
	bool      needCtlStart = false;
	int       intfIdx = 1; /* INTF_1 = DSI0 master on TB323FU */
	uint32_t  intfOff = BALDUR_DPU_INTF1_BASE;
	bool      live = false;
	bool      tried = false;
	uint32_t  faults = 0U;
	uint32_t  flips = 0U;
	uint32_t  baseVtotal = BALDUR_PANEL_VTOTAL_120HZ;
	uint32_t  liveVtotal = BALDUR_PANEL_VTOTAL_120HZ;
	uint32_t  baseHz = 120U;
	uint32_t  liveHz = 120U;
	char      status[256] = "not-started";
	char      census[320] = "";
} gDpu;

struct BaldurVsyncIrqState {
	IOLock   *lock = nullptr;
	uint64_t  ticksPerSec = 19200000ULL;
	uint32_t  spiAttached = 0U;
	uint32_t  attachRb = 0U;
	uint64_t  attachRouter = 0ULL;
	uint32_t  isrActive = 0U;
	uint32_t  sleeping = 0U;

	/* Internal Dual-DSI CSOT NT36523 video-mode VSync (INTF_1 BIT(27)) */
	void (*volatile intCb)(void *) = nullptr;
	void *volatile  intCtx = nullptr;
	volatile uint32_t intWanted = 0U;
	volatile uint32_t intReady = 0U;
	struct baldur_dpu_vsync_stats stats = {};

	/* External DisplayPort 0 (INTF_0 VSync BIT(25) + Underrun BIT(24)) */
	void (*volatile extCb)(uint64_t, uint64_t, void *) = nullptr;
	void *volatile  extCtx = nullptr;
	volatile uint32_t extWanted = 0U;
	volatile uint32_t extVblankCount = 0U;
	volatile uint32_t extUnderrunCount = 0U;
	volatile uint64_t extLastAbs = 0ULL;
} gIrq;

static const uint32_t kVigRec0[2] = { BALDUR_DPU_VIG0_REC0, BALDUR_DPU_VIG1_REC0 };

/* SM8850P QSMMU-v500: strictly CB_TLBIASID (0x610) + CB_TLBSYNC (0x7F0)=1. NEVER CB_TLBIALL (0x618)! */
void tlbInvalidate(uintptr_t cbVa)
{
	if (!cbVa) {
		return;
	}
	wr(cbVa, BALDUR_DPU_SMMU_CB_TLBIASID, BALDUR_DPU_SMMU_ASID);
	wr(cbVa, BALDUR_DPU_SMMU_CB_TLBSYNC, 1U);
	for (int i = 0; i < 1000 && (rd(cbVa, BALDUR_DPU_SMMU_CB_TLBSTATUS) & 1U); ++i) {
		IODelay(10);
	}
}

void writePipesAndFlush(uint32_t iova, uint32_t stride)
{
	for (unsigned p = 0U; p < 2U; ++p) {
		const uint32_t r = kVigRec0[p];
		wr(gDpu.mdss.va, r + BALDUR_DPU_REC_ADDR, iova);
		const uint32_t cur_str = rd(gDpu.mdss.va, r + BALDUR_DPU_REC_STRIDE);
		if ((cur_str & 0xFFFFU) != (stride & 0xFFFFU)) {
			wr(gDpu.mdss.va, r + BALDUR_DPU_REC_STRIDE, (cur_str & ~0xFFFFU) | (stride & 0xFFFFU));
		}
	}
	wr(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_FLUSH, gDpu.flushMask);
	if (gDpu.needCtlStart) {
		wr(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_START, 1U);
	}
}

bool waitFlushClear(uint32_t mask, int maxLoops500Us)
{
	for (int i = 0; i < maxLoops500Us; ++i) {
		if ((rd(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_FLUSH) & mask) == 0U) {
			return true;
		}
		IODelay(500);
	}
	return (rd(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_FLUSH) & mask) == 0U;
}

void bankBack(void)
{
	if (gDpu.smmu.va) {
		wr(gDpu.smmu.va, 0xC00U + 4U * gDpu.smrIdx, gDpu.oldS2cr);
	}
	if (gDpu.cbVa) {
		wr(gDpu.cbVa, 0x00U, 0U);
		tlbInvalidate(gDpu.cbVa);
		wr(gDpu.cbVa, 0x58U, rd(gDpu.cbVa, 0x58U));
	}
}

bool probeFlushMode(uint32_t *lastFlushOut)
{
	wr(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_FLUSH, BALDUR_DPU_FLUSH_VIG01);
	if (waitFlushClear(BALDUR_DPU_FLUSH_VIG01, 50)) {
		gDpu.flushMask = BALDUR_DPU_FLUSH_VIG01;
		gDpu.needCtlStart = false;
		if (lastFlushOut) {
			*lastFlushOut = rd(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_FLUSH);
		}
		return true;
	}
	wr(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_FLUSH, BALDUR_DPU_FLUSH_VIG01_CTL);
	if (waitFlushClear(BALDUR_DPU_FLUSH_VIG01, 50)) {
		gDpu.flushMask = BALDUR_DPU_FLUSH_VIG01_CTL;
		gDpu.needCtlStart = false;
		if (lastFlushOut) {
			*lastFlushOut = rd(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_FLUSH);
		}
		return true;
	}
	wr(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_START, 1U);
	if (waitFlushClear(BALDUR_DPU_FLUSH_VIG01, 50)) {
		gDpu.flushMask = BALDUR_DPU_FLUSH_VIG01;
		gDpu.needCtlStart = true;
		if (lastFlushOut) {
			*lastFlushOut = rd(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_FLUSH);
		}
		return true;
	}
	if (lastFlushOut) {
		*lastFlushOut = rd(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_FLUSH);
	}
	return false;
}

void sanitizeStrayDsi(uintptr_t dsiVa, unsigned idx)
{
	if (!dsiVa) {
		return;
	}
	const uint32_t before = rd(dsiVa, BALDUR_DSI_INT_CTRL_OFF);
	wr(dsiVa, BALDUR_DSI_ERR_INT_MASK0_OFF, 0xFFFFFFFFU);
	wr(dsiVa, BALDUR_DSI_INT_CTRL_OFF, BALDUR_DSI_INT_CTRL_W1C_MASK);
	wr(dsiVa, BALDUR_DSI_INT_CTRL_OFF, 0U);
	const uint32_t after = rd(dsiVa, BALDUR_DSI_INT_CTRL_OFF);
	baldur_boot_log("baldur-dpu: sanitized DSI%u INT_CTRL 0x%x->0x%x\r\n", idx, before, after);
}

void sanitizeMdssIrqs(uintptr_t mdssVa)
{
	const uint32_t initMdssSt = rd(mdssVa, BALDUR_DPU_MDSS_HW_INTR_STATUS);
	wr(mdssVa, BALDUR_DPU_MDP_INTR_EN, 0U);
	wr(mdssVa, BALDUR_DPU_MDP_INTR2_EN, 0U);
	wr(mdssVa, BALDUR_DPU_MDP_HIST_INTR_EN, 0U);
	for (uint32_t i = 0U; i < BALDUR_DPU_INTF_COUNT; ++i) {
		const uint32_t io = BALDUR_DPU_INTF_BASE + i * BALDUR_DPU_INTF_STEP;
		wr(mdssVa, io + BALDUR_DPU_INTF_INTR_EN, 0U);
	}
	wr(mdssVa, BALDUR_DPU_INTF1_TEAR_INTR_EN, 0U);
	wr(mdssVa, BALDUR_DPU_INTF2_TEAR_INTR_EN, 0U);

	wr(mdssVa, BALDUR_DPU_MDP_INTR_CLEAR, 0xFFFFFFFFU);
	wr(mdssVa, BALDUR_DPU_MDP_INTR2_CLEAR, 0xFFFFFFFFU);
	wr(mdssVa, BALDUR_DPU_MDP_HIST_INTR_CLEAR, 0xFFFFFFFFU);
	for (uint32_t i = 0U; i < BALDUR_DPU_INTF_COUNT; ++i) {
		const uint32_t io = BALDUR_DPU_INTF_BASE + i * BALDUR_DPU_INTF_STEP;
		wr(mdssVa, io + BALDUR_DPU_INTF_INTR_CLEAR, 0xFFFFFFFFU);
	}
	wr(mdssVa, BALDUR_DPU_INTF1_TEAR_INTR_CLR, 0xFFFFFFFFU);
	wr(mdssVa, BALDUR_DPU_INTF2_TEAR_INTR_CLR, 0xFFFFFFFFU);

	if ((initMdssSt & BALDUR_DPU_MDSS_HW_INTR_DSI0) != 0U && mapMmio(gDpu.dsi[0], BALDUR_DSI0_PA, BALDUR_DSI_SIZE)) {
		sanitizeStrayDsi(gDpu.dsi[0].va, 0U);
	}
	if ((initMdssSt & BALDUR_DPU_MDSS_HW_INTR_DSI1) != 0U && mapMmio(gDpu.dsi[1], BALDUR_DSI1_PA, BALDUR_DSI_SIZE)) {
		sanitizeStrayDsi(gDpu.dsi[1].va, 1U);
	}
}

void updateMdssIrqMaskLocked(void)
{
	if (!gDpu.mdss.va || gIrq.spiAttached == 0U) {
		return;
	}
	uint32_t mask = 0U;
	if (__atomic_load_n(&gIrq.sleeping, __ATOMIC_ACQUIRE) == 0U &&
	    __atomic_load_n(&gIrq.stats.storm_tripped, __ATOMIC_ACQUIRE) == 0U) {
		if (__atomic_load_n(&gIrq.intWanted, __ATOMIC_ACQUIRE) != 0U) {
			mask |= BALDUR_DPU_IRQ_INTF1_VSYNC;
		}
		if (__atomic_load_n(&gIrq.extWanted, __ATOMIC_ACQUIRE) != 0U) {
			mask |= (BALDUR_DPU_IRQ_INTF0_VSYNC | BALDUR_DPU_IRQ_INTF0_UNDERRUN);
		}
	}
	if (mask != 0U) {
		wr(gDpu.mdss.va, BALDUR_DPU_MDP_INTR_CLEAR, mask);
	}
	wr(gDpu.mdss.va, BALDUR_DPU_MDP_INTR_EN, mask);
	if (armcpu_spi_mask) {
		(void)armcpu_spi_mask(BALDUR_DPU_MDSS_INTID, mask == 0U);
	}
}

/* Primary GICv3 SPI 83 (INTID 115) video-mode ISR: O(1), zero locks, zero allocs, zero IOLog. */
void baldurMdssVsyncIsr(void *)
{
	__atomic_fetch_add(&gIrq.isrActive, 1U, __ATOMIC_ACQ_REL);
	const uintptr_t mdssVa = gDpu.mdss.va;
	if (!mdssVa || __atomic_load_n(&gIrq.stats.storm_tripped, __ATOMIC_ACQUIRE) != 0U) {
		if (mdssVa) {
			wr(mdssVa, BALDUR_DPU_MDP_INTR_EN, 0U);
		}
		if (armcpu_spi_mask) {
			(void)armcpu_spi_mask(BALDUR_DPU_MDSS_INTID, true);
		}
		__atomic_fetch_sub(&gIrq.isrActive, 1U, __ATOMIC_RELEASE);
		return;
	}

	const uint32_t en = rd(mdssVa, BALDUR_DPU_MDP_INTR_EN);
	const uint32_t st = rd(mdssVa, BALDUR_DPU_MDP_INTR_STATUS);
	const uint32_t handled = st & en;
	if (st != 0U) {
		wr(mdssVa, BALDUR_DPU_MDP_INTR_CLEAR, st);
	}

	if (handled != 0U) {
		const uint64_t absNow  = mach_absolute_time();
		const uint64_t contNow = mach_continuous_time();
		gIrq.stats.spurious_streak = 0U;

		if ((handled & BALDUR_DPU_IRQ_INTF1_VSYNC) != 0U) {
			if (gIrq.stats.last_abs != 0ULL && absNow >= gIrq.stats.last_abs) {
				const uint32_t dtUs = baldur_dpu_ticks_to_us(absNow - gIrq.stats.last_abs, gIrq.ticksPerSec);
				gIrq.stats.dt_last_us = dtUs;
				if (gIrq.stats.dt_samples == 0U || dtUs < gIrq.stats.dt_min_us) {
					gIrq.stats.dt_min_us = dtUs;
				}
				if (gIrq.stats.dt_samples == 0U || dtUs > gIrq.stats.dt_max_us) {
					gIrq.stats.dt_max_us = dtUs;
				}
				gIrq.stats.dt_samples++;
			}
			__atomic_store_n(&gIrq.stats.last_abs, absNow, __ATOMIC_RELEASE);
			gIrq.stats.last_cont  = contNow;
			gIrq.stats.last_frame = rd(mdssVa, BALDUR_DPU_INTF1_BASE + BALDUR_DPU_INTF_FRAME_COUNT);
			gIrq.stats.count++;
			void (*cb)(void *) = __atomic_load_n(&gIrq.intCb, __ATOMIC_ACQUIRE);
			if (cb) {
				cb(__atomic_load_n(&gIrq.intCtx, __ATOMIC_ACQUIRE));
			}
		}

		if ((handled & BALDUR_DPU_IRQ_INTF0_UNDERRUN) != 0U) {
			__atomic_fetch_add(&gIrq.extUnderrunCount, 1U, __ATOMIC_RELAXED);
		}
		if ((handled & BALDUR_DPU_IRQ_INTF0_VSYNC) != 0U) {
			__atomic_store_n(&gIrq.extLastAbs, absNow, __ATOMIC_RELEASE);
			__atomic_fetch_add(&gIrq.extVblankCount, 1U, __ATOMIC_RELAXED);
			void (*ecb)(uint64_t, uint64_t, void *) = __atomic_load_n(&gIrq.extCb, __ATOMIC_ACQUIRE);
			if (ecb) {
				ecb(absNow, contNow, __atomic_load_n(&gIrq.extCtx, __ATOMIC_ACQUIRE));
			}
		}
	} else {
		/* Acknowledge sibling MDSS/MDP2/HIST status bits on shared level-high SPI 83. */
		const uint32_t st2 = rd(mdssVa, BALDUR_DPU_MDP_INTR2_STATUS);
		if (st2 != 0U) {
			wr(mdssVa, BALDUR_DPU_MDP_INTR2_CLEAR, st2);
		}
		const uint32_t sth = rd(mdssVa, BALDUR_DPU_MDP_HIST_INTR_STATUS);
		if (sth != 0U) {
			wr(mdssVa, BALDUR_DPU_MDP_HIST_INTR_CLEAR, sth);
		}
		gIrq.stats.spurious_total++;
		gIrq.stats.spurious_streak++;
		if (gIrq.stats.spurious_streak >= gIrq.stats.storm_limit) {
			__atomic_store_n(&gIrq.stats.storm_tripped, 1U, __ATOMIC_RELEASE);
			wr(mdssVa, BALDUR_DPU_MDP_INTR_EN, 0U);
			wr(mdssVa, BALDUR_DPU_MDP_INTR_CLEAR, 0xFFFFFFFFU);
			if (armcpu_spi_mask) {
				(void)armcpu_spi_mask(BALDUR_DPU_MDSS_INTID, true);
			}
		}
	}

	__atomic_fetch_sub(&gIrq.isrActive, 1U, __ATOMIC_RELEASE);
}

void ensureVsyncIrqAttached(void)
{
	if (__atomic_load_n(&gIrq.spiAttached, __ATOMIC_ACQUIRE) != 0U) {
		return;
	}
	if (!armcpu_spi_attach) {
		return;
	}
	if (!mapMmio(gDpu.mdss, BALDUR_DPU_MDSS_PA, BALDUR_DPU_MDSS_SIZE)) {
		return;
	}
	if (!gIrq.lock) {
		gIrq.lock = IOLockAlloc();
		if (!gIrq.lock) {
			return;
		}
	}
	uint64_t freq = 0ULL;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
	gIrq.ticksPerSec       = freq ? freq : 19200000ULL;
	gIrq.stats.storm_limit = BALDUR_DPU_VSYNC_STORM_LIMIT;

	sanitizeMdssIrqs(gDpu.mdss.va);

	uint32_t rb = 0U;
	uint64_t router = 0ULL;
	const IOReturn rc = armcpu_spi_attach(BALDUR_DPU_MDSS_INTID, false, &baldurMdssVsyncIsr,
	                                      nullptr, &rb, &router);
	if (rc != kIOReturnSuccess) {
		baldur_boot_log("baldur-dpu: MDSS SPI 83 attach FAILED rc=0x%x\r\n", (unsigned)rc);
		return;
	}
	gIrq.attachRb     = rb;
	gIrq.attachRouter = router;
	__atomic_store_n(&gIrq.spiAttached, 1U, __ATOMIC_RELEASE);
	__atomic_store_n(&gIrq.intReady, 1U, __ATOMIC_RELEASE);

	IOLockLock(gIrq.lock);
	updateMdssIrqMaskLocked();
	IOLockUnlock(gIrq.lock);
	baldur_boot_log("baldur-dpu: video-mode VSync IRQ attached INTID=%u rb=0x%x router=0x%llx\r\n",
	                BALDUR_DPU_MDSS_INTID, rb, (unsigned long long)router);
}

void probeLiveTimingAndRefresh(void)
{
	if (!gDpu.mdss.va) {
		return;
	}
	const uint32_t f0 = rd(gDpu.mdss.va, BALDUR_DPU_INTF1_BASE + BALDUR_DPU_INTF_FRAME_COUNT);
	IOSleep(200);
	const uint32_t f1 = rd(gDpu.mdss.va, BALDUR_DPU_INTF1_BASE + BALDUR_DPU_INTF_FRAME_COUNT);
	const uint32_t measured = (f1 > f0) ? (f1 - f0) * 5U : 120U;
	if (measured >= 25U && measured <= 180U) {
		gDpu.baseHz = measured;
		gDpu.liveHz = measured;
	}
	if (mapMmio(gDpu.dsi[0], BALDUR_DSI0_PA, BALDUR_DSI_SIZE)) {
		const uint32_t tot = rd(gDpu.dsi[0].va, BALDUR_DSI_REG_TOTAL);
		const uint32_t vt = ((tot >> 16) & 0xFFFFU) + 1U;
		if (vt >= BALDUR_PANEL_HEIGHT + 30U && vt <= 20000U) {
			gDpu.baseVtotal = vt;
			gDpu.liveVtotal = vt;
		}
	}
	baldur_boot_log("baldur-dpu: live timing baseHz=%u baseVtotal=%u (INTF1 f=%u->%u)\r\n",
	                gDpu.baseHz, gDpu.baseVtotal, f0, f1);

	/* Honor explicit vsync= boot-arg if lower than ABL clock (seamless VFP stretch). */
	uint32_t wantHz = 0U;
	if (PE_parse_boot_argn("vsync", &wantHz, sizeof(wantHz)) && wantHz >= 30U && wantHz < gDpu.baseHz) {
		(void)baldur_dpu_set_refresh_hz(wantHz);
	}
}

} /* namespace */

extern "C" bool
baldur_dpu_set_refresh_hz(uint32_t target_hz)
{
	if (!gDpu.mdss.va || gDpu.ctlIdx < 0) {
		return false;
	}
	if (!mapMmio(gDpu.dsi[0], BALDUR_DSI0_PA, BALDUR_DSI_SIZE) ||
	    !mapMmio(gDpu.dsi[1], BALDUR_DSI1_PA, BALDUR_DSI_SIZE)) {
		return false;
	}
	const uint32_t newVt = baldur_dpu_compute_vfp_vtotal(gDpu.baseVtotal, gDpu.baseHz, target_hz);
	if (newVt == gDpu.liveVtotal) {
		return true;
	}

	/* Patch 0065/0110 sequence:
	 * 1) Update DSI_TOTAL.V_TOTAL on both bonded DSI0 + DSI1 hosts
	 * 2) Update INTF_VSYNC_PERIOD_F0 = vtotal * (INTF_HSYNC_CTL >> 16) on INTF_1 + INTF_2
	 * 3) Flush INTF_1 + INTF_2 via CTL_INTF_FLUSH (0x110) + CTL_FLUSH (BIT 31 | BIT 17) */
	for (unsigned i = 0U; i < 2U; ++i) {
		uint32_t tot = rd(gDpu.dsi[i].va, BALDUR_DSI_REG_TOTAL);
		tot = (tot & 0x0000FFFFU) | (((newVt - 1U) & 0xFFFFU) << 16);
		wr(gDpu.dsi[i].va, BALDUR_DSI_REG_TOTAL, tot);
	}
	const uint32_t intfBases[2] = { BALDUR_DPU_INTF1_BASE, BALDUR_DPU_INTF2_BASE };
	for (unsigned i = 0U; i < 2U; ++i) {
		const uint32_t hsyncPeriod = rd(gDpu.mdss.va, intfBases[i] + BALDUR_DPU_INTF_HSYNC_CTL) >> 16;
		if (hsyncPeriod != 0U) {
			wr(gDpu.mdss.va, intfBases[i] + BALDUR_DPU_INTF_VSYNC_PERIOD_F0, newVt * hsyncPeriod);
		}
	}
	const uint32_t intfActive = rd(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_INTF_ACTIVE);
	const uint32_t intfMask = intfActive ? intfActive : ((1U << 1) | (1U << 2));
	wr(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_INTF_FLUSH, intfMask);
	wr(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_FLUSH,
	   BALDUR_DPU_FLUSH_INTF_SUMMARY | BALDUR_DPU_FLUSH_CTL);

	gDpu.liveVtotal = newVt;
	gDpu.liveHz = (uint32_t)(((uint64_t)gDpu.baseHz * gDpu.baseVtotal + (newVt / 2U)) / newVt);
	baldur_boot_log("baldur-dpu: seamless VFP switch vtotal=%u->%u target=%uHz live=%uHz\r\n",
	                gDpu.baseVtotal, gDpu.liveVtotal, target_hz, gDpu.liveHz);
	return true;
}

extern "C" uint32_t
baldur_dpu_live_hz(void)
{
	return gDpu.liveHz;
}

extern "C" bool
baldur_dpu_direct_start(uint64_t panel_pa, uint32_t width, uint32_t height, uint32_t stride, uint32_t mode)
{
	if (gDpu.live || gDpu.tried || mode == 0U) {
		return gDpu.live;
	}
	gDpu.tried = true;
	gDpu.panel = (uint32_t)panel_pa;
	gDpu.width = width;
	gDpu.height = height;
	gDpu.stride = stride;

	if (!mapMmio(gDpu.mdss, BALDUR_DPU_MDSS_PA, BALDUR_DPU_MDSS_SIZE) ||
	    !mapMmio(gDpu.smmu, BALDUR_DPU_SMMU_PA, BALDUR_DPU_SMMU_SIZE)) {
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:mmio-map");
		baldur_boot_log("baldur-dpu: REFUSED MMIO map failed\r\n");
		return false;
	}

	struct baldur_dpu_vig_regs vig[2] = {};
	for (unsigned p = 0U; p < 2U; ++p) {
		const uint32_t r = kVigRec0[p];
		vig[p].addr   = rd(gDpu.mdss.va, r + BALDUR_DPU_REC_ADDR);
		vig[p].stride = rd(gDpu.mdss.va, r + BALDUR_DPU_REC_STRIDE);
		vig[p].size   = rd(gDpu.mdss.va, r + BALDUR_DPU_REC_SIZE);
		vig[p].xy     = rd(gDpu.mdss.va, r + BALDUR_DPU_REC_XY);
	}

	struct baldur_dpu_ctl_regs ctls[BALDUR_DPU_CTL_COUNT] = {};
	for (unsigned c = 0U; c < BALDUR_DPU_CTL_COUNT; ++c) {
		const uint32_t co = BALDUR_DPU_CTL_BASE + c * BALDUR_DPU_CTL_STEP;
		ctls[c].layer0       = rd(gDpu.mdss.va, co + BALDUR_DPU_CTL_LAYER0);
		ctls[c].layer1       = rd(gDpu.mdss.va, co + BALDUR_DPU_CTL_LAYER1);
		ctls[c].top          = rd(gDpu.mdss.va, co + BALDUR_DPU_CTL_TOP);
		ctls[c].flush        = rd(gDpu.mdss.va, co + BALDUR_DPU_CTL_FLUSH);
		ctls[c].intf_active  = rd(gDpu.mdss.va, co + BALDUR_DPU_CTL_INTF_ACTIVE);
		ctls[c].fetch_active = rd(gDpu.mdss.va, co + BALDUR_DPU_CTL_FETCH_ACTIVE);
	}

	gDpu.ctlIdx = baldur_dpu_pick_active_ctl(ctls);
	if (gDpu.ctlIdx >= 0) {
		gDpu.ctlOff = BALDUR_DPU_CTL_BASE + (uint32_t)gDpu.ctlIdx * BALDUR_DPU_CTL_STEP;
	}

	probeLiveTimingAndRefresh();
	ensureVsyncIrqAttached();

	if (baldur_apps_smmu_lock() != 0) {
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:smmu-lock");
		return false;
	}

	const uint32_t id0 = rd(gDpu.smmu.va, 0x20U);
	const uint32_t id1 = rd(gDpu.smmu.va, 0x24U);
	const uint32_t nsmr = id0 & 0xFFU;
	const uint32_t ncb  = id1 & 0xFFU;
	const uint32_t page = (id1 & (1U << 31)) ? 0x10000U : 0x1000U;
	const uint32_t numpage = 1U << (((id1 >> 28) & 7U) + 1U);
	const bool smmuGeomOk = ((id1 >> 31) == 0U && nsmr > 0U && ncb >= 3U && ncb <= 128U &&
	    numpage <= 128U && (uint64_t)(numpage + ncb) * page <= BALDUR_DPU_SMMU_SIZE);

	uint32_t smrs[128] = {}, s2crs[128] = {}, sctlrs[128] = {};
	const uint32_t scan = (nsmr < 128U) ? nsmr : 128U;
	uint32_t smrIdx = ~0U, oldS2cr = 0U, oldBank = ~0U;
	if (smmuGeomOk) {
		for (uint32_t i = 0U; i < scan; ++i) {
			smrs[i]  = rd(gDpu.smmu.va, 0x800U + 4U * i);
			s2crs[i] = rd(gDpu.smmu.va, 0xC00U + 4U * i);
		}
		for (uint32_t b = 0U; b < ncb; ++b) {
			sctlrs[b] = rd(gDpu.smmu.va, (numpage + b) * page);
		}
		oldBank = baldur_dpu_find_smr_bank(smrs, s2crs, scan, ncb, BALDUR_DPU_SMMU_SID, &smrIdx, &oldS2cr);
		if (oldBank == ~0U) {
			oldBank = baldur_dpu_find_smr_bank(smrs, s2crs, scan, ncb, BALDUR_DPU_SMMU_SID_ALT, &smrIdx, &oldS2cr);
		}
	}

	snprintf(gDpu.census, sizeof(gDpu.census),
	         "V0=%x/s%u/sz%x/xy%x V1=%x/s%u/xy%x ctl=%d cb%u hz=%u vt=%u",
	         vig[0].addr, vig[0].stride & 0xFFFFU, vig[0].size, vig[0].xy,
	         vig[1].addr, vig[1].stride & 0xFFFFU, vig[1].xy, gDpu.ctlIdx,
	         oldBank < ncb ? oldBank : 999U, gDpu.liveHz, gDpu.liveVtotal);
	baldur_boot_log("baldur-dpu: census %s\r\n", gDpu.census);

	if (mode < 2U) {
		baldur_apps_smmu_unlock();
		snprintf(gDpu.status, sizeof(gDpu.status), "census-only(hz=%u)", gDpu.liveHz);
		return false;
	}
	if (!baldur_dpu_validate_vig_pair(width, height, stride, gDpu.panel, vig)) {
		baldur_apps_smmu_unlock();
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:vig-mismatch");
		baldur_boot_log("baldur-dpu: REFUSED VIG mismatch (want pa=%#x %ux%u s=%u)\r\n",
		                gDpu.panel, width, height, stride);
		return false;
	}
	if (gDpu.ctlIdx < 0 || !smmuGeomOk || oldBank >= ncb) {
		baldur_apps_smmu_unlock();
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:ctl%d-smr%u", gDpu.ctlIdx, oldBank);
		return false;
	}

	const uint32_t newBank = baldur_dpu_pick_free_bank(smrs, s2crs, scan, sctlrs, ncb);
	if (newBank >= ncb) {
		baldur_apps_smmu_unlock();
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:no-free-cb");
		return false;
	}

	gDpu.oldBank = oldBank;
	gDpu.newBank = newBank;
	gDpu.smrIdx  = smrIdx;
	gDpu.oldS2cr = oldS2cr;
	gDpu.cbVa    = gDpu.smmu.va + (uintptr_t)(numpage + newBank) * page;

	const uint64_t panelBytes = (uint64_t)stride * height;
	const size_t totalBytes = (size_t)BALDUR_DPU_PT_TOTAL_PAGES * 0x1000U;
	gDpu.ptBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task,
	    static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) | static_cast<IOOptionBits>(kIODirectionInOut),
	    totalBytes, 0x000000FFFFFFF000ULL);
	if (!gDpu.ptBuf || gDpu.ptBuf->prepare(kIODirectionInOut) != kIOReturnSuccess) {
		baldur_apps_smmu_unlock();
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:pt-alloc");
		return false;
	}
	IOByteCount segLen = 0;
	gDpu.ptPa = gDpu.ptBuf->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
	gDpu.ptVa = reinterpret_cast<uintptr_t>(gDpu.ptBuf->getBytesNoCopy());
	if (!gDpu.ptPa || !gDpu.ptVa || segLen < totalBytes ||
	    !baldur_dpu_pt_init_tables(reinterpret_cast<uint64_t *>(gDpu.ptVa), gDpu.ptPa, gDpu.panel, panelBytes)) {
		baldur_apps_smmu_unlock();
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:pt-init");
		return false;
	}
	cleanRange(gDpu.ptVa, totalBytes);

	/* Program fresh high context bank offline, then atomically flip S2CR[smrIdx] -> newBank. */
	wr(gDpu.smmu.va, 0x1800U + 4U * newBank, BALDUR_DPU_SMMU_CBA2R_VA64);
	wr(gDpu.smmu.va, 0x1000U + 4U * newBank, BALDUR_DPU_SMMU_CBAR_S1_BYP);
	wr(gDpu.cbVa, 0x10U, BALDUR_DPU_SMMU_TCR2_40BIT);
	wr(gDpu.cbVa, 0x30U, BALDUR_DPU_SMMU_TCR_64GB);
	wr(gDpu.cbVa, 0x20U, (uint32_t)(gDpu.ptPa & 0xFFFFFFFFULL));
	wr(gDpu.cbVa, 0x24U, (uint32_t)(gDpu.ptPa >> 32));
	wr(gDpu.cbVa, 0x28U, 0U);
	wr(gDpu.cbVa, 0x2CU, 0U);
	wr(gDpu.cbVa, 0x38U, BALDUR_DPU_SMMU_MAIR0);
	wr(gDpu.cbVa, 0x3CU, 0U);
	tlbInvalidate(gDpu.cbVa);
	wr(gDpu.cbVa, 0x58U, rd(gDpu.cbVa, 0x58U));
	wr(gDpu.cbVa, 0x00U, BALDUR_DPU_SMMU_SCTLR_ON);

	const uint32_t rbSctlr = rd(gDpu.cbVa, 0x00U);
	if ((rbSctlr & 1U) == 0U) {
		wr(gDpu.cbVa, 0x00U, 0U);
		baldur_apps_smmu_unlock();
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:cb%u-rb=%x", newBank, rbSctlr);
		return false;
	}

	const uint32_t newS2cr = (oldS2cr & ~0xFFU) | newBank;
	const uint32_t f0 = rd(gDpu.mdss.va, BALDUR_DPU_INTF1_BASE + BALDUR_DPU_INTF_FRAME_COUNT);
	wr(gDpu.smmu.va, 0xC00U + 4U * smrIdx, newS2cr);
	const uint32_t rbS2cr = rd(gDpu.smmu.va, 0xC00U + 4U * smrIdx);
	baldur_apps_smmu_unlock();

	if ((rbS2cr & 0xFFU) != newBank) {
		bankBack();
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:s2cr%u-rb=%x", smrIdx, rbS2cr);
		return false;
	}

	for (int i = 0; i < 60; ++i) {
		IOSleep(1);
		if (rd(gDpu.cbVa, 0x58U) & BALDUR_DPU_SMMU_FSR_FAULT) {
			break;
		}
	}
	const uint32_t fsr = rd(gDpu.cbVa, 0x58U);
	const uint32_t f1 = rd(gDpu.mdss.va, BALDUR_DPU_INTF1_BASE + BALDUR_DPU_INTF_FRAME_COUNT);
	if ((fsr & BALDUR_DPU_SMMU_FSR_FAULT) != 0U || f1 == f0) {
		const uint32_t farHi = rd(gDpu.cbVa, 0x64U);
		const uint32_t farLo = rd(gDpu.cbVa, 0x60U);
		bankBack();
		snprintf(gDpu.status, sizeof(gDpu.status), "reverted:cb%u-fsr=%x-far=%x%08x-f=%u->%u",
		         newBank, fsr, farHi, farLo, f0, f1);
		baldur_boot_log("baldur-dpu: %s (reverted to CB%u)\r\n", gDpu.status, oldBank);
		return false;
	}

	uint32_t flushRem = 0U;
	if (!probeFlushMode(&flushRem) || (rd(gDpu.cbVa, 0x58U) & BALDUR_DPU_SMMU_FSR_FAULT) != 0U) {
		const uint32_t fsr2 = rd(gDpu.cbVa, 0x58U);
		bankBack();
		snprintf(gDpu.status, sizeof(gDpu.status), "reverted:ctl%d-flush=%x-fsr=%x",
		         gDpu.ctlIdx, flushRem, fsr2);
		baldur_boot_log("baldur-dpu: %s\r\n", gDpu.status);
		return false;
	}

	gDpu.live = true;
	__atomic_store_n(&native_ufs_dpu_state,
	    (1U << 31) | ((uint32_t)gDpu.ctlIdx << 16) | (gDpu.needCtlStart ? 0x100U : 0U) | gDpu.newBank,
	    __ATOMIC_RELEASE);
	snprintf(gDpu.status, sizeof(gDpu.status), "ACTIVE(cb=%u<-%u,smr=%u,ctl=%d,mask=0x%x,hz=%u,vt=%u)",
	         gDpu.newBank, gDpu.oldBank, gDpu.smrIdx, gDpu.ctlIdx, gDpu.flushMask, gDpu.liveHz, gDpu.liveVtotal);
	baldur_boot_log("baldur-dpu: %s\r\n", gDpu.status);
	return true;
}

extern "C" uint32_t
native_ufs_dpu_map(unsigned slot, const uint64_t *pages, unsigned count)
{
	if (!gDpu.live || !gDpu.ptVa) {
		return 0U;
	}
	uint64_t *pt = reinterpret_cast<uint64_t *>(gDpu.ptVa);
	const uint32_t iova = baldur_dpu_pt_map_slot(pt, slot, pages, count);
	if (!iova) {
		return 0U;
	}
	const uintptr_t l3Va = gDpu.ptVa +
	    (uintptr_t)(BALDUR_DPU_PT_L3_FIRST_PAGE + slot * BALDUR_DPU_SLOT_L3_PER_SLOT) * 0x1000U;
	cleanRange(l3Va, (size_t)BALDUR_DPU_SLOT_PAGES * sizeof(uint64_t));
	tlbInvalidate(gDpu.cbVa);
	return iova;
}

extern "C" bool
baldur_dpu_faulted(void)
{
	if (!gDpu.live) {
		return true;
	}
	const uint32_t fsr = rd(gDpu.cbVa, 0x58U);
	if ((fsr & BALDUR_DPU_SMMU_FSR_FAULT) == 0U) {
		return false;
	}
	gDpu.faults++;
	const uint32_t farHi = rd(gDpu.cbVa, 0x64U);
	const uint32_t farLo = rd(gDpu.cbVa, 0x60U);
	baldur_boot_log("baldur-dpu: SMMU FAULT #%u FSR=%08x FAR=%08x%08x -> reverting to CB%u\r\n",
	                gDpu.faults, fsr, farHi, farLo, gDpu.oldBank);
	snprintf(gDpu.status, sizeof(gDpu.status), "fault-reverted(#%u,fsr=%x)", gDpu.faults, fsr);
	gDpu.live = false;
	__atomic_store_n(&native_ufs_dpu_state, 0U, __ATOMIC_RELEASE);
	writePipesAndFlush(gDpu.panel, gDpu.stride);
	(void)waitFlushClear(BALDUR_DPU_FLUSH_VIG01, 60);
	bankBack();
	return true;
}

extern "C" bool
baldur_dpu_flip(uint32_t iova, uint32_t stride)
{
	if (!gDpu.live || baldur_dpu_faulted()) {
		return false;
	}
	writePipesAndFlush(iova, stride ? stride : gDpu.stride);
	gDpu.flips++;
	return true;
}

extern "C" bool
baldur_dpu_flush_pending(uint32_t *raw_flush)
{
	if (!gDpu.live || baldur_dpu_faulted()) {
		if (raw_flush) {
			*raw_flush = 0U;
		}
		return false;
	}
	const uint32_t fl = rd(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_FLUSH);
	if (raw_flush) {
		*raw_flush = fl;
	}
	return (fl & BALDUR_DPU_FLUSH_VIG01) != 0U;
}

extern "C" uint32_t
baldur_dpu_vig0_addr(void)
{
	return gDpu.mdss.va ? rd(gDpu.mdss.va, BALDUR_DPU_VIG0_REC0 + BALDUR_DPU_REC_ADDR) : 0U;
}

extern "C" uint32_t
baldur_dpu_panel_iova(void)
{
	return gDpu.panel;
}

extern "C" uint32_t
baldur_dpu_panel_stride(void)
{
	return gDpu.stride;
}

/* ---- Strong GopFramebuffer VBlank & Standby hooks ---- */
extern "C" int
sheng_dpu_vblank_register(void (*cb)(void *), void *ctx)
{
	ensureVsyncIrqAttached();
	if (__atomic_load_n(&gIrq.intReady, __ATOMIC_ACQUIRE) == 0U) {
		return -1;
	}
	__atomic_store_n(&gIrq.intCtx, ctx, __ATOMIC_RELEASE);
	__atomic_store_n(&gIrq.intCb, cb, __ATOMIC_RELEASE);
	return 0;
}

extern "C" void
sheng_dpu_vblank_arm(bool enable)
{
	ensureVsyncIrqAttached();
	if (!gIrq.lock || __atomic_load_n(&gIrq.intReady, __ATOMIC_ACQUIRE) == 0U) {
		return;
	}
	const uint32_t want = enable ? 1U : 0U;
	if (__atomic_exchange_n(&gIrq.intWanted, want, __ATOMIC_ACQ_REL) == want) {
		return;
	}
	IOLockLock(gIrq.lock);
	updateMdssIrqMaskLocked();
	IOLockUnlock(gIrq.lock);
}

extern "C" uint64_t
sheng_dpu_vblank_last_abs(void)
{
	return __atomic_load_n(&gIrq.stats.last_abs, __ATOMIC_ACQUIRE);
}

extern "C" void
sheng_display_standby_notify(bool off)
{
	const uint32_t slp = off ? 1U : 0U;
	__atomic_store_n(&gIrq.sleeping, slp, __ATOMIC_RELEASE);
	__atomic_store_n(&baldur_screen_state, slp, __ATOMIC_RELEASE);
	if (gIrq.lock && gIrq.spiAttached) {
		IOLockLock(gIrq.lock);
		updateMdssIrqMaskLocked();
		IOLockUnlock(gIrq.lock);
	}
	if (!off) {
		baldur_cpufreq_wake_now();
	}
	(void)baldur_backlight_power(!off);
}

extern "C" bool
sheng_display_standby_wait_awake(void)
{
	if (__atomic_load_n(&gIrq.sleeping, __ATOMIC_ACQUIRE) != 0U) {
		sheng_display_standby_notify(false);
	}
	return true;
}

/* ---- Shared MDSS GIC SPI 83 demux for External DisplayPort 0 (INTF_0) ---- */
extern "C" void
baldur_ext_vblank_register(void (*cb)(uint64_t, uint64_t, void *), void *ctx)
{
	ensureVsyncIrqAttached();
	__atomic_store_n(&gIrq.extCtx, ctx, __ATOMIC_RELEASE);
	__atomic_store_n(&gIrq.extCb, cb, __ATOMIC_RELEASE);
}

extern "C" void
baldur_ext_vblank_enable(bool on)
{
	ensureVsyncIrqAttached();
	if (!gIrq.lock || gIrq.spiAttached == 0U) {
		return;
	}
	if (on) {
		__atomic_store_n(&gIrq.extUnderrunCount, 0U, __ATOMIC_RELAXED);
	}
	__atomic_store_n(&gIrq.extWanted, on ? 1U : 0U, __ATOMIC_RELEASE);
	IOLockLock(gIrq.lock);
	updateMdssIrqMaskLocked();
	IOLockUnlock(gIrq.lock);
}

extern "C" uint32_t
baldur_ext_vblank_count(void)
{
	return __atomic_load_n(&gIrq.extVblankCount, __ATOMIC_ACQUIRE);
}

extern "C" uint32_t
baldur_ext_underrun_count(void)
{
	return __atomic_load_n(&gIrq.extUnderrunCount, __ATOMIC_ACQUIRE);
}

extern "C" void
baldur_dpu_display_init(void)
{
	ensureVsyncIrqAttached();
	baldur_backlight_start();
}

extern "C" size_t
baldur_dpu_format_diag(char *buf, size_t cap)
{
	if (!buf || cap < 64U) {
		return 0U;
	}
	const uint64_t spiCnt = (gIrq.spiAttached && armcpu_spi_count)
	    ? armcpu_spi_count(BALDUR_DPU_MDSS_INTID) : 0ULL;
	int n = snprintf(buf, cap,
	    "DPU13 %s flips=%u faults=%u vsync=%llu(spi=%llu dt=%u/%u/%uus spur=%u storm=%u) ext=%u(ur=%u)",
	    gDpu.status, gDpu.flips, gDpu.faults,
	    (unsigned long long)gIrq.stats.count, (unsigned long long)spiCnt,
	    gIrq.stats.dt_last_us, gIrq.stats.dt_min_us, gIrq.stats.dt_max_us,
	    gIrq.stats.spurious_total, gIrq.stats.storm_tripped,
	    __atomic_load_n(&gIrq.extVblankCount, __ATOMIC_RELAXED),
	    __atomic_load_n(&gIrq.extUnderrunCount, __ATOMIC_RELAXED));
	return (n > 0) ? ((size_t)n < cap ? (size_t)n : cap - 1U) : 0U;
}
