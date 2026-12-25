/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * TB323FU: DP Alt Mode on the long edge (SoCCP port 0).
 * dp=1 logs PAN/HPD only. dp=2 (default on the USB2-only host) probes
 * after a valid HPD. tb-tpg=1 is isolated. tb-tpg=2 requires the HS
 * host on UTMI and a shared PHY lease. Only UHD60/120 on a pin C
 * plug can take all four lanes. Default is an HBR2 x2
 * 1080p pattern. On the shared diagnostic route, follow that pattern
 * with the external desktop. Manual tests remain available after dp-stop.
 *
 * Register sources: baldur-dp.dtsi, gcc-/dispcc-kaanapali.c, dp_reg.h,
 * dp_aux.c, qmp_v4_dp_aux_init, SM8850 IcelandDp.c S2. Board-specific
 * SBU routing is I2C5 FSA4480 at 0x43 (baldur-power.dtsi, patch 0134).
 */
#include <stdint.h>
#include <string.h>

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSData.h>
#include <kern/clock.h>
#include <vm/memory_types.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>

#include "../BaldurHardware.h"
#include "../BaldurPlatformIpc/BaldurPlatformIpc.h"
#include "../BaldurDpuDisplay/BaldurDpuProto.h"
#include "../BaldurPlatformIpc/BaldurGccArbiter.h"
#include "BaldurQmpV8Tables.h"
#include "BaldurUsbDp.h"
#include "BaldurDpDsc.h"
#include "BaldurDpVideo.h"

extern "C" boolean_t pmap_valid_page(ppnum_t);
extern "C" unsigned int pmap_cache_attributes(ppnum_t);
extern "C" int get_preemption_level(void);
extern "C" void flush_dcache64(addr64_t, unsigned, int);
extern "C" void clean_dcache64(addr64_t, unsigned, int);

namespace {

constexpr uint32_t kDispCcDptx0AuxCbcr      = 0x8074U;
constexpr uint32_t kDispCcDptx0AuxRcg       = 0x8248U;
constexpr uint32_t kDpAuxOff  = 0x0200U;
constexpr uint32_t kDpHwVersion  = 0x000U;
constexpr uint32_t kDpSwReset    = 0x010U;
constexpr uint32_t kDpPhyCtrl    = 0x014U;
constexpr uint32_t kDpIntrStat   = 0x020U;
/* DP AUX offsets */
constexpr uint32_t kDpAuxCtrl    = 0x030U;
constexpr uint32_t kDpAuxData    = 0x034U;
constexpr uint32_t kDpAuxTrans   = 0x038U;
constexpr uint32_t kDpAuxTimeout = 0x03CU;
constexpr uint32_t kDpAuxLimits  = 0x040U;
constexpr uint32_t kDpAuxStatus = 0x044U;
constexpr uint32_t kDpPhyIntClear = 0x04CU;
constexpr uint32_t kAuxDone       = 1U << 3;  /* DP_INTR_AUX_I2C_DONE (AUX_ACK / I2C_ACK) */
constexpr uint32_t kAuxWrongAddr  = 1U << 6;  /* DP_INTR_WRONG_ADDR */
constexpr uint32_t kAuxTimeout    = 1U << 9;  /* DP_INTR_TIMEOUT */
constexpr uint32_t kAuxNackDefer  = 1U << 12; /* DP_INTR_NACK_DEFER (Native AUX_NACK / AUX_DEFER) */
constexpr uint32_t kAuxWrongCount = 1U << 15; /* DP_INTR_WRONG_DATA_CNT */
constexpr uint32_t kAuxI2cNack    = 1U << 18; /* DP_INTR_I2C_NACK */
constexpr uint32_t kAuxI2cDefer   = 1U << 21; /* DP_INTR_I2C_DEFER */
constexpr uint32_t kAuxPllUnlock  = 1U << 24; /* DP_INTR_PLL_UNLOCK_DET */
constexpr uint32_t kAuxPhyError   = 1U << 27; /* DP_INTR_AUX_ERROR */
constexpr uint32_t kAuxStatusMask = kAuxDone | kAuxWrongAddr | kAuxTimeout | kAuxNackDefer |
    kAuxWrongCount | kAuxI2cNack | kAuxI2cDefer | kAuxPllUnlock | kAuxPhyError;
constexpr uint32_t kClockOff = 1U << 31;
constexpr uint32_t kPowerOn = 1U << 31;
constexpr uint32_t kComOffsets[] = {0U, 4U, 8U, 12U, 16U, 28U};

/* Never substitute VIG0_REC0 (+0x2d000, internal display) for a DMA
 * pipeline. The external INTF is beyond the former 1 MiB MDSS mapping. */
static_assert(BALDUR_DPU_CTL_BASE + BALDUR_DPU_CTL_STEP == 0x21000U, "CTL_1 offset");
static_assert(BALDUR_DPU_INTF0_BASE == 0x18E000U, "DP INTF_0 offset");

#include "BaldurDpMirror.inc"

struct MmioWin {
	IOMemoryMap *map = nullptr;
	uintptr_t    va  = 0;
};

struct DpRxCaps {
	uint8_t revision, rate, lanes, extended;
	uint8_t dsc[16], fec, dscValid, fecValid;
};

// A single call object shares the lifetime of the built-in DP worker.
// The helper never needs the IOMFB gate or the slot lock. Source maintenance
// and copying into a reserved back slot are separate, fully joined jobs.
// An unplug or a policy change cannot cancel an active job.
struct DesktopFlush {
	thread_call_t call;
	unsigned mode;
	bool busy, cleanOnly;
	addr64_t address;
	uint8_t *destination;
	unsigned bytes, next, assisted;
	unsigned copyMode, copies, sharedCopies, canceledCopies, helperKiB;
};

static unsigned desktopBlocks(DesktopFlush &job)
{
	// Both threads can finish all remaining work if the other is delayed.
	// Page-aligned chunks share no cache lines. Keep the final partial chunk.
	constexpr unsigned block = 2U << 20;
	unsigned total = 0;
	for (;;) {
		const unsigned off = __atomic_fetch_add(&job.next, block, __ATOMIC_RELAXED);
		if (off >= job.bytes) break;
		const unsigned n = job.bytes - off < block ? job.bytes - off : block;
		if (job.destination)
			memcpy(job.destination + off, reinterpret_cast<const void *>(job.address + off), n);
		else if (job.cleanOnly)
			clean_dcache64(job.address + off, n, false);
		else
			flush_dcache64(job.address + off, n, false);
		total += n;
	}
	return total;
}

static void flushWorker(thread_call_param_t context, thread_call_param_t)
{
	auto &job = *static_cast<DesktopFlush *>(context);
	const unsigned bytes = desktopBlocks(job);
	// The submitter cannot drain another CPU's write-combined stores.
	if (bytes && job.destination) __asm__ volatile("dsb sy" ::: "memory");
	__atomic_store_n(&job.assisted, bytes, __ATOMIC_RELEASE);
}

struct DpState {
	IOLock *lock;
	DesktopFlush flush;
	MmioWin gcc, qmp, dispCc, dp, tcsr, link, p0;
	BaldurDpAltEvent alt;
	uint32_t generation, serviceIrqs;
	bool dirty, testPattern, shared, retry, running, halfBlank;
	bool canSwitch;
	unsigned switchRequested, videoMode;
	// dispext0 owns no main-panel state. Only the worker trains and flips.
	bool desktop, online, changing, writing, queued;
	uint64_t nextFrameSeq, queuedSeq;
	volatile uint64_t latchedSeq;
	bool pendingZc;
	uint32_t pendingZcIova, pendingZcStride;
	int pendingZcSlot;
	IOMemoryDescriptor *pendingZcMem, *shownZcMem;
	uint64_t *zcPages;
	bool followHotplug, resumeOnWake, sleepD3;
	// The catalog can be rebuilt while the display's work loop is busy.
	// Track what the framebuffer saw independently of planGeneration.
	bool published;
	uint32_t publishedGeneration;
	bool currentDesktop() const {
		return published && publishedGeneration == __atomic_load_n(&generation, __ATOMIC_ACQUIRE);
	}
	unsigned shownMode, wantMode, backSlot, changeID;
	// A fault is local to this attachment. Release and recreate the
	// logical display if the active mode fails after WindowServer's ACK.
	bool reconnect, haveStable;
	unsigned stableMode;
	bool starved[baldurVideo::Count+BALDUR_DP_MAX_MODES];
	uintptr_t deskBase;
	IOMemoryMap *desktopSlots; // one WC mapping, lifetime of the worker
	IOMemoryDescriptor *scanout; // lifetime of the DP worker, DP entries only
	unsigned profile;
	uint8_t edid[512];
	DpRxCaps receiver;
	bool dualHbr2, quadTps4;
	unsigned edidLen, modeCount;
	BaldurDpTiming modes[BALDUR_DP_MAX_MODES];
	// Only the serial DP worker builds or retires this catalog. A
	// modeset and its rollback always address the same frozen entries.
	uint32_t planGeneration;
	unsigned extraCount, preferredCount;
	baldurVideo::Mode extra[BALDUR_DP_MAX_MODES];
	const baldurVideo::Mode &plan(unsigned index) const {
		return index < baldurVideo::Count ? baldurVideo::modes[index] : extra[index - baldurVideo::Count];
	}
};

// The lower BootShim destination ends before this pool, the upper one
// begins at its end. An older ADT must not enable these addresses. Recheck
// the loader's actual choices before creating the single WC mapping.
static IOMemoryMap *mapDesktopSlots()
{
	constexpr uint64_t first = baldurVideo::LargeFirst;
	constexpr uint64_t length = 2ULL * baldurVideo::LargeSlot;
	constexpr uint64_t end = first + length;
	static_assert(first == 0xc7800000ULL + 0x04000000ULL && end == 0xcf800000ULL,
	              "reserved gap between BootShim destinations");
	auto *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
	if (!chosen) return nullptr;
	auto overlaps = [](uint64_t base, uint64_t size) {
		return size && base < end && (base >= first || size > first - base);
	};
	auto ranges = [&](const char *key, unsigned step, bool needPool) {
		OSData *d = OSDynamicCast(OSData, chosen->getProperty(key));
		if (!d || !d->getLength() || d->getLength() % step) return false;
		const auto *raw = static_cast<const uint8_t *>(d->getBytesNoCopy());
		bool found = false;
		for (unsigned off = 0; off < d->getLength(); off += step) {
			uint64_t span[2];
			memcpy(span, raw + off, sizeof(span));
			if (!overlaps(span[0],span[1])) continue;
			if (!needPool || found || span[0] != first || span[1] != length) return false;
			found = true;
		}
		return found == needPool;
	};
	const bool reserved = ranges("darwinboot-memory-outside-kept", 16, true) &&
	                      ranges("darwinboot-loader-inputs", 32, false) &&
	                      ranges("darwinboot-memory-outside", 16, false) &&
	                      ranges("darwinboot-memory-excluded", 16, false);
	chosen->release();
	uint64_t audio = 0;
	if (!reserved || (PE_parse_boot_argn("wuji-audio-pa", &audio, sizeof(audio)) && overlaps(audio, 0x80000U)))
		return nullptr;
	for (uint64_t pa = first; pa < end; pa += PAGE_SIZE)
		if (pmap_valid_page(ppnum_t(pa >> PAGE_SHIFT))) return nullptr;
	auto *mem = IOMemoryDescriptor::withPhysicalAddress(first, length, kIODirectionInOut);
	if (!mem) return nullptr;
	IOByteCount contiguous = 0;
	auto *map = mem->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone) == first && contiguous >= length ?
	            mem->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
	mem->release();
	if (!map) return nullptr;
	const uintptr_t va = map->getVirtualAddress();
	if (!va || (va & PAGE_MASK) || map->getLength() != length || map->getPhysicalAddress() != first) {
		map->release();
		return nullptr;
	}
	return map;
}

static bool desktopSupported(const DpState *st, unsigned index)
{
	if (index >= baldurVideo::Count+st->extraCount || st->starved[index]) return false;
	const auto &v = st->plan(index);
	if (v.largeDesktop() && (!st->desktopSlots || !st->shared || !st->testPattern)) return false;
	// Match the DPCD block runPattern actually uses for this lane count.
	if (!v.wide()) return st->dualHbr2;
	return st->alt.mux_mode == 2U && st->alt.pin_assign == 3U &&
	       st->receiver.revision >= 0x12U && st->receiver.rate >= v.rate() &&
	       st->receiver.lanes >= v.lanes() &&
	       (v.rate() != 0x1eU || (st->receiver.revision >= 0x14U && st->quadTps4));
}

DpState *volatile gDp = nullptr;
volatile uint32_t gDpStarted = 0U;

/* Under st->lock, or before the state is published. A new HPD generation
 * invalidates the previous EDID immediately, including a change on a dock
 * that stays connected to USB. These are probe results, not a framebuffer. */
void reportSink(DpState *st, const char *status)
{
	auto *r = IOService::getResourceService();
	if (!r) return;
	if (!st->edidLen) {
		r->removeProperty("BaldurDPBaseEDID");
		r->removeProperty("BaldurDPExtendedEDID");
		r->removeProperty("BaldurDPReceiver");
		r->removeProperty("BaldurDPTimings");
	}
	r->setProperty("BaldurDPGeneration", __atomic_load_n(&st->generation, __ATOMIC_ACQUIRE), 32);
	r->setProperty("BaldurDPHPD", st->alt.connected);
	r->setProperty("BaldurDPMux", st->alt.mux_mode, 32);
	r->setProperty("BaldurDPPin", st->alt.pin_assign, 32);
	r->setProperty("BaldurDPReverse", st->alt.reverse);
	r->setProperty("BaldurDPModeCount", st->modeCount, 32);
	if (st->edidLen) {
		r->setProperty("BaldurDPBaseEDID", st->edid, 128U);
		r->setProperty("BaldurDPExtendedEDID", st->edid, st->edidLen);
		r->setProperty("BaldurDPReceiver", &st->receiver, sizeof(st->receiver));
		if (st->modeCount)
			r->setProperty("BaldurDPTimings", st->modes, sizeof(BaldurDpTiming) * st->modeCount);
		else r->removeProperty("BaldurDPTimings");
	}
	r->setProperty("BaldurDPState", status);
}

inline uint32_t rd32(uintptr_t b, uint32_t off)
{
	uint32_t v = *reinterpret_cast<volatile uint32_t *>(b + off);
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
}
inline void wr32(uintptr_t b, uint32_t off, uint32_t v)
{
	*reinterpret_cast<volatile uint32_t *>(b + off) = v;
	__asm__ volatile("dsb sy" ::: "memory");
}

bool mapWin(MmioWin &w, uint64_t pa, uint64_t sz)
{
	if (w.va) return true;
	IODeviceMemory *m = IODeviceMemory::withRange(pa, sz);
	w.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
	if (m) m->release();
	w.va = w.map ? static_cast<uintptr_t>(w.map->getVirtualAddress()) : 0;
	return w.va != 0;
}

bool waitMask(uintptr_t b, uint32_t off, uint32_t mask, uint32_t want, unsigned tries, unsigned us)
{
	for (unsigned i = 0; i < tries; ++i) {
		if ((rd32(b, off) & mask) == want) return true;
		IODelay(us);
	}
	return (rd32(b, off) & mask) == want;
}

/* One serialized probe. Save only the registers touched by this probe,
 * leaving other users' clock votes and existing USB switch state intact. */
struct AuxProbe {
	// Use extended receiver capabilities for the opt-in four-lane probe.
	// The baseline stream retains the R47 base DPCD training policy.
	static bool readBlockOK(const uint8_t *bytes)
	{
		uint8_t sum = 0;
		for (unsigned i = 0; i < 128U; ++i) sum += bytes[i];
		return bytes[0] && bytes[0] != 0xff && !sum;
	}

	unsigned readExtensions(uint8_t *edid)
	{
		unsigned count = 1U;
		bool segmentUsed = false;
		for (; count <= edid[126] && count < 4U && current(); ++count) {
			uint8_t *block = edid + count * 128U;
			uint32_t rc = 0;
			for (unsigned i = 0; i < 128U && current(); i += 16U) {
				for (unsigned n = 0; n < 3U && current(); ++n) {
					// An I2C STOP can clear the E-DDC segment pointer.
					uint8_t segment = (uint8_t)(count >> 1);
					uint8_t offset = (uint8_t)(count * 128U + i);
					segmentUsed = segment != 0;
					rc = segment ? transfer(true, false, 0x30, &segment, 1) : 0;
					if (!rc) rc = transfer(true, false, 0x50, &offset, 1);
					if (!rc) rc = transfer(true, true, 0x50, block + i, 16);
					if (!rc) break;
					IOSleep(1);
				}
				if (rc) break;
			}
			const bool valid = current() && !rc && readBlockOK(block) &&
			                   (count < 3U || memcmp(block, edid + 128U, 128U));
			baldur_boot_log("BALDUR-DP: EDID ext%u tag=%02x rev=%u rc=%x valid=%u\n",
			                count, block[0], block[1], rc, (unsigned)valid);
			if (!valid) break;
		}
		if (segmentUsed && current()) {
			uint8_t reset = 0;
			(void)transfer(true, false, 0x30, &reset, 1);
			(void)transfer(true, false, 0x50, &reset, 1);
			(void)transfer(true, true, 0x50, &reset, 1);
		}
		return count * 128U;
	}

	DpRxCaps receiver;
	bool dualHbr2, quadTps4;
	void readFec(bool awake)
	{
		// Keep AUX errors distinct from a receiver returning all ones.
		// The base capability is the first byte at 0x090 in both reads.
		uint8_t ignored = 0, one = 0xff, pair[2] = {0xff, 0xff}, fstat = 0xff;
		(void)transfer(false, true, 0x102, &ignored, 1);
		const bool a = dpcd(true, 0x90, &one, 1);
		const uint8_t rep = lastAuxReply;
		const uint32_t hdr = lastAuxHdr, auxSt = lastAuxStatus;
		const bool b = dpcd(true, 0x90, pair, sizeof(pair));
		const uint32_t sRc = current() && auxClocked() ?
		                     transfer(false, true, 0x280U, &fstat, 1U) : (1U << 31);
		receiver.fec = a ? one : pair[0];
		receiver.fecValid = a && b && one == pair[0] && one != 0xff;
		baldur_boot_log("BALDUR-DP: FEC D0=%u one=%02x/%u pair=%02x,%02x/%u valid=%u stat280=%02x/%x rep=%02x hdr=%08x aux=%08x\n",
		                (unsigned)awake, one, (unsigned)a, pair[0], pair[1], (unsigned)b, receiver.fecValid,
		                fstat, sRc, rep, hdr, auxSt);
		if (awake && receiver.dscValid) {
			baldur_boot_log("BALDUR-DP: DSC D0 cap=%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
			                receiver.dsc[0], receiver.dsc[1], receiver.dsc[2], receiver.dsc[3],
			                receiver.dsc[4], receiver.dsc[5], receiver.dsc[6], receiver.dsc[7],
			                receiver.dsc[8], receiver.dsc[9], receiver.dsc[10], receiver.dsc[11],
			                receiver.dsc[12], receiver.dsc[13], receiver.dsc[14], receiver.dsc[15]);
		}
		if (awake && (receiver.fecValid || receiver.dscValid)) {
			IOLockLock(st->lock);
			if (current() && st->edidLen) {
				st->receiver = receiver;
				if (auto *r = IOService::getResourceService())
					r->setProperty("BaldurDPReceiver", &st->receiver, sizeof(st->receiver));
			}
			IOLockUnlock(st->lock);
		}
	}

	void readReceiver()
	{
		uint8_t ext[16] = {};
		bool hasExt = false;
		if (caps[14] & 0x80U) {
			for (unsigned tries = 0U; tries < 3U && current() && auxClocked(); ++tries) {
				if (dpcd(true, 0x2200U, ext, sizeof(ext)) &&
				    ext[0] >= caps[0] && ext[0] <= 0x22U &&
				    (ext[1] == 6 || ext[1] == 10 || ext[1] == 20 || ext[1] == 30) &&
				    ((ext[2] & 31) == 1 || (ext[2] & 31) == 2 || (ext[2] & 31) == 4)) {
					hasExt = true;
					break;
				}
				IOSleep(3);
			}
		}
		// Capture the base pair before a four-lane probe installs extended
		// capabilities. Do not change the published receiver structure.
		dualHbr2 = caps[0] >= 0x12U && caps[1] >= 0x14U && (caps[2] & 31U) >= 2U;
		const uint8_t *rx = hasExt ? ext : caps;
		quadTps4 = (rx[3] & 0x80U) != 0;
		receiver.revision = rx[0];
		receiver.rate = rx[1];
		receiver.lanes = rx[2] & 31U;
		receiver.extended = hasExt;
		if (quad && hasExt) memcpy(caps, ext, sizeof(caps));
		if (rx[0] >= 0x14 || (caps[14] & 0x80U)) {
			receiver.dscValid = dpcd(true, 0x60, receiver.dsc, 16) && receiver.dsc[0] != 0xff;
			readFec(false);
		}
		baldur_boot_log("BALDUR-DP: receiver ext=%u rev=%02x rate=%02x lanes=%u dsc=%02x/%u fec=%02x/%u\n",
		                receiver.extended, receiver.revision, receiver.rate, receiver.lanes,
		                receiver.dsc[0], receiver.dscValid, receiver.fec, receiver.fecValid);
	}
	DpState *st;
	uint32_t generation;
	uintptr_t gcc, cc, dp, qmp, link, p0;
	uint8_t caps[16];
	uint32_t hostRails, modeIndex;
	bool quad, halfBlank, external;
	const baldurVideo::Mode &video() const { return st->plan(modeIndex); }
	uint32_t oldCfg, oldAux, oldPd, oldBias, oldMask, oldAuxCfg[10], oldCom[6];
	uint32_t oldCtrl, oldTimeout, oldLimits, oldPhy, oldReset;
	uint8_t fsaEn, fsaSel;
	bool savedClocks, changedCfg, savedPhy, savedController, savedSwitch;
	bool acquiredGdsc, acquiredAux, acquiredCom, acquiredRef;
	uint32_t lastAuxIntr, lastAuxStatus, lastAuxHdr;
	uint8_t lastAuxReply;

	bool current() const {
		return generation == __atomic_load_n(&st->generation, __ATOMIC_ACQUIRE);
	}

	bool dispAhbLive() const
	{
		if (!gcc || !cc) return false;
		const uint32_t disp = rd32(gcc, 0x27004U);
		if ((disp & kClockOff) && (disp & 3U) != 3U) return false;
		return (rd32(cc, 0x9000U) & kPowerOn) && !(rd32(cc, 0x80C4U) & kClockOff);
	}

	bool phyAuxLive() const
	{
		return gcc && qmp && (rd32(gcc, 0x50018U) & kPowerOn) &&
		       !((rd32(gcc, 0x39068U) | rd32(gcc, 0x3906cU)) & kClockOff);
	}

	bool auxClocked() const
	{
		return dp && phyAuxLive() && dispAhbLive() &&
		       (rd32(cc, kDispCcDptx0AuxCbcr) & (kClockOff | 1U)) == 1U;
	}

	struct ScopedUsbPhy {
		ScopedUsbPhy() { baldur_usb_phy_lock(); baldur_usb_phy_transition_begin(); }
		~ScopedUsbPhy() { baldur_usb_phy_transition_end(); baldur_usb_phy_unlock(); }
	};

	/* Strictly read-only, non-fatal LTTPR capability & repeater FEC diagnostic dump. */
	void probeLttprDiag(const char *tag)
	{
		if (!current() || !auxClocked()) return;
		uint8_t lttpr[5] = {0xff, 0xff, 0xff, 0xff, 0xff};
		uint8_t repFec = 0xff;
		const uint32_t rc1 = transfer(false, true, 0xF0000U, lttpr, sizeof(lttpr));
		const uint8_t rep1 = lastAuxReply;
		const uint32_t aux1 = lastAuxStatus;
		const uint32_t rc2 = current() && auxClocked() ?
		                     transfer(false, true, 0xF0294U, &repFec, 1U) : (1U << 31);
		const uint8_t rep2 = lastAuxReply;
		baldur_boot_log("BALDUR-DP: LTTPR[%s] f0000=%02x,%02x,%02x,%02x,%02x rc=%x/%02x f0294=%02x rc2=%x/%02x aux=%08x\n",
		                tag, lttpr[0], lttpr[1], lttpr[2], lttpr[3], lttpr[4],
		                rc1, rep1, repFec, rc2, rep2, aux1);
	}

	bool clocks()
	{
		if (!mapWin(st->gcc, BALDUR_GCC_PA, 0x60000U) ||
		    !mapWin(st->dispCc, BALDUR_DISPCC_PA, BALDUR_DISPCC_SIZE) ||
		    !mapWin(st->tcsr, 0x01FD5000ULL, 0x1000U) ||
		    !mapWin(st->qmp, BALDUR_USB_DP_QMPPHY_PA, BALDUR_USB_DP_QMPPHY_SIZE) ||
		    !mapWin(st->dp, BALDUR_DP0_AHB_PA, 0x1000U)) return false;
		gcc = st->gcc.va; cc = st->dispCc.va; dp = st->dp.va; qmp = st->qmp.va;
		const uint32_t disp = rd32(gcc, 0x27004U);
		if ((disp & kClockOff) && (disp & 3U) != 3U) {
			baldur_boot_log("BALDUR-DP: DISP_AHB off %08x\n", disp);
			return false;
		}
		const uint32_t domain = rd32(cc, 0x9000U), ahb = rd32(cc, 0x80C4U), mdp = rd32(cc, 0x8010U);
		const uint32_t link = rd32(cc, 0x805CU);
		baldur_boot_log("BALDUR-DP: mdss=%08x ahb=%08x mdp=%08x link=%08x\n", domain, ahb, mdp, link);
		if (!(domain & kPowerOn) || ((ahb | mdp) & kClockOff) || (link & 1U)) return false;
		oldCfg = rd32(cc, kDispCcDptx0AuxRcg + 4U);
		oldAux = rd32(cc, kDispCcDptx0AuxCbcr);
		savedClocks = true;
		if (oldCfg & 0x700U) {
			changedCfg = true;
			wr32(cc, kDispCcDptx0AuxRcg + 4U, (oldCfg & ~0x71fU) | 1U);
			wr32(cc, kDispCcDptx0AuxRcg, rd32(cc, kDispCcDptx0AuxRcg) | 1U);
			if (!waitMask(cc, kDispCcDptx0AuxRcg, 1U, 0U, 500U, 5U)) return false;
		}
		if (!(oldAux & 1U)) wr32(cc, kDispCcDptx0AuxCbcr, oldAux | 1U);
		if (!waitMask(cc, kDispCcDptx0AuxCbcr, kClockOff, 0U, 200U, 10U)) return false;

		uint32_t rails = hostRails;
		if (!st->shared) (void)baldur_rpmh_vote_usb_rails(&rails);
		uint32_t gdsc = rd32(gcc, 0x50018U);
		baldur_boot_log("BALDUR-DP: rpmh=%x USB3_PHY_GDSC=%08x AUX=%08x\n",
		                rails, gdsc, rd32(cc, kDispCcDptx0AuxCbcr));
		if (rails != 0xfU || !current()) return false;
		if (!(gdsc & kPowerOn)) {
			if (st->shared) return false; /* Never resume or collapse the host's PHY. */
			acquiredGdsc = (gdsc & 1U) != 0;
			wr32(gcc, 0x50018U, gdsc & ~1U);
			if (!waitMask(gcc, 0x50018U, kPowerOn, kPowerOn, 2000U, 10U)) return false;
		}
		acquiredAux = !(rd32(gcc, 0x39068U) & 1U);
		acquiredRef = !(rd32(st->tcsr.va, 0x4cU) & 1U);
		acquiredCom = !(rd32(gcc, 0x3906cU) & 1U);
		if (acquiredAux) wr32(gcc, 0x39068U, rd32(gcc, 0x39068U) | 1U);
		if (acquiredRef) wr32(st->tcsr.va, 0x4cU, rd32(st->tcsr.va, 0x4cU) | 1U);
		IODelay(10);
		if (acquiredCom) wr32(gcc, 0x3906cU, rd32(gcc, 0x3906cU) | 1U);
		return waitMask(gcc, 0x39068U, kClockOff, 0U, 200U, 10U) &&
		       waitMask(gcc, 0x3906cU, kClockOff, 0U, 200U, 10U);
	}

	bool routeSbu(bool reverse)
	{
		/* Verify SE5 and its wrapper clocks before touching GENI registers. */
		auto *vote = reinterpret_cast<volatile uint32_t *>(gcc + BALDUR_GCC_VOTE_REG_52008);
		if (baldur_gcc_52008_mmio_rmw(vote, BALDUR_GCC_OWNER_USBC,
		                                BALDUR_GCC_52008_USBC_MUX_ALL, 0U, nullptr, nullptr)) return false;
		static const uint32_t branches[] = {0x23140U, 0x23144U, 0x23148U, 0x2315CU, 0x18508U};
		for (uint32_t off : branches) {
			if (!waitMask(gcc, off, kClockOff, 0U, 200U, 10U)) {
				baldur_boot_log("BALDUR-DP: I2C5 clock off GCC+%x\n", off);
				return false;
			}
		}
		const unsigned bus = BALDUR_I2C_BUS_5_USBC;
		const uint8_t addr = BALDUR_FSA4480_ADDR_BOTTOM;
		baldur_boot_log("BALDUR-DP: reading FSA4480 I2C5 @%x\n", (unsigned)addr);
		if (baldur_i2c_reg_read8(bus, addr, 4U, &fsaEn) ||
		    baldur_i2c_reg_read8(bus, addr, 5U, &fsaSel)) return false;
		if (st->shared && st->testPattern) {
			const bool usb = (fsaEn & 0x98U) == 0x98U && (fsaSel & 0x18U) == 0x18U;
			baldur_boot_log("BALDUR-DP: FSA saved en=%02x sel=%02x usb=%u\n",
			                fsaEn, fsaSel, (unsigned)usb);
		}
		savedSwitch = true;
		uint8_t en = 0, sel = 0;
		if ((fsaEn & 0x60U) && baldur_i2c_reg_write8(bus, addr, 4U, fsaEn & ~0x60U)) return false;
		IODelay(50);
		if (baldur_fsa4480_set_mode(0U, 1U, reverse)) return false;
		IODelay(100);
		if (baldur_i2c_reg_read8(bus, addr, 4U, &en) || baldur_i2c_reg_read8(bus, addr, 5U, &sel))
			return false;
		baldur_boot_log("BALDUR-DP: FSA4480 en=%02x sel=%02x\n", (unsigned)en, (unsigned)sel);
		return (en & 0xf8U) == 0xf8U && (sel & 0x78U) == (reverse ? 0x78U : 0x18U);
	}

	bool init(bool reverse, bool combo)
	{
		if (!auxClocked()) return false;
		const uintptr_t phy = qmp + BALDUR_QMP8_DP_PHY_OFF;
		const uintptr_t ser = qmp + BALDUR_QMP8_DP_SERDES_OFF;
		const uintptr_t aux = dp + kDpAuxOff;
		const uint32_t ver = rd32(dp, kDpHwVersion);
		baldur_boot_log("BALDUR-DP: AUX hw=%08x reverse=%u\n", ver, (unsigned)reverse);
		if (!ver || ver == 0xffffffffU) return false;
		{
			ScopedUsbPhy phyGuard;
			for (unsigned i = 0; i < 6U; ++i) oldCom[i] = rd32(qmp, kComOffsets[i]);
			oldPd = rd32(phy, BALDUR_QMP_DP_PHY_PD_CTL);
			oldBias = rd32(ser, BALDUR_QMP_SERDES_BIAS_CLKBUF);
			oldMask = rd32(phy, BALDUR_QMP_DP_PHY_AUX_INT_MASK);
			for (unsigned i = 0; i < 10U; ++i) oldAuxCfg[i] = rd32(phy, BALDUR_QMP_DP_PHY_AUX_CFG0 + 4U*i);
			savedPhy = true;
			wr32(qmp, BALDUR_QMP_COM_POWER_DOWN_CTRL, oldCom[2] | 1U);
			wr32(qmp, BALDUR_QMP_COM_RESET_OVRD_CTRL, oldCom[5] | (quad ? 0x3fU : 3U));
			wr32(qmp, BALDUR_QMP_COM_TYPEC_CTRL, (st->shared ? oldCom[4] & ~3U : 0U) | 2U | (reverse ? 1U : 0U));
			/* D/F reserves the other pair for USB. Only the isolated test
			 * selects combo mode. The shared AUX probe preserves its host. */
			// Pin C owns both superspeed pairs (TB323FU Linux 0138/0139).
			// Hold USB3/4 in reset on this route, keeping UTMI and USB2 live.
			wr32(qmp, BALDUR_QMP_COM_PHY_MODE_CTRL, quad ? 2U : oldCom[0] | (combo ? 3U : 2U));
			wr32(qmp, BALDUR_QMP_COM_RESET_OVRD_CTRL, (oldCom[5] & ~3U) | (quad ? 0x3cU : 0U));
			wr32(qmp, BALDUR_QMP_COM_SWI_CTRL, oldCom[3] & ~3U);
			wr32(qmp, BALDUR_QMP_COM_SW_RESET, oldCom[1] & ~1U);

			if (quad) {
				const uint32_t mode = rd32(qmp, BALDUR_QMP_COM_PHY_MODE_CTRL);
				baldur_boot_log("BALDUR-DP: pin C x4 mode=%x->%x ovrd=%x->%x\n", oldCom[0], mode,
				                oldCom[5], rd32(qmp, BALDUR_QMP_COM_RESET_OVRD_CTRL));
				if ((mode & 3U) != 2U) return false;
			}
		}
		oldCtrl = rd32(aux, kDpAuxCtrl);
		oldTimeout = rd32(aux, kDpAuxTimeout);
		oldLimits = rd32(aux, kDpAuxLimits);
		oldPhy = rd32(dp, kDpPhyCtrl);
		oldReset = rd32(dp, kDpSwReset);
		savedController = true;
		wr32(dp, kDpSwReset, oldReset | 1U);
		IOSleep(1);
		if (!auxClocked()) return false;
		wr32(dp, kDpSwReset, oldReset & ~1U);
		wr32(aux, kDpAuxTimeout, 0xffffU);
		wr32(aux, kDpAuxLimits, 0xffffU);
		wr32(aux, kDpAuxCtrl, rd32(aux, kDpAuxCtrl) | 1U);
		/* PHY reset precedes configuration or the AUX settings are lost. */
		wr32(dp, kDpPhyCtrl, 5U);
		IOSleep(1);
		if (!auxClocked()) return false;
		wr32(dp, kDpPhyCtrl, 0U);
		ScopedUsbPhy phyGuard;
		static const uint8_t cfg[] = {0x00,0x13,0xa4,0x00,0x0a,0x26,0x0a,0x03,0xb7,0x03};
		wr32(phy, BALDUR_QMP_DP_PHY_PD_CTL, 0x67U);
		wr32(ser, BALDUR_QMP_SERDES_BIAS_CLKBUF, 0x17U);
		for (unsigned i = 0; i < sizeof(cfg); ++i) {
			const uint32_t reg = BALDUR_QMP_DP_PHY_AUX_CFG0 + 4U*i;
			wr32(phy, reg, cfg[i]);
			if ((rd32(phy, reg) & 0xffU) != cfg[i]) return false;
		}
		wr32(phy, BALDUR_QMP_DP_PHY_AUX_INT_MASK, 0x1fU);
		return (rd32(phy, BALDUR_QMP_DP_PHY_PD_CTL) & 0x7fU) == 0x67U;
	}

	void restore()
	{
		if (savedController && auxClocked()) {
			const uintptr_t aux = dp + kDpAuxOff;
			wr32(aux, kDpAuxTrans, 0U);
			wr32(aux, kDpAuxCtrl, oldCtrl);
			wr32(aux, kDpAuxTimeout, oldTimeout);
			wr32(aux, kDpAuxLimits, oldLimits);
			wr32(dp, kDpPhyCtrl, oldPhy);
			wr32(dp, kDpSwReset, oldReset);
		}
		if (savedPhy && phyAuxLive()) {
			ScopedUsbPhy phyGuard;
			const uintptr_t phy = qmp + BALDUR_QMP8_DP_PHY_OFF;
			wr32(phy, BALDUR_QMP_DP_PHY_PD_CTL, oldPd);
			wr32(phy, BALDUR_QMP_DP_PHY_AUX_INT_MASK, oldMask);
			for (unsigned i = 0; i < 10U; ++i) wr32(phy, BALDUR_QMP_DP_PHY_AUX_CFG0 + 4U*i, oldAuxCfg[i]);
			wr32(qmp + BALDUR_QMP8_DP_SERDES_OFF, BALDUR_QMP_SERDES_BIAS_CLKBUF, oldBias);
			wr32(qmp, BALDUR_QMP_COM_RESET_OVRD_CTRL, oldCom[5] | (quad ? 0x3fU : 3U));
			static const unsigned order[] = {0, 4, 1, 3, 5, 2};
			for (unsigned i : order) wr32(qmp, kComOffsets[i], oldCom[i]);
		}
		if (savedSwitch) {
			const unsigned bus = BALDUR_I2C_BUS_5_USBC;
			const uint8_t addr = BALDUR_FSA4480_ADDR_BOTTOM;
			(void)baldur_i2c_reg_write8(bus, addr, 4U, fsaEn & ~0x60U);
			IODelay(50);
			(void)baldur_i2c_reg_write8(bus, addr, 5U, fsaSel);
			(void)baldur_i2c_reg_write8(bus, addr, 4U, fsaEn);
		}
		if (acquiredCom) wr32(gcc, 0x3906cU, rd32(gcc, 0x3906cU) & ~1U);
		if (acquiredRef) wr32(st->tcsr.va, 0x4cU, rd32(st->tcsr.va, 0x4cU) & ~1U);
		if (acquiredAux) wr32(gcc, 0x39068U, rd32(gcc, 0x39068U) & ~1U);
		if (acquiredGdsc) wr32(gcc, 0x50018U, rd32(gcc, 0x50018U) | 1U);
		if (savedClocks && !(oldAux & 1U) && dispAhbLive()) wr32(cc, kDispCcDptx0AuxCbcr, oldAux);
		if (changedCfg && dispAhbLive()) {
			wr32(cc, kDispCcDptx0AuxRcg + 4U, oldCfg);
			wr32(cc, kDispCcDptx0AuxRcg, rd32(cc, kDispCcDptx0AuxRcg) | 1U);
			(void)waitMask(cc, kDispCcDptx0AuxRcg, 1U, 0U, 500U, 5U);
		}
	}

	/* AHB interrupt status is grouped as status/ack/enable triples. Never
	 * enable interrupts or clear HPD while polling the AUX engine. */
	uint32_t status()
	{
		if (!auxClocked()) return 0U;
		const uint32_t raw = rd32(dp, kDpIntrStat);
		const uint32_t bits = raw & kAuxStatusMask;
		if (bits) wr32(dp, kDpIntrStat, (bits << 1) | (raw & (kAuxStatusMask << 2)));
		// PLL_UNLOCK_DET is not an AUX reply. Acknowledge the latch
		// but continue polling if that was all we saw (board patch 0203).
		return bits & ~kAuxPllUnlock;
	}

	uint32_t transfer(bool i2c, bool read, uint32_t addr, uint8_t *buf, unsigned len, bool allowStandby = false)
	{
		if ((!current() && !allowStandby) || !auxClocked() || !buf || !len || len > 16U ||
		    (!read && !i2c && !st->testPattern))
			return 1U << 31;
		const uintptr_t aux = dp + kDpAuxOff;
		/* VESA DP 1.4a §2.11.1.2 / §2.11.2: distinguish AUX_ACK (0x00),
		 * AUX_NACK (0x10), AUX_DEFER (0x20), I2C_NACK (0x40), I2C_DEFER (0x80),
		 * and retry transient DEFER replies up to 7 times before failing. */
		for (unsigned defer = 0; defer < 8U; ++defer) {
			if ((!current() && !allowStandby) || !auxClocked()) return 1U << 31;
			(void)status();
			/* Only the read flag goes into the header. Native vs I2C is
			 * selected by AUX_TRANS_CTRL, not by the DPCD command nibble. */
			const uint32_t hdr[] = {((addr >> 16) & 15U) | (read ? 0x10U : 0U),
			                        (addr >> 8) & 0xffU, addr & 0xffU, len - 1U};
			for (unsigned i = 0; i < 4U; ++i)
				wr32(aux, kDpAuxData, (hdr[i] << 8) | (i ? 0U : 0x80000000U));
			if (!read) for (unsigned i = 0; i < len; ++i)
				wr32(aux, kDpAuxData, (uint32_t)buf[i] << 8);
			wr32(aux, kDpAuxTrans, 0U);
			wr32(aux, kDpPhyIntClear, 0x1fU);
			wr32(aux, kDpPhyIntClear, 0x9fU);
			wr32(aux, kDpPhyIntClear, 0U);
			wr32(aux, kDpAuxTrans, 0x200U | (i2c ? (read ? 0x500U : 0xd00U) : 0U));
			uint32_t intr = 0;
			/* SM8850 DPTX DP_AUX_TRANS_CTRL bit 9 (GO) does not self-clear
			 * until software writes 0 below; break as soon as any AUX reply
			 * interrupt latches instead of waiting for GO to clear. */
			for (unsigned i = 0; i < 250U && (current() || allowStandby) && auxClocked(); ++i) {
				intr |= status();
				if (intr) break;
				if (i < 20U) IODelay(10);
				else IOSleep(1);
			}
			if (!auxClocked()) return 1U << 31;
			wr32(aux, kDpAuxTrans, 0U);
			intr |= status();
			lastAuxIntr = intr;
			lastAuxStatus = rd32(aux, kDpAuxStatus);
			if (!intr) {
				lastAuxReply = 0xffU;
				return 1U << 31;
			}
			if (intr & kAuxI2cDefer) {
				lastAuxReply = 0x80U; /* I2C_DEFER */
				if (defer < 7U && !allowStandby) { IODelay(400); continue; }
				return intr & ~kAuxDone;
			}
			if (intr & kAuxI2cNack) {
				lastAuxReply = 0x40U; /* I2C_NACK */
				return intr & ~kAuxDone;
			}
			if (intr & kAuxNackDefer) {
				wr32(aux, kDpAuxData, 0x80000001U);
				lastAuxHdr = rd32(aux, kDpAuxData);
				const uint8_t cmd = (uint8_t)((lastAuxHdr >> 8) & 0xf0U);
				if (cmd == 0x20U) {
					lastAuxReply = 0x20U; /* AUX_DEFER */
					if (defer < 7U && !allowStandby) { IODelay(400); continue; }
				} else {
					lastAuxReply = (cmd == 0x40U || cmd == 0x80U) ? cmd : 0x10U; /* AUX_NACK */
				}
				return intr & ~kAuxDone;
			}
			if (intr != kAuxDone) {
				lastAuxReply = 0xfeU;
				return intr & ~kAuxDone;
			}
			lastAuxReply = 0x00U; /* AUX_ACK / I2C_ACK */
			if (read) {
				wr32(aux, kDpAuxData, 0x80000001U);
				lastAuxHdr = rd32(aux, kDpAuxData); /* reply header / FIFO prime slot */
				for (unsigned i = 0; i < len; ++i) {
					const uint32_t word = rd32(aux, kDpAuxData);
					if (((word >> 16) & 0xffU) != i) return 1U << 30;
					buf[i] = (uint8_t)(word >> 8);
				}
			}
			return 0U;
		}
		return 1U << 31;
	}

	bool sink(uint8_t *edid)
	{
		uint8_t dummy = 0;
		(void)transfer(false, true, 0x102U, &dummy, 1U);
		/* Ensure sink is in D0 before reading extended DPCD 0x2200 / DSC / FEC caps. */
		if (!(__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1U)) {
			uint8_t pwr = 0U;
			if (transfer(false, true, 0x600U, &pwr, 1U) == 0U && (pwr & 7U) == 2U) {
				uint8_t d0 = static_cast<uint8_t>((pwr & ~7U) | 1U);
				(void)transfer(false, false, 0x600U, &d0, 1U);
				IOSleep(2);
			}
		}
		uint32_t rc = 0;
		for (unsigned n = 0; n < 8U && current(); ++n) {
			rc = transfer(false, true, 0U, caps, sizeof(caps));
			if (!rc || (rc & (1U << 31))) break;
			IODelay(500);
		}
		if (!current()) return false;
		baldur_boot_log("BALDUR-DP: DPCD rc=%08x aux=%08x rev=%02x rate=%02x lanes=%u\n", rc,
		                rd32(dp + kDpAuxOff, kDpAuxStatus), (unsigned)caps[0], (unsigned)caps[1], caps[2] & 31U);
		if (rc || !caps[0] || caps[0] == 0xffU) return false;
		for (unsigned i = 0; i < 128U; i += 16U) {
			for (unsigned n = 0; n < 4U; ++n) {
				if (!current()) return false;
				uint8_t offset = (uint8_t)i;
				rc = transfer(true, false, 0x50U, &offset, 1U);
				if (!rc && current()) rc = transfer(true, true, 0x50U, edid + i, 16U);
				if (!rc) break;
				IODelay(500);
			}
			if (rc) {
				baldur_boot_log("BALDUR-DP: EDID offset=%u rc=%08x\n", i, rc);
				return false;
			}
		}
		static const uint8_t header[8] = {0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0};
		unsigned sum = 0;
		for (unsigned i = 0; i < 128U; ++i) sum += edid[i];
		const bool headerOK = !memcmp(edid, header, sizeof(header));
		if (!headerOK || (sum & 0xffU)) {
			baldur_boot_log("BALDUR-DP: EDID invalid header_ok=%u checksum=%02x\n",
			                (unsigned)headerOK, sum & 0xffU);
			return false;
		}
		return true;
	}

#include "BaldurDpPhy.inc"
#include "BaldurDpPattern.inc"
#include "BaldurDpFrames.inc"
#include "BaldurDpTrain.inc"
};

#include "BaldurDpModes.inc"

/* RGB888 without DSC. This compares timing bandwidth only. A sufficient
 * rate does not imply source support, trained lanes or a programmed PLL. */
void parseEdidModes(DpState *st)
{
	st->modeCount = parseDpTimings(st->edid, st->edidLen, st->modes, BALDUR_DP_MAX_MODES);
	// Freeze per-attachment indices across DPCD retries and rollback. Only
	// this worker can parse a fresh EDID after the last scan has stopped.
	const uint32_t gen = __atomic_load_n(&st->generation, __ATOMIC_ACQUIRE);
	if (st->desktop && st->modeCount && gen != st->planGeneration) {
		// Keep every established plan in EDID order ahead of timings
		// that only fit a larger link. This preserves both the mode IDs
		// and the preferred timing when nominal refresh rates coincide.
		st->extraCount = st->preferredCount = 0;
		for (unsigned i = 0; i < st->modeCount; ++i) {
			baldurVideo::Mode plan;
			bool wider = false;
			if (!dpPlan::build(st->modes[i], plan, wider)) continue;
			const unsigned pos = wider ? st->extraCount : st->preferredCount++;
			for (unsigned j = st->extraCount; j > pos; --j) st->extra[j] = st->extra[j-1];
			st->extra[pos] = plan;
			++st->extraCount;
		}
		memset(st->starved,0,sizeof(st->starved));
		st->haveStable = st->reconnect = false;
		st->planGeneration = gen;
	}
	const unsigned maxPair = st->alt.mux_mode == 2U ? 4U : 2U;
	const unsigned lanes = st->receiver.lanes < maxPair ? st->receiver.lanes : maxPair;
	const unsigned code = st->receiver.rate;
	const unsigned laneMbps = (code == 6U || code == 10U || code == 20U || code == 30U) ? code * 216U : 0U;
	const unsigned ceiling = lanes * laneMbps;
	const unsigned two = (lanes >= 2U && code >= 20U && laneMbps) ? 8640U : 0U;
	for (unsigned i = 0; i < st->modeCount; ++i) {
		const auto &m = st->modes[i];
		const uint64_t kbps = (uint64_t)m.pclk_khz * 24U;
		baldur_boot_log("BALDUR-DP: mode %ux%u@%u pixelKHz=%u RGB8Mbps=%u budget2=%u budgetRx=%u/%u\n",
		                m.width, m.height, m.refresh_hz, m.pclk_khz, (unsigned)((kbps + 999U)/1000U),
		                (unsigned)(kbps <= two * 1000ULL), (unsigned)(kbps <= ceiling * 1000ULL), ceiling);
	}
}

// Called with the DP lock held and all hardware leases released. The
// retiring desktop and a failed attempt to restore it have the same
// mode index. Only the former is allowed to queue another start.
static void continueModesetLocked(DpState *st, unsigned completed, bool wasOnline, bool mdpReject)
{
	if (!wasOnline && mdpReject) st->starved[completed] = true;
	if (completed == st->wantMode) {
		if (completed == st->shownMode && !wasOnline) return;
		if (!desktopSupported(st, st->shownMode)) return;
		// The old family may never send another swap after a failed
		// request. Re-enumerate once even if the caller already timed out.
		st->reconnect = true;
		st->wantMode = st->shownMode;
		baldur_boot_log("BALDUR-DP: external rollback mode=%u\n", st->shownMode);
	}
	if (!desktopSupported(st, st->wantMode)) return;
	st->videoMode = st->wantMode;
	st->dirty = true;
}

void dpWorkerThread(void *arg, wait_result_t)
{
	auto *st = static_cast<DpState *>(arg);
	// A failed live cut can request one cold start. The worker consumes
	// this once, under the same generation, after releasing all leases.
	unsigned pending = 0, pendingGen = 0;
	for (;;) {
		IOLockLock(st->lock);
		st->running = st->canSwitch = false;
		st->switchRequested = 0;
		IOLockWakeup(st->lock, &st->running, false);
		while (!st->dirty) IOLockSleep(st->lock, &st->dirty, THREAD_UNINT);
		st->dirty = false;
		st->running = true;
		const unsigned profile = st->profile;
		const BaldurDpAltEvent ev = st->alt;
		const bool retry = st->retry;
		AuxProbe probe = {};
		probe.st = st;
		// A timeout can revoke a queued target, including a cold retry.
		if (st->desktop && st->changing && st->videoMode != st->wantMode) {
			st->videoMode = st->wantMode;
			pending = 0;
		}
		const bool changingNow = st->changing;
		probe.modeIndex = st->videoMode;
		probe.halfBlank = st->halfBlank;
		probe.external = st->desktop;
		probe.generation = __atomic_load_n(&st->generation, __ATOMIC_ACQUIRE);
		const bool cancelled = pending == 11U && pendingGen == probe.generation && !st->desktop;
		if (pending && pendingGen == probe.generation && !cancelled) probe.directRequest = pending;
		else if (probe.external && changingNow && probe.video().splitDesktop()) {
			/* Skip 1.0 s checkerboard TPG + 58 us hot-switch race on online 4K60<->4K120 switches. */
			unsigned hotSwitch = 0U;
			if (!PE_parse_boot_argn("tb-dp-hot-switch", &hotSwitch, sizeof(hotSwitch)) || !hotSwitch) {
				probe.directRequest = 11U;
			}
		}
		pending = 0;
		IOLockUnlock(st->lock);
		baldur_boot_log("BALDUR-DP: gen=%u connected=%u irq=%u mux=%u pin=%u reverse=%u\n",
		                probe.generation, (unsigned)ev.connected, (unsigned)ev.hpd_irq,
		                (unsigned)ev.mux_mode, (unsigned)ev.pin_assign, (unsigned)ev.reverse);
		if (!ev.connected || cancelled) continue;
		IOSleep(retry || profile ? 500U : 100U);
		if (!probe.current()) continue;
		uint8_t edid[512] = {};
		const bool held = st->shared && baldur_usb_aux_acquire(&probe.hostRails);
		probe.quad = probe.video().wide();
		const bool pinC = held && probe.hostRails == 0xfU && st->testPattern &&
		                  ev.mux_mode == 2U && ev.pin_assign == 3U;
		const bool allowed = (!st->shared || held) && (!probe.quad || pinC);
		const char *step = allowed ? "clocks" : "USB2";
		bool ok = false, triedSink = false, linkLost = false, reinit = false;
		if (allowed && probe.current() && probe.clocks() && probe.current()) {
			step = "FSA4480";
			if (probe.routeSbu(ev.reverse) && probe.current()) {
				step = "PHY";
				if (probe.init(ev.reverse, !st->shared && st->testPattern && ev.mux_mode == 3U) && probe.current()) {
					step = "DPCD/EDID";
					triedSink = true;
					ok = probe.sink(edid);
				}
			}
		}
		if (ok && probe.current()) {
			const unsigned bytes = probe.readExtensions(edid);
			if (probe.current()) {
				probe.readReceiver();
				probe.probeLttprDiag("pre-train");
			}
			/* Report the base block before training. A disconnect during the
			 * 30 s test must not erase the evidence of a valid AUX read. */
			IOLockLock(st->lock);
			const bool valid = probe.current();
			if (valid) {
				memcpy(st->edid, edid, bytes);
				st->edidLen = bytes;
				st->receiver = probe.receiver;
				st->dualHbr2 = probe.dualHbr2;
				st->quadTps4 = probe.quadTps4;
				parseEdidModes(st);
				// Some monitors never advertise CTA 1080p60. Start only
				// with a timing the attached receiver actually supplied.
				if (probe.external && !st->changing && !st->online &&
				    probe.modeIndex == baldurVideo::FHD && !probe.directRequest) {
					unsigned best = ~0U, cost = ~0U;
					auto consider = [&](unsigned id) {
						if (!desktopSupported(st,id)) return;
						const auto &v = st->plan(id);
						if (v.wide() && !pinC) return;
						for (unsigned i = 0; i < st->modeCount; ++i) {
							if (!v.matches(st->modes[i])) continue;
							const unsigned rank = id == baldurVideo::FHD ? 0U :
							    (v.t.refresh_hz == 60U ? 0U : 4000000U) +
							    (v.wide() ? 2000000U : 0U) + v.t.pclk_khz;
							if (rank < cost) { best = id; cost = rank; }
							break;
						}
					};
					for (unsigned id : baldurVideo::DesktopModes) consider(id);
					for (unsigned i = 0; i < st->preferredCount; ++i) consider(baldurVideo::Count+i);
					if (best == ~0U)
						for (unsigned i = st->preferredCount; i < st->extraCount; ++i)
							consider(baldurVideo::Count+i);
					if (best != ~0U) {
						st->videoMode = best;
						// The initial PHY setup used two lanes. Release it before
						// acquiring both pairs and reading all extended DPCD bytes.
						// The next probe starts wide, so it cannot repeat this branch.
						if (st->plan(best).wide() != probe.quad)
							st->dirty = reinit = true;
						else
							probe.modeIndex = best;
					}
				}
				reportSink(st, "edid-valid");
			}
			const bool requested = !probe.external || (st->desktop &&
			                       (!st->changing || st->wantMode == probe.modeIndex));
			const unsigned count = valid ? st->modeCount : 0U;
			const BaldurDpTiming m = count ? st->modes[0] : BaldurDpTiming{};
			IOLockUnlock(st->lock);
			if (valid)
				baldur_boot_log("BALDUR-DP: EDID valid extensions=%u modes=%u first=%ux%u@%u pclk=%ukHz gen=%u\n",
				                (unsigned)edid[126], count, m.width, m.height, m.refresh_hz,
				                m.pclk_khz, probe.generation);
			if (requested && !reinit && st->testPattern && probe.current()) {
				step = "TPG";
				linkLost = probe.runPattern(ev, profile);
			}
		}
		probe.restore();
		if (held) baldur_usb_aux_release();
		if (reinit) continue;
		if (probe.external && __atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE))
			probe.nextRequest = 0;
		if (probe.external && probe.current() && !probe.nextRequest) {
			// A requested modeset is a complete teardown and re-probe.
			// On failure try the last live mode once. The workloop waits
			// without holding this lock and never participates in training.
			IOLockLock(st->lock);
			// HPD may precede USB power or DDC readiness. The desktop path
			// returns before the diagnostic retry below, so preserve the
			// pending attachment for one delayed probe of this generation.
			if (probe.current() && st->desktop && !st->changing && !st->dirty &&
			    !ok && !probe.directRequest && !__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE)) {
				if (!retry && (triedSink || !held)) {
					st->dirty = st->retry = true;
					reportSink(st, triedSink ? "edid-retry" : "usb-retry");
				} else {
					st->edidLen = st->modeCount = 0U;
					reportSink(st, step);
				}
			} else if (probe.current() && st->desktop && st->changing) {
				continueModesetLocked(st, probe.modeIndex, probe.wasOnline, probe.mdpReject);
			}
			if (probe.current() && !st->dirty) {
				st->desktop = st->changing = false;
				IOLockWakeup(st->lock, &st->changing, false);
			}
			IOLockUnlock(st->lock);
			continue;
		}
		if (!probe.current())
			baldur_boot_log("BALDUR-DP: gen=%u superseded at %s, probe released\n", probe.generation, step);
		else if (probe.nextRequest && !probe.directRequest) {
			IOLockLock(st->lock);
			if (probe.current() && !st->dirty && (probe.nextRequest != 11U || st->desktop) &&
			    !__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE)) {
				pending = probe.nextRequest;
				pendingGen = probe.generation;
				st->dirty = st->retry = true;
				baldur_boot_log("BALDUR-DP: direct retry gen=%u request=%u mode=%u\n",
				                pendingGen, pending, probe.modeIndex);
			} else if (probe.external && probe.current() && !st->dirty) {
				// Standby between the failed handoff and retry admission.
				st->desktop = st->changing = false;
				IOLockWakeup(st->lock, &st->changing, false);
			}
			IOLockUnlock(st->lock);
		} else if (linkLost && !probe.directRequest) {
			/* Restart only after controller, PLL and AUX cleanup. A full
			 * plug gets at most three combinations. A D/F dock must never
			 * borrow the USB lanes, even if its receiver advertises four. */
			IOLockLock(st->lock);
			if (probe.current()) {
				const bool full = !st->shared && ev.mux_mode == 2U && (probe.caps[2] & 31U) >= 4U &&
				                  probe.caps[1] >= 0x14U;
				const bool next = !probe.video().patternOnly() && (full ? profile < 2U : !retry);
				if (next) {
					if (full) ++st->profile;
					st->dirty = st->retry = true;
				}
				reportSink(st, next ? "retraining" : "link-lost");
				baldur_boot_log("BALDUR-DP: training gen=%u profile=%u retry=%u\n",
				                probe.generation, profile, (unsigned)next);
			}
			IOLockUnlock(st->lock);
		} else if (!ok) {
			baldur_boot_log("BALDUR-DP: AUX probe stopped at %s\n", step);
			/* Some HDMI bridges assert HPD before DDC is ready. Retry once
			 * after releasing the PHY. A newer event cancels the retry. */
			IOLockLock(st->lock);
			if (probe.current()) {
				if (st->shared && triedSink && !retry && !probe.video().patternOnly()) {
					st->dirty = st->retry = true;
					reportSink(st, "edid-retry");
				} else {
					st->edidLen = st->modeCount = 0U;
					reportSink(st, step);
				}
			}
			IOLockUnlock(st->lock);
		}
	}
}

} /* namespace */

// Same physical slots as framesPrepare. The descriptor is retained by the
// always-on worker, its privileged presenter client and any live A840 BO.
extern "C" IOMemoryDescriptor *baldur_dp_scanout_memory(void)
{
	auto *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!st || !st->scanout) return nullptr;
	st->scanout->retain();
	return st->scanout;
}

extern "C" unsigned baldur_dp_gpu_acquire(uint64_t seq, uint32_t *slot)
{
	return dpMirror::acquireGpu(seq, slot);
}

extern "C" void baldur_dp_gpu_finish(uint64_t seq, int result)
{
	dpMirror::finishGpu(seq, result);
}

extern "C" bool baldur_dp_mirror_wants_frame(void) { return dpMirror::wants(); }

extern "C" void baldur_dp_mirror_offer(const void *src, uint64_t bytes, uint32_t stride,
                                       uint32_t w, uint32_t h)
{
	dpMirror::offer(src, bytes, stride, w, h);
}

extern "C" void baldur_dp_mirror_blank(void)
{
	if (__atomic_load_n(&dpMirror::m.phase, __ATOMIC_ACQUIRE) != dpMirror::Off)
		__atomic_store_n(&dpMirror::m.stopping, true, __ATOMIC_RELEASE);
}

// Invalidate pending training and flips before changing routes. Only the
// AUX worker touches the hardware. An asleep plug records intent without
// starting the test pattern or publishing a screen that cannot receive frames.
static void refreshConnectorLocked(DpState *st, const BaldurDpAltEvent *ev)
{
	const bool asleep = __atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) != 0;
	const bool autoProbe = st->followHotplug || !st->testPattern;
	st->profile = 0;
	st->videoMode = baldurVideo::FHD;
	st->halfBlank = false;
	st->resumeOnWake = ev->connected && autoProbe && asleep;
	st->desktop = st->followHotplug && ev->connected && !asleep;
	st->online = st->changing = false;
	IOLockWakeup(st->lock, &st->changing, false);
	IOLockWakeup(st->lock, &st->queued, false);
	st->canSwitch = false;
	st->switchRequested = 0;
	st->serviceIrqs = ev->hpd_irq ? 1U : 0U;
	st->alt = *ev;
	st->edidLen = st->modeCount = 0U;
	__atomic_add_fetch(&st->generation, 1U, __ATOMIC_RELEASE);
	st->retry = false;
	reportSink(st, asleep && ev->connected ? "display-asleep" :
	               ev->connected ? (autoProbe ? "probing" : "dp-stopped") :
	               (ev->pin_assign ? "hpd-low" : "disconnected"));
	st->dirty = ev->connected && autoProbe && !asleep;
	IOLockWakeup(st->lock, &st->dirty, false);
}

// Some direct displays keep HPD high across standby. Wait for a real wake
// edge in that case. A physical unplug or an explicit dp-stop cancels it.
// Also quiesce non-hotplug TPG/scanout/mirror/AUX sessions before MDSS sleep.
extern "C" void baldur_dp_display_power(void)
{
	auto *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!st) return;
	IOLockLock(st->lock);
	const bool asleep = __atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) != 0;
	const bool autoProbe = st->followHotplug || !st->testPattern;
	if (st->alt.connected && autoProbe && st->resumeOnWake != asleep) {
		const auto ev = st->alt;
		refreshConnectorLocked(st, &ev);
	} else if (asleep && (st->running || st->dirty || st->desktop ||
	                      st->online || st->changing || st->canSwitch)) {
		const auto ev = st->alt;
		refreshConnectorLocked(st, &ev);
	}
	if (asleep && st->running) {
		AbsoluteTime deadline;
		clock_interval_to_deadline(50U, kMillisecondScale, &deadline);
		while (st->running) {
			const int w = IOLockSleepDeadline(st->lock, &st->running, deadline, THREAD_UNINT);
			if (w == THREAD_TIMED_OUT) break;
		}
		if (st->running) {
			baldur_boot_log("BALDUR-DP: standby quiesce timed out (50ms) with worker still active\n");
		}
	}
	IOLockUnlock(st->lock);
}

extern "C" void baldur_dp_usb_host_ready(void)
{
	auto *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!st || !st->shared) return;
	IOLockLock(st->lock);
	if (st->alt.connected && !st->running && !st->dirty && !st->online && !st->edidLen) {
		st->followHotplug = st->testPattern && st->scanout;
		const auto ev = st->alt;
		refreshConnectorLocked(st, &ev);
	}
	IOLockUnlock(st->lock);
}

extern "C" void
baldur_dp_notify_altmode(const BaldurDpAltEvent *ev)
{
	auto *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!st || !ev) return;
	IOLockLock(st->lock);
	const bool changed = ev->connected != st->alt.connected || ev->reverse != st->alt.reverse ||
	                     ev->mux_mode != st->alt.mux_mode || ev->pin_assign != st->alt.pin_assign;
	/* HPD_IRQ is a short service pulse, not a removal. The active worker
	 * owns AUX and samples DPCD status. Never reset the PHY on its behalf.
	 * In EDID-only mode a bridge can notify a downstream display change
	 * without an HPD low. Refresh the EDID, keeping the same route ID. */
	if (!changed && ev->connected && ev->hpd_irq) {
		++st->serviceIrqs;
		if (!st->testPattern) {
			st->retry = false;
			st->dirty = true;
			IOLockWakeup(st->lock, &st->dirty, false);
		}
	} else if (changed) {
		st->followHotplug = ev->connected && st->shared && st->testPattern && st->scanout;
		refreshConnectorLocked(st, ev);
	}
	IOLockUnlock(st->lock);
}

/* One explicit replay of the isolated pattern. Never queue behind
 * a live stream or upgrade the normal USB/AUX mode to transmitter. */
extern "C" bool baldur_dp_repeat_pattern(unsigned action)
{
	auto *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!st || !st->testPattern) return false;
	IOLockLock(st->lock);
	if (action == 12U) {
		const bool was = st->desktop || st->followHotplug;
		if (was) {
			// An unconsumed hotplug cannot turn into a diagnostic pattern.
			st->dirty = st->online = st->canSwitch = false;
			st->switchRequested = 0;
			__atomic_add_fetch(&st->generation, 1U, __ATOMIC_RELEASE);
		}
		st->followHotplug = st->resumeOnWake = false;
		st->desktop = st->changing = false;
		IOLockWakeup(st->lock, &st->changing, false);
		IOLockWakeup(st->lock, &st->queued, false);
		IOLockUnlock(st->lock);
		return was;
	}
	// A different timing always starts a fresh probe after full teardown.
	// Actions 4..9 map to Fast .. UHD120Cta. Only switch the PHY on
	// explicit request with a current matching pin assignment.
	const unsigned mode = action == 11U ? unsigned(baldurVideo::FHD) :
	                      action == 10U ? unsigned(baldurVideo::UHD120) :
	                      action >= 4U ? action - 3U : unsigned(baldurVideo::FHD);
	const bool pinC = st->shared && st->alt.mux_mode == 2U && st->alt.pin_assign == 3U;
	const bool idle = !st->running && (action == 1U || (action == 11U && st->shared && st->scanout) ||
	                  (action >= 4U && action <= 10U && mode < baldurVideo::Count &&
	                  (!baldurVideo::modes[mode].wide() || pinC)));
	const bool change = (action == 2U || action == 3U) && st->running && st->canSwitch && !st->switchRequested;
	const bool ok = st->alt.connected && !st->dirty && (idle || change) &&
	                !__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE);
	if (ok) {
		st->followHotplug = action == 11U;
		st->resumeOnWake = false;
	}
	if (ok && change) {
		st->switchRequested = action;
	} else if (ok) {
		st->videoMode = mode;
		st->desktop = action == 11U;
		st->halfBlank = action == 10U;
		st->profile = st->serviceIrqs = 0U;
		st->retry = false;
		st->dirty = true;
		IOLockWakeup(st->lock, &st->dirty, false);
	}
	IOLockUnlock(st->lock);
	return ok;
}

extern "C" void
baldur_dp_start(bool shared_usb2)
{
	if (__atomic_exchange_n(&gDpStarted, 1U, __ATOMIC_ACQ_REL)) return;
	auto *st = static_cast<DpState *>(IOMallocZeroData(sizeof(DpState)));
	if (!st) {
		baldur_boot_log("BALDUR-DP: AUX worker allocation failed\n");
		return;
	}
	uint32_t tpg = 0U, sleepD3 = 0U;
	st->shared = shared_usb2;
	st->testPattern = PE_parse_boot_argn("tb-tpg", &tpg, sizeof(tpg)) &&
	                  tpg == (st->shared ? 2U : 1U);
	st->sleepD3 = PE_parse_boot_argn("dp-sleep-d3", &sleepD3, sizeof(sleepD3)) && sleepD3 == 1U;
	st->lock = IOLockAlloc();
	thread_t th = nullptr;
	if (st->lock && kernel_thread_start(dpWorkerThread, st, &th) == KERN_SUCCESS) {
		unsigned overlay = 0;
		if (st->testPattern && PE_parse_boot_argn("dpu-overlay", &overlay, sizeof(overlay)) &&
		    (overlay == 1U || overlay >= 4U))
			st->scanout = IOMemoryDescriptor::withPhysicalAddress(BALDUR_DPU_OVERLAY_FIRST,
			                  2U * BALDUR_DPU_OVERLAY_SLOT_BYTES, kIODirectionInOut);
		if (st->shared && st->scanout) {
			st->desktopSlots = mapDesktopSlots();
			if (st->desktopSlots)
				st->flush.call = thread_call_allocate_with_priority(flushWorker, &st->flush, THREAD_CALL_PRIORITY_USER);
			baldur_boot_log("BALDUR-DP: large desktop slots mapped=%u\n", unsigned(st->desktopSlots != nullptr));
		}
		reportSink(st, "disconnected");
		__atomic_store_n(&gDp, st, __ATOMIC_RELEASE);
		thread_deallocate(th);
		baldur_boot_log("BALDUR-DP: AUX worker ready dp=2 tb-tpg=%u shared=%u sleep-d3=%u, waiting for port0 HPD\n",
		                st->testPattern ? tpg : 0U, (unsigned)st->shared, (unsigned)st->sleepD3);
		return;
	}
	if (st->lock) IOLockFree(st->lock);
	IOFreeData(st, sizeof(DpState));
	baldur_boot_log("BALDUR-DP: AUX worker unavailable\n");
}

extern "C" unsigned baldur_dp_get_edid(uint8_t *out, unsigned max_bytes)
{
	auto *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!st || !out) return 0U;
	IOLockLock(st->lock);
	const unsigned n = st->edidLen < max_bytes ? st->edidLen : max_bytes;
	memcpy(out, st->edid, n);
	IOLockUnlock(st->lock);
	return n;
}

extern "C" unsigned baldur_dp_get_modes(BaldurDpTiming *out, unsigned max_modes)
{
	auto *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!st || !out) return 0U;
	IOLockLock(st->lock);
	const unsigned n = st->modeCount < max_modes ? st->modeCount : max_modes;
	memcpy(out, st->modes, n * sizeof(BaldurDpTiming));
	IOLockUnlock(st->lock);
	return n;
}

// One lock for EDID, filtered mode IDs and the actual trained mode. A
// detached/reconnected monitor cannot inherit another sink's timings.
extern "C" unsigned baldur_dp_desktop_snapshot(BaldurDpTiming *modes, unsigned *active,
                                               uint8_t *edid, unsigned *bytes)
{
	auto *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!st) return 0;
	IOLockLock(st->lock);
	unsigned count = 0;
	if (st->desktop && st->online && st->alt.connected && st->edidLen >= 128U && st->edidLen <= 512U) {
		*active = baldurVideo::DesktopCount;
		auto add = [&](unsigned id) {
			if (!desktopSupported(st,id)) return;
			const auto &v = st->plan(id);
			for (unsigned i = 0; i < st->modeCount; ++i) {
				const auto &t = st->modes[i];
				if (!v.matches(t)) continue;
				// Keep one slot per nominal resolution/rate. Prefer the
				// actual trained timing without reordering any other slot.
				unsigned k = 0;
				while (k < count && (modes[k].width != t.width || modes[k].height != t.height ||
				       modes[k].refresh_hz != t.refresh_hz)) ++k;
				if (k == count) {
					if (count == baldurVideo::DesktopCount) return;
					++count;
				} else if (id != st->shownMode) return;
				if (id == st->shownMode) *active = k;
				modes[k] = t;
				return;
			}
		};
		for (unsigned id : baldurVideo::DesktopModes) add(id);
		for (unsigned i = 0; i < st->extraCount; ++i) add(baldurVideo::Count+i);
		if (*active >= count) count = 0;
		if (count) {
			st->publishedGeneration = __atomic_load_n(&st->generation, __ATOMIC_ACQUIRE);
			st->published = true;
		}
		*bytes = st->edidLen;
		memcpy(edid, st->edid, *bytes);
	}
	IOLockUnlock(st->lock);
	return count;
}

extern "C" bool baldur_dp_get_active_mode(BaldurDpTiming *mode)
{
	auto *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!st) return false;
	IOLockLock(st->lock);
	const bool live = st->desktop && st->online && st->alt.connected;
	if (live && mode) *mode = st->plan(st->shownMode).t;
	IOLockUnlock(st->lock);
	return live;
}

// A settings-initiated retrain temporarily has no scanout. Keep its
// existing IOMFB connected while reverting a timed-out change. Physical
// removal cancels changing under this same lock.
extern "C" bool baldur_dp_is_ready(void)
{
	auto *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!st) return false;
	IOLockLock(st->lock);
	// tbExtHotplug is the sole consumer. A full detach discards the old
	// mode IDs and pending requests before publishing a fresh snapshot.
	// A short disconnect can be hidden by coalesced worker events. Even
	// an identical new sink has to retire the old family queue once.
	const bool plugged = (!st->published || st->currentDesktop()) && !st->reconnect &&
	                     st->desktop && st->alt.connected && (st->online || st->changing);
	if (!plugged) st->published = false;
	// A timed-out caller no longer blocks the hotplug timer. Keep it
	// detached until the worker has a complete snapshot to republish.
	if (!st->changing) st->reconnect = false;
	IOLockUnlock(st->lock);
	return plugged;
}

extern "C" bool baldur_dp_set_mode(const BaldurDpTiming *mode, bool enable_tpg)
{
	auto *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!st || !mode || enable_tpg) return false;
	unsigned index = ~0U;
	for (unsigned i : baldurVideo::DesktopModes)
		if (baldurVideo::modes[i].matches(*mode)) index = i;
	IOLockLock(st->lock);
	for (unsigned i = 0; i < st->extraCount; ++i)
		if (st->extra[i].matches(*mode)) index = baldurVideo::Count+i;
	if (index == ~0U) { IOLockUnlock(st->lock); return false; }
	bool listed = false;
	for (unsigned i = 0; i < st->modeCount; ++i)
		if (st->plan(index).matches(st->modes[i])) listed = true;
	if (!listed || !desktopSupported(st,index) || !st->currentDesktop() ||
	    !st->desktop || !st->online || st->changing || st->reconnect) {
		IOLockUnlock(st->lock);
		return false;
	}
	const uint32_t gen = __atomic_load_n(&st->generation, __ATOMIC_ACQUIRE);
	unsigned request = st->changeID;
	auto ours = [&]() {
		return request == st->changeID && gen == __atomic_load_n(&st->generation, __ATOMIC_ACQUIRE);
	};
	if (index != st->shownMode) {
		request = ++st->changeID;
		st->wantMode = index;
		st->changing = true;
		IOLockWakeup(st->lock, &st->queued, false);
		uint64_t dl = 0;
		clock_interval_to_deadline(st->plan(index).splitDesktop() ? 8500U : 5000U, NSEC_PER_MSEC, &dl);
		while (ours() && st->changing) {
			if (IOLockSleepDeadline(st->lock, &st->changing, dl, THREAD_UNINT) == THREAD_TIMED_OUT) {
				if (ours() && st->changing) {
					st->reconnect = true;
					st->wantMode = st->shownMode;
					baldur_boot_log("BALDUR-DP: mode timeout gen=%u requested=%u restore=%u\n",
					                gen, index, st->shownMode);
				}
				break;
			}
		}
	}
	const bool done = ours() && st->desktop && st->online && !st->changing && st->shownMode == index;
	IOLockUnlock(st->lock);
	return done;
}

// Runtime A/B only. This policy changes no sink or panel registers.
// R159 (A4): Default externalPacing=1 (150 us short fence retries for >=100 Hz).
static unsigned externalPacing = 1U;
extern "C" bool baldur_dp_set_external_pacing(unsigned mode)
{
	if (mode > 1U) return false;
	__atomic_store_n(&externalPacing, mode, __ATOMIC_RELEASE);
	return true;
}

extern "C" bool baldur_dp_external_pacing(void)
{
	return __atomic_load_n(&externalPacing, __ATOMIC_ACQUIRE) != 0;
}

extern "C" bool baldur_dp_set_external_flush(unsigned mode)
{
	auto *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	// 0 serial, 1 share maintenance, 2 physical ranges, 3 share copy,
	// 4 share maintenance and then copy (never overlap the two phases).
	if (!st || mode > 4U || ((mode == 1U || mode >= 3U) && !st->flush.call)) return false;
	__atomic_store_n(&st->flush.mode, mode, __ATOMIC_RELEASE);
	return true;
}

// The display owns the sorted page set until the complete source has been
// maintained. No pin, allocation, mapping or asynchronous helper here.
// Return 0 for the existing policies, -1 for full virtual fallback, or the
// number of physical ranges synchronously cleaned AND invalidated.
extern "C" int baldur_dp_flush_pinned(const uint32_t *pages, unsigned count, unsigned bytes)
{
	auto *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!st || __atomic_load_n(&st->flush.mode, __ATOMIC_ACQUIRE) != 2U) return 0;
	if (!pages || !count || count > 16384 || (count << 12) != bytes ||
	    !ml_get_interrupts_enabled() || ml_at_interrupt_context() || get_preemption_level()) return -1;

	// tbExtReadPages rounds each physical segment outwards. Equality of
	// the page span and the exact byte count rules out any partial page.
	// Check all ranges before issuing even one maintenance operation.
	constexpr unsigned maxPages = 64; // bound each request to 256 KiB
	unsigned ranges = 0, run = 0;
	for (unsigned i = 0; i < count; ++i) {
		const uint32_t page = pages[i];
		const ppnum_t vmPage = static_cast<ppnum_t>((uint64_t(page) << 12) >> PAGE_SHIFT);
		if (!page || (i && page <= pages[i-1]) || !pmap_valid_page(vmPage) ||
		    pmap_cache_attributes(vmPage) != VM_WIMG_DEFAULT) return -1;
		if (!i || page != pages[i-1] + 1U || run == maxPages) {
			if (++ranges > count/2) return -1;
			run = 0;
		}
		++run;
	}
	for (unsigned i = 0; i < count;) {
		unsigned n = 1;
		while (n < maxPages && i+n < count && pages[i+n] == pages[i]+n) ++n;
		flush_dcache64(addr64_t(pages[i]) << 12, n << 12, true);
		i += n;
	}
	return int(ranges);
}

// Like Caihong's PadA750CacheRanges worker, join before exposing the result.
// A null destination means clean AND invalidate. Only a separate second
// invocation may read the source, after maintenance of the entire surface.
static bool shareDesktopRange(DesktopFlush &job, const void *src, uint8_t *dst, unsigned bytes,
                              unsigned *helperBytes, bool *canceled, bool cleanOnly = false)
{
	const addr64_t address = reinterpret_cast<addr64_t>(src);
	if (!job.call || !src || !helperBytes || !canceled || (address & 4095U) ||
	    (dst && ((uintptr_t(dst) & 4095U) || uintptr_t(dst) > UINTPTR_MAX - bytes)) ||
	    bytes < (16U << 20) || bytes > (64U << 20) || address > UINTPTR_MAX - bytes ||
	    !ml_get_interrupts_enabled() || ml_at_interrupt_context() || get_preemption_level() ||
	    __atomic_exchange_n(&job.busy, true, __ATOMIC_ACQUIRE)) return false;

	job.address = address;
	job.destination = dst;
	job.cleanOnly = cleanOnly;
	job.bytes = bytes;
	job.next = job.assisted = 0;
	__asm__ volatile("dsb sy" ::: "memory");
	thread_call_enter(job.call);
	desktopBlocks(job);
	// All blocks have been claimed. Cancel a still-queued helper or wait
	// for its last claim before returning the source mapping to the caller.
	*canceled = thread_call_cancel_wait(job.call);
	*helperBytes = __atomic_load_n(&job.assisted, __ATOMIC_ACQUIRE);
	job.address = 0;
	job.destination = nullptr;
	job.cleanOnly = false;
	__atomic_store_n(&job.busy, false, __ATOMIC_RELEASE);
	return true;
}

extern "C" bool baldur_dp_external_flush(const void *src, unsigned bytes, unsigned *helperBytes, bool *canceled)
{
	auto *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!st) return false;
	const unsigned mode = __atomic_load_n(&st->flush.mode, __ATOMIC_ACQUIRE);
	return (mode == 1U || mode == 4U) &&
	       shareDesktopRange(st->flush, src, nullptr, bytes, helperBytes, canceled, false);
}

extern "C" bool baldur_dp_external_clean_zc(const void *src, unsigned bytes, bool cleanOnly,
                                            unsigned *helperBytes, bool *canceled)
{
	auto *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!st) return false;
	return shareDesktopRange(st->flush, src, nullptr, bytes, helperBytes, canceled, cleanOnly);
}

extern "C" bool baldur_dp_external_slot_ready(void)
{
	auto *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!st) return false;
	IOLockLock(st->lock);
	const bool ready = st->currentDesktop() && !st->reconnect &&
	                   st->desktop && st->online && !st->changing &&
	                   !st->writing && !st->queued && st->pendingZcMem == nullptr;
	IOLockUnlock(st->lock);
	return ready;
}

// Only the submitting thread owns these counters, under the writing lease.
// The normal submitDesktop barrier and generation check still precede publish.
static void copyDesktop(DesktopFlush &job, uint8_t *dst, const void *src, unsigned bytes)
{
	const unsigned mode = __atomic_load_n(&job.mode, __ATOMIC_ACQUIRE);
	if (mode != job.copyMode) {
		job.copyMode = mode;
		job.copies = job.sharedCopies = job.canceledCopies = job.helperKiB = 0;
	}
	unsigned helper = 0;
	bool canceled = false;
	if (mode < 3U || !shareDesktopRange(job, src, dst, bytes, &helper, &canceled)) {
		memcpy(dst, src, bytes);
		return;
	}
	if (helper && helper < bytes) ++job.sharedCopies;
	if (canceled) ++job.canceledCopies;
	job.helperKiB += helper >> 10;
	if (++job.copies == 120U) {
		baldur_boot_log("BALDUR-DP: copy mode=%u jobs=120 shared=%u canceled=%u helper_avg_kib=%u\n",
		                mode, job.sharedCopies, job.canceledCopies, job.helperKiB / 120U);
		job.copies = job.sharedCopies = job.canceledCopies = job.helperKiB = 0;
	}
}

// The source is WindowServer's *external* surface, never the panel. Pin
// the inactive slot until the copy completes, including across an unplug.
static bool submitDesktop(const void *src, uint64_t bytes, uint32_t stride, uint32_t width, uint32_t height,
                          const uint32_t *crop, const uint32_t *rect,
                          int (*blit)(volatile void *, uint64_t, uint64_t, uint32_t, uint32_t, void *) = nullptr,
                          void *ctx = nullptr)
{
	auto *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!st || !width || !height || width > 3840 || height > 2160) return false;
	if (blit) {
		if (src || crop || rect) return false;
	} else if (crop) {
		if (!src || !rect || !crop[2] || !crop[3] || !rect[2] || !rect[3] ||
		    ((uintptr_t(src) | stride) & 3U) || uint64_t(crop[0]) + crop[2] > 16384U ||
		    uint64_t(crop[1]) + crop[3] > 16384U || uint64_t(rect[0]) + rect[2] > width ||
		    uint64_t(rect[1]) + rect[3] > height || (crop[0] + crop[2])*4U > stride ||
		    uint64_t(crop[1]+crop[3])*stride > bytes) return false;
	} else if (src && (stride < 4U*width || bytes < uint64_t(height-1U)*stride + 4U*width)) return false;
	IOLockLock(st->lock);
	const auto &v = st->plan(st->shownMode);
	if (!st->currentDesktop() || st->reconnect ||
	    !st->desktop || !st->online || st->changing || st->writing || st->queued ||
	    !st->deskBase || st->backSlot > 1U || !v.valid(v.slotBytes()) ||
	    v.t.width != width || v.t.height != height || v.pitch() != width * 4U) {
		IOLockUnlock(st->lock);
		return false;
	}
	st->writing = true;
	auto *dst = reinterpret_cast<uint8_t *>(st->deskBase + st->backSlot * v.slotBytes());
	IOLockUnlock(st->lock);
	auto fillBlack = [](void *target, unsigned pixels) {
		auto *p = static_cast<uint8_t *>(target);
		const uint32_t px = 0xff000000U;
		if ((reinterpret_cast<uintptr_t>(p) & 7U) && pixels) {
			memcpy(p, &px, 4U);
			p += 4U;
			--pixels;
		}
		const uint64_t pair = 0xff000000ff000000ULL;
		for (; pixels >= 2U; pixels -= 2U, p += 8U) memcpy(p, &pair, 8U);
		if (pixels) memcpy(p, &px, 4U);
	};
	bool copied = true;
	if (blit) copied = blit(dst, uint64_t(width) * height * 4U, width * 4U, width, height, ctx) != 0;
	else if (!src) fillBlack(dst, width * height);
	else if (crop) {
		// IOSurface origin and both rectangles are in pixels. Fill only
		// the margins; a scaled compositor surface can be much smaller
		// than the link timing. Do not touch the panel's mirror buffers.
		const unsigned left = rect[0], top = rect[1], w = rect[2], h = rect[3];
		const unsigned pitch = width * 4U;
		const uint64_t step = (uint64_t(crop[2]) << 32) / w;
		if (top) fillBlack(dst, top * width);
		for (unsigned y = 0; y < h; ++y) {
			const unsigned sy = crop[1] + ((2U*y+1U) * crop[3]) / (2U*h);
			const auto *in = reinterpret_cast<const uint32_t *>(static_cast<const uint8_t *>(src) + uint64_t(sy)*stride) + crop[0];
			auto *out = reinterpret_cast<uint32_t *>(dst + (y+top)*pitch);
			if (left) fillBlack(out, left);
			if (w == crop[2]) memcpy(out+left, in, 4U*w);
			else {
				uint64_t sx = step >> 1;
				unsigned x = 0U;
				if (((uintptr_t)(out + left) & 7U) && w > 0U) {
					out[left] = in[sx >> 32];
					sx += step;
					x = 1U;
				}
				for (; x + 1U < w; x += 2U) {
					const uint32_t p0 = in[sx >> 32];
					sx += step;
					const uint32_t p1 = in[sx >> 32];
					sx += step;
					const uint64_t pair = (uint64_t)p0 | ((uint64_t)p1 << 32);
					memcpy(out + left + x, &pair, sizeof(pair));
				}
				if (x < w) out[left + x] = in[sx >> 32];
			}
			if (left+w < width) fillBlack(out + left + w, width - left - w);
		}
		if (top+h < height) fillBlack(dst + (top+h)*pitch, (height - top - h) * width);
	} else if (stride == width*4U) copyDesktop(st->flush, dst, src, width*height*4U);
	else for (unsigned y = 0; y < height; ++y)
		memcpy(dst + y * width * 4U, static_cast<const uint8_t *>(src) + uint64_t(y)*stride, width * 4U);
	__asm__ volatile("dsb sy" ::: "memory");
	IOLockLock(st->lock);
	st->writing = false;
	const bool publish = copied && st->currentDesktop() && !st->reconnect &&
	                     st->desktop && st->online && !st->changing;
	if (publish) {
		st->queuedSeq = ++st->nextFrameSeq;
	}
	st->queued = publish;
	IOLockWakeup(st->lock, &st->queued, false);
	IOLockUnlock(st->lock);
	return publish;
}

extern "C" bool baldur_dp_external_present(const void *src, uint64_t bytes, uint32_t stride,
                                           uint32_t width, uint32_t height)
{
	return submitDesktop(src,bytes,stride,width,height,nullptr,nullptr);
}

extern "C" bool baldur_dp_external_scale(const void *src, uint64_t bytes, uint32_t stride,
                                         uint32_t width, uint32_t height, const uint32_t *crop, const uint32_t *rect)
{
	return crop && rect && submitDesktop(src,bytes,stride,width,height,crop,rect);
}

extern "C" bool baldur_dp_external_blit(uint32_t width, uint32_t height,
                                        int (*blit)(volatile void *, uint64_t, uint64_t, uint32_t, uint32_t, void *),
                                        void *ctx)
{
	return blit && submitDesktop(nullptr,0,0,width,height,nullptr,nullptr,blit,ctx);
}

// Phase 2A external DP zero-copy scanout via Apps-SMMU SID 0x0800 high CB.
// Retains and prepares the source IOSurface descriptor until the next frame
// latches (or INTF0 stops in baldur_dpu_dp_end). Returns false on any
// ineligible surface/state so the caller falls back cleanly to static copy.
extern "C" bool baldur_dp_external_present_zc(void *memDesc, uint64_t base, uint64_t bytes,
                                              uint32_t stride, uint32_t width, uint32_t height)
{
	if (!baldur_dpu_ext_smmu_zc_ready() || !memDesc || !bytes || !width || !height ||
	    width > 3840U || height > 2160U || (base & 4095ULL) != 0ULL ||
	    (stride & 3U) != 0U || stride < width * 4U || stride > 65536U ||
	    bytes < uint64_t(height - 1U) * stride + 4ULL * width) {
		return false;
	}
	const uint64_t alignedBytes = (bytes + 4095ULL) & ~4095ULL;
	if (alignedBytes == 0ULL || alignedBytes > BALDUR_DPU_SLOT_BYTES) {
		return false;
	}
	const uint32_t nPages = uint32_t(alignedBytes >> 12);
	if (nPages == 0U || nPages > BALDUR_DPU_SLOT_PAGES) {
		return false;
	}
	auto *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!st) return false;
	auto *mem = reinterpret_cast<IOMemoryDescriptor *>(memDesc);
	if (base > mem->getLength() || alignedBytes > mem->getLength() - base) {
		return false;
	}

	IOLockLock(st->lock);
	const auto &v = st->plan(st->shownMode);
	if (!st->currentDesktop() || st->reconnect ||
	    !st->desktop || !st->online || st->changing || st->writing || st->queued ||
	    st->pendingZcMem != nullptr || !v.valid(v.slotBytes()) ||
	    v.t.width != width || v.t.height != height || v.pitch() != width * 4U) {
		IOLockUnlock(st->lock);
		return false;
	}
	st->writing = true;
	IOLockUnlock(st->lock);

	mem->retain();
	bool prepared = (mem->prepare(kIODirectionOut) == kIOReturnSuccess);
	bool mapped = false;
	uint32_t iova = 0U;
	int zcSlot = -1;

	if (prepared) {
		if (!st->zcPages) {
			st->zcPages = static_cast<uint64_t *>(
			    IOMallocZeroData((size_t)BALDUR_DPU_SLOT_PAGES * sizeof(uint64_t)));
		}
		if (st->zcPages) {
			uint32_t idx = 0U;
			uint64_t off = base;
			const uint64_t end = base + alignedBytes;
			bool pagesOk = true;
			while (off < end && idx < nPages) {
				IOByteCount segLen = 0;
				const addr64_t pa = mem->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone);
				if (!pa || (pa & 4095ULL) != 0ULL || segLen < 4096U) {
					pagesOk = false;
					break;
				}
				const uint64_t rem = end - off;
				uint64_t take = (uint64_t)segLen < rem ? (uint64_t)segLen : rem;
				take &= ~4095ULL;
				if (!take || pa >= (1ULL << 40) || take > (1ULL << 40) - pa) {
					pagesOk = false;
					break;
				}
				for (uint64_t p = 0ULL; p < take && idx < nPages; p += 4096ULL) {
					st->zcPages[idx++] = pa + p;
				}
				off += take;
			}
			if (pagesOk && idx == nPages) {
				mapped = baldur_dpu_ext_zc_map(reinterpret_cast<uint64_t>(mem), base,
				                               st->zcPages, nPages, &iova, &zcSlot);
			}
		}
	}

	IOLockLock(st->lock);
	st->writing = false;
	const bool publish = mapped && st->currentDesktop() && !st->reconnect &&
	                     st->desktop && st->online && !st->changing;
	if (publish) {
		st->pendingZc = true;
		st->pendingZcIova = iova;
		st->pendingZcStride = stride;
		st->pendingZcSlot = zcSlot;
		st->pendingZcMem = mem;
		st->queuedSeq = ++st->nextFrameSeq;
		st->queued = true;
	}
	IOLockWakeup(st->lock, &st->queued, false);
	IOLockUnlock(st->lock);

	if (!publish) {
		if (mapped) baldur_dpu_ext_zc_cancel();
		if (prepared) mem->complete(kIODirectionOut);
		mem->release();
		return false;
	}
	return true;
}

extern "C" uint64_t baldur_dp_external_submit_seq(void)
{
	auto *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!st) return 0ULL;
	IOLockLock(st->lock);
	const uint64_t seq = st->nextFrameSeq;
	IOLockUnlock(st->lock);
	return seq;
}

extern "C" uint64_t baldur_dp_external_latched_seq(void)
{
	auto *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	return st ? __atomic_load_n(&st->latchedSeq, __ATOMIC_ACQUIRE) : 0ULL;
}
