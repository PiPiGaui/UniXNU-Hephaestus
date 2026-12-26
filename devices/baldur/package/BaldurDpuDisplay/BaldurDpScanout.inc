// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB323FU isolated DP0 scanout. One mixer for narrow-bus timings, two for wide-bus timings.
// Kaanapali routing and timing based on UniXNU-iceland ed9dc17
// package/IcelandDpuDirect.cpp (dpoComputeTiming, dpoStart, dpoOff) and
// Linux msm/dpu1 dpu_hw_{ctl,intf,sspp_v13,lm,merge3d}.c and
// dpu_encoder_phys_vid.c. Included by BaldurDpu13.cpp.
//
// Only the serialized DP probe can enter this code. It owns the HPD generation,
// PIXEL0 and MDSS clocks through rollback. It has already filled both slots.
// Nothing below votes clocks outside DMA2/3, switches the SMMU, enables an IRQ,
// changes the DSI path, or publishes an external framebuffer.
#include "../BaldurUsbDp/BaldurDpVideo.h"
#include "../BaldurUsbDp/BaldurDpDsc.h"
namespace {
namespace dpTrial {
// Monotonic across hotplug. Count only successfully checked hardware latches,
// never clock ticks or queued frames. Includes diagnostic DP scanout.
static uint64_t confirmed, underAtLatch;

constexpr uint32_t dma = BALDUR_DPU_DMA0 + 2U * BALDUR_DPU_DMA_STEP;
constexpr uint32_t rec = dma + BALDUR_DPU_DMA_REC0;
constexpr uint32_t lm = BALDUR_DPU_LM0 + 4U * BALDUR_DPU_LM_STEP;
constexpr uint32_t dmaRight = dma + BALDUR_DPU_DMA_STEP;
constexpr uint32_t recRight = dmaRight + BALDUR_DPU_DMA_REC0;
constexpr uint32_t lmRight = lm + BALDUR_DPU_LM_STEP;
// Kaanapali LM4/5 feed PP4/5, the fixed input pair for MERGE_3D_2.
// One DP encoder binds PP4. There is no second timing engine or DP stream.
constexpr uint32_t merge = 0x166000U;
constexpr uint32_t mergeActive = 0xE4U, mergeFlush = 0x100U, mergeMask = 1U << 2;
constexpr uint32_t mergeMode = 3U; // enable | ((BLEND_3D_H_ROW_INT - 1) << 1)
constexpr uint32_t ctl = BALDUR_DPU_CTL_BASE + BALDUR_DPU_CTL_STEP;
constexpr uint32_t out = BALDUR_DPU_INTF0_BASE;
constexpr uint32_t frame = out + BALDUR_DPU_INTF_FRAME_COUNT;
constexpr uint32_t dmaFlush = 1U << 24; // DMA2, not DMA0/1 + 2
constexpr uint32_t routeFlush = dmaFlush | (1U << 10) | BALDUR_DPU_FLUSH_CTL |
                                BALDUR_DPU_FLUSH_INTF_SUMMARY;
constexpr uint32_t splitDmaFlush = dmaFlush | (1U << 25);
constexpr uint32_t splitRouteFlush = routeFlush | splitDmaFlush | (1U << 20) | (1U << 23);
static_assert(splitRouteFlush == 0x83920400U, "DMA2/3, LM4/5, CTL, MERGE, INTF");
static_assert(baldurVideo::modes[baldurVideo::HD].valid(BALDUR_DPU_OVERLAY_SLOT_BYTES) &&
              baldurVideo::modes[baldurVideo::FHD].valid(BALDUR_DPU_OVERLAY_SLOT_BYTES) &&
              baldurVideo::modes[baldurVideo::Fast].valid(BALDUR_DPU_OVERLAY_SLOT_BYTES) &&
              baldurVideo::modes[baldurVideo::QHD].valid(BALDUR_DPU_OVERLAY_SLOT_BYTES),
              "DP slot, stride, bandwidth or clock");
static_assert(dma == 0xAA000U && lm == 0x124000U && ctl == 0x21000U && out == 0x18E000U,
              "Kaanapali DMA2/LM4/CTL1/INTF0");
static_assert(dmaRight == 0xB3000U && lmRight == 0x12C000U && merge + 8U <= BALDUR_DPU_MDSS_SIZE,
              "Kaanapali DMA3/LM5/MERGE_3D_2");
static_assert(BALDUR_DPU_OVERLAY_FIRST >= BALDUR_SPLASH_FB_PA + BALDUR_PANEL_STRIDE * BALDUR_PANEL_HEIGHT &&
              BALDUR_DPU_OVERLAY_FIRST + 2ULL * BALDUR_DPU_OVERLAY_SLOT_BYTES <= BALDUR_SPLASH_FB_PA + BALDUR_SPLASH_FB_SIZE,
              "DP scanout must fit outside the internal splash image");
static_assert(baldurVideo::modes[baldurVideo::FHD].first() == BALDUR_DPU_OVERLAY_FIRST &&
              baldurVideo::modes[baldurVideo::FHD].slotBytes() == BALDUR_DPU_OVERLAY_SLOT_BYTES &&
              uint64_t(baldurVideo::LargeFirst) + 2ULL * baldurVideo::LargeSlot <= BALDUR_SPLASH_FB_PA,
              "DP slot addresses must match both CPU mappings and fit in REC0");

struct Word { uint32_t off, saved, value; };
// Active and idle desktops both pass through this window. Never count a
// repeated read in the same scan as another independent underrun.
struct FeedWindow {
    uint32_t frame, underruns, windows, faults;
    bool primed, previous;
    bool observe(uint32_t fc, uint32_t total) {
        if (!primed || uint32_t(fc-frame) > 12U) {
            frame=fc; underruns=total;
            windows=faults=0; primed=true; previous=false;
            return false;
        }
        if (fc==frame) return false;
        frame=fc;
        faults+=total!=underruns;
        underruns=total;
        if (++windows < 5U) return false;
        const bool bad=faults>=4U;
        const bool lost=bad && previous;
        previous=bad;
        windows=faults=0;
        return lost;
    }
};
// Only count confirmed address changes on one live stream. The sampled
// frame counter is observed at arm and at confirmation, not an edge IRQ.
// Two or more observed frames can reflect idle content or a late poll.
struct FlipCadence {
    uint32_t last;
    unsigned n, single, multiple, preArm, lateCheck, maxStep, discontinuity;
    bool primed;
    void record(uint32_t first, uint32_t confirmedFrame) {
        if(primed) {
            const uint32_t step=confirmedFrame-last;
            const uint32_t before=first-last;
            if(!step || step>120U || before>=step) ++discontinuity;
            else {
                if(step==1U) ++single;
                else ++multiple;
                if(before) ++preArm;
                if(step-before>1U) ++lateCheck;
                if(step>maxStep) maxStep=step;
            }
        }
        last=confirmedFrame;
        primed=true;
        ++n;
    }
    void nextBatch() {
        const uint32_t previous=last;
        *this={};
        last=previous;
        primed=true;
    }
};
struct Trial {
    FlipCadence cadence;
    FeedWindow feed;
	Word words[192];
	baldurVideo::Mode plan;
	unsigned count, mode;
	uint32_t generation, clock, clockRight, intfFlush, savedMergeFlush, savedDscFlush, slot, latches, underruns, raw, vblSeqStart;
	uint32_t currentAddr, currentStride;
	bool split, dsc, clockHeld, programmed, running, failed;
};
static Trial state = {};

uint32_t slotPa(unsigned slot)
{
	const auto &v = state.plan;
	return uint32_t(v.first() + slot * v.slotBytes());
}

// dpRouteCandidate already checks all six CTLs for DMA2, LM4 and INTF0.
// Only the wide-bus path claims their partners. No access to idle INTF3 or PP.
bool routeIdle(uint32_t generation, bool split)
{
	if (!dpRouteCandidate(generation)) return false;
	if (!split) return true;
	const uintptr_t b = gDpu.mdss.va;
	for (unsigned i = 0; i < BALDUR_DPU_CTL_COUNT; ++i) {
		if (__atomic_load_n(&gIrq.sleeping, __ATOMIC_ACQUIRE)) return false;
		const uint32_t c = BALDUR_DPU_CTL_BASE + i * BALDUR_DPU_CTL_STEP;
		const uint32_t p = rd(b, c + BALDUR_DPU_CTL_PIPE_ACTIVE) | rd(b, c + BALDUR_DPU_CTL_FETCH_ACTIVE);
		const uint32_t l = rd(b, c + BALDUR_DPU_CTL_LAYER_ACTIVE), m = rd(b, c + mergeActive);
		if ((p & 8U) || (l & 32U) || (m & mergeMask)) {
			baldur_boot_log("BALDUR-DP: DPU gen=%u split busy ctl%u pipes=%x lm=%x merge=%x\n",
			                generation, i, p, l, m);
			return false;
		}
	}
	return true;
}

bool panelReady()
{
	// Mode 1 (single or R160 SMMU Zone-2 multi-layer) and mode >= 4 never touch
	// DMA2/3, LM4/5, or DP's 0xFDF00000 physical slots.
	const uint32_t ovMode = __atomic_load_n(&gOverlayMode, __ATOMIC_ACQUIRE);
	if ((ovMode != 1U && ovMode < 4U) ||
	    gDpu.live || gDpu.ctlIdx != 0 || gOv.lock || gOv.mask || gOv.touched ||
	    !gOv.status || strcmp(gOv.status, "split") != 0 ||
	    __atomic_load_n(&native_external_display_active, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&gIrq.extWanted, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE)) {
		return false;
	}
	if (gLayers.lock) {
		return panelReadyWithLayers();
	}
	return !overlayCheck();
}

// The journal contains configuration only. The timing-engine enable, clock
// force bit and self-clearing flush commands have distinct lifetimes.
bool prepare(uintptr_t b)
{
	const auto &v = state.plan;
	const bool split = state.split;
	const bool dsc = state.dsc;
	const unsigned pipes = split ? 2U : 1U;
	const unsigned width = v.t.width / pipes, height = v.t.height, srcWidth = v.planeWidth / pipes;
	const unsigned size = (height << 16) | width, plane = (height << 16) | srcWidth;
	// DP wide bus has two pixels per INTF clock. When DSC 1.2 (3:1, 8 bpp) is active
	// on 4K120, INTF0 carries compressed 4-slice wide data (1/3 active width in pixels).
	const unsigned hactiveIntf = dsc ? ((v.t.width / 3U) / pipes) : width;
	const unsigned ht = dsc ? ((v.ht() / 3U) / pipes) : (v.ht() / pipes);
	const unsigned vt = v.vt(), hsw = v.t.h_sync_width / pipes;
	const unsigned x = split ? ht - hactiveIntf : v.x(), y = split ? vt - height : v.y();
	const unsigned dh = ((x + hactiveIntf - 1U) << 16) | x;
	const unsigned vs = y * ht + x, ve = (y + height) * ht - 1U - (split ? 0U : v.t.h_front_porch);
	const uint32_t mux = rd(b, out + BALDUR_DPU_INTF_MUX);
	const uint32_t cfg = rd(b, out + BALDUR_DPU_INTF_CONFIG);
	if ((mux & 15U) != 15U || mux == ~0U || cfg == ~0U) return false;
	const auto save = [b](uint32_t off, uint32_t value) {
		state.words[state.count++] = {off, rd(b, off), value};
	};
	struct Setting { uint32_t off, value; };
	const Setting route[] = {
		{out + 0x08U, (ht << 16) | hsw}, {out + 0x0CU, vt * ht}, {out + 0x14U, v.t.v_sync_width * ht},
		{out + 0x3CU, dh}, {out + 0x1CU, vs}, {out + 0x24U, ve}, {out + 0x40U, dh},
		{out + 0x2CU, vs}, {out + 0x34U, vs + height * ht - 1U},
		{out + 0x44U, 0}, {out + 0x48U, 0xFFU}, {out + 0x4CU, 0}, {out + 0x50U, v.polarity()},
		{out + 0xA8U, 3}, {out + BALDUR_DPU_INTF_CONFIG, (cfg & ~(1U << 31)) | (3U << 29)},
		{out + 0x90U, 0x213FU},
		{out + 0x60U, dsc ? BALDUR_DPU_INTF_CFG2_DSC_WIDE : (split ? 0x11U : 0x10U)},
		{out + 0x64U, dh}, {out + 0x68U, 0},
		{out + BALDUR_DPU_INTF_MUX, (mux & ~15U) | 4U},
		{ctl + BALDUR_DPU_CTL_TOP, 0xF0000000U}, {ctl + BALDUR_DPU_CTL_INTF_ACTIVE, 1},
		{ctl + BALDUR_DPU_CTL_FETCH_ACTIVE, split ? 12U : 4U},
		{ctl + BALDUR_DPU_CTL_PIPE_ACTIVE, split ? 12U : 4U},
		{ctl + BALDUR_DPU_CTL_LAYER_ACTIVE, split ? 48U : 16U}
	};
	for (unsigned i = 0; i < pipes; ++i) {
		const uint32_t d = i ? dmaRight : dma, l = i ? lmRight : lm;
		const uint32_t vig = kVigRec0[i] - BALDUR_DPU_DMA_REC0;
		const uint32_t op = rd(b, l);
		if (op == ~0U) return false;
		// Source split uses full-frame coordinates and pitch on both pipes.
		// The two CURRENT_ADDR registers must agree on the same slot base.
		// Only the legacy 2304-wide QHD mirror uses packed RGB888.
		const bool packed = v.bpp == 3U;
		const uint32_t values[] = {
			0U, rd(b, vig + 0x28U), rd(b, vig + 0x2CU), rd(b, vig + 0x30U),
			rd(b, vig + 0x34U), rd(b, vig + 0x38U),
			packed ? 0x2243FU : 0x236FFU, packed ? 0x020001U : 0x03020001U,
			1U << 31, plane, i * srcWidth, plane, i * width + (width - srcWidth) / 2U,
			0U, 0U, 0U, 0U, slotPa(0), 0U, 0U, 0U, v.pitch(), 0U, rd(b, kVigRec0[i] + 0x78U)
		};
		static_assert(sizeof(values) == kDmaWords * sizeof(uint32_t), "DP DMA register count");
		// Both mixers select DMA2 then DMA3. LM5 consumes the right half.
		const Setting mixer[] = {
			{l, i ? op | (1U << 31) : op & ~(1U << 31)}, {l + BALDUR_DPU_LM_SIZE, size},
			{l + BALDUR_DPU_LM_BG, BALDUR_DPU_LM_EMPTY}, {l + 0x1CU, 0}, {l + 0x20U, 0},
			{l + 0x40U, 0x100U}, {l + 0x44U, split ? 0x0302U : 0xC002U}, {l + 0x48U, 0x03FF0000U}
		};
		static_assert(2U * (kDmaWords + BALDUR_DPU_LM_STAGES - 1U + sizeof(mixer) / sizeof(Setting))
		              + 3U + 23U + sizeof(route) / sizeof(Setting) <= sizeof(state.words) / sizeof(Word),
		              "DP journal capacity");
		for (unsigned k = 0; k < kDmaWords; ++k) save(d + kDmaRegs[k], values[k]);
		for (unsigned k = 1; k < BALDUR_DPU_LM_STAGES; ++k)
			save(l + BALDUR_DPU_LM_STAGE0 + BALDUR_DPU_LM_SRC + k * BALDUR_DPU_LM_STAGE_STEP,
			     BALDUR_DPU_LM_EMPTY);
		for (const auto &s : mixer) save(s.off, s.value);
	}
	if (split) {
		if (rd(b, merge) == ~0U || rd(b, merge + 4U) == ~0U) return false;
		save(merge, 0U);
		save(merge + 4U, mergeMode);
		save(ctl + mergeActive, mergeMask);
	}
	if (dsc) {
		/* Opt-in 8-bpc 4-slice DSC 1.2 on DSC_2 + DSC_3 + PP_4/5 ONLY (never touches DSI DSC_0/1!). */
		uint8_t pps[128];
		const uint16_t sliceW = uint16_t(v.t.width / 4U);
		const uint16_t sliceH = 108U;
		if (!baldur_dp_dsc_build_pps_8bpc_8bpp(pps, uint16_t(v.t.width), uint16_t(v.t.height), sliceW, sliceH)) {
			return false;
		}
		if (rd(b, BALDUR_DPU_DSC2_COMMON) == ~0U || rd(b, BALDUR_DPU_DSC3_COMMON) == ~0U) return false;
		const uint32_t dscBases[2] = { BALDUR_DPU_DSC2_COMMON, BALDUR_DPU_DSC3_COMMON };
		const uint32_t encBases[2] = { BALDUR_DPU_DSC2_ENC, BALDUR_DPU_DSC3_ENC };
		const uint32_t mainConf = (2U << 20) | (1U << 16) | (1U << 12) | (8U << 8) | (9U << 4) | 0x05U;
		const uint32_t picSz    = (uint32_t(v.t.height) << 16) | uint32_t(v.t.width);
		const uint32_t sliceSz  = (uint32_t(sliceH) << 16) | uint32_t(sliceW);
		const uint32_t miscSz   = (uint32_t(sliceW) << 16) | 9U;
		const auto be16 = [&](unsigned off) -> uint32_t {
			return (uint32_t(pps[off]) << 8) | uint32_t(pps[off + 1U]);
		};
		const uint32_t hrdDel   = (be16(18U) << 16) | be16(16U);
		const uint32_t flatQp   = (12U << 8) | 3U;
		for (unsigned idx = 0U; idx < 2U; ++idx) {
			save(dscBases[idx] + BALDUR_DPU_DSC_COMMON_MODE, 0x00000007U);
			save(encBases[idx] + BALDUR_DPU_DSC_ENC_MAIN_CONF, mainConf);
			save(encBases[idx] + BALDUR_DPU_DSC_ENC_PICTURE_SIZE, picSz);
			save(encBases[idx] + BALDUR_DPU_DSC_ENC_SLICE_SIZE, sliceSz);
			save(encBases[idx] + BALDUR_DPU_DSC_ENC_MISC_SIZE, miscSz);
			save(encBases[idx] + BALDUR_DPU_DSC_ENC_HRD_DELAYS, hrdDel);
			save(encBases[idx] + BALDUR_DPU_DSC_ENC_RC_SCALE, 32U);
			save(encBases[idx] + BALDUR_DPU_DSC_ENC_FLATNESS_QP, flatQp);
			save(encBases[idx] + BALDUR_DPU_DSC_ENC_RC_MODEL_SZ, 8192U);
			save(encBases[idx] + BALDUR_DPU_DSC_ENC_RC_CONFIG, 0x000B0B06U);
		}
		save(BALDUR_DPU_PP4_BASE + BALDUR_DPU_PP_DCE_DATA_OUT_SWAP, BALDUR_DPU_PP_DSC_ENABLE_VAL);
		save(BALDUR_DPU_PP5_BASE + BALDUR_DPU_PP_DCE_DATA_OUT_SWAP, BALDUR_DPU_PP_DSC_ENABLE_VAL);
		save(ctl + BALDUR_DPU_CTL_DSC_ACTIVE, BALDUR_DPU_DSC_PAIR_MASK);
	}
	for (const auto &s : route) save(s.off, s.value);
	return true;
}

void commitRoute(uintptr_t b)
{
	if (state.split) wr(b, ctl + mergeFlush, mergeMask);
	if (state.dsc) wr(b, ctl + BALDUR_DPU_CTL_DSC_FLUSH, BALDUR_DPU_DSC_PAIR_MASK);
	wr(b, ctl + BALDUR_DPU_CTL_INTF_FLUSH, 1U);
	const uint32_t baseFlush = state.split ? splitRouteFlush : routeFlush;
	wr(b, ctl + BALDUR_DPU_CTL_FLUSH, state.dsc ? (baseFlush | BALDUR_DPU_FLUSH_DSC) : baseFlush);
}

bool active(uintptr_t b)
{
	const uint32_t pipes = state.split ? 12U : 4U;
	const uint32_t pitch = state.currentStride ? state.currentStride : state.plan.pitch();
	if (state.dsc && (rd(b, ctl + BALDUR_DPU_CTL_DSC_ACTIVE) != BALDUR_DPU_DSC_PAIR_MASK ||
	                  rd(b, out + 0x60U) != BALDUR_DPU_INTF_CFG2_DSC_WIDE)) {
		return false;
	}
	return rd(b, ctl + BALDUR_DPU_CTL_INTF_ACTIVE) == 1U &&
	       rd(b, ctl + BALDUR_DPU_CTL_PIPE_ACTIVE) == pipes &&
	       rd(b, ctl + BALDUR_DPU_CTL_FETCH_ACTIVE) == pipes &&
	       rd(b, ctl + BALDUR_DPU_CTL_LAYER_ACTIVE) == (state.split ? 48U : 16U) &&
	       rd(b, out + BALDUR_DPU_INTF_TIMING_EN) == 1U &&
	       (rd(b, out + BALDUR_DPU_INTF_MUX) & 15U) == 4U &&
	       rd(b, rec + BALDUR_DPU_REC_STRIDE) == pitch &&
	       (!state.split || (rd(b, ctl + mergeActive) == mergeMask && rd(b, merge + 4U) == mergeMode &&
	                         rd(b, recRight + BALDUR_DPU_REC_STRIDE) == pitch &&
	                         rd(b, lm + 0x44U) == 0x0302U && rd(b, lmRight + 0x44U) == 0x0302U &&
	                         (rd(b, lmRight) & (1U << 31)) && (rd(b, out + 0x60U) & 1U)));
}

// INTF0 status is sticky. A past blue frame must not disqualify an
// otherwise healthy new mode. Never clear panel or other interrupt bits.
bool sampleUnderrun(uintptr_t b)
{
	const uint32_t mask = BALDUR_DPU_IRQ_INTF0_UNDERRUN;
	const bool pending = (rd(b, BALDUR_DPU_MDP_INTR_STATUS) & mask) != 0;
	if (pending) wr(b, BALDUR_DPU_MDP_INTR_CLEAR, mask);
	const auto raw = __atomic_load_n(&gIrq.dpRawUnderruns, __ATOMIC_ACQUIRE);
	const bool seen = pending || state.raw != raw;
	state.raw = raw;
	return seen;
}

bool dpExtVblEnabled()
{
	static int cached = -1;
	int v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
	if (v < 0) {
		unsigned mode = 1U; /* R159 (A2): INTF0_VSYNC IRQ default ON (rollback: tb-ext-vbl=0) */
		(void)PE_parse_boot_argn("tb-ext-vbl", &mode, sizeof(mode));
		v = mode != 0U ? 1 : 0;
		__atomic_store_n(&cached, v, __ATOMIC_RELEASE);
	}
	return v != 0;
}

void dpExtIrqArm()
{
	if (!dpExtVblEnabled() || !state.running || !state.clockHeld || !gDpu.mdss.va || !gIrq.lock) return;
	if (__atomic_load_n(&gIrq.spiAttached, __ATOMIC_ACQUIRE) == 0U ||
	    __atomic_load_n(&gIrq.sleeping, __ATOMIC_ACQUIRE) != 0U ||
	    __atomic_load_n(&gIrq.stats.storm_tripped, __ATOMIC_ACQUIRE) != 0U) return;
	IOLockLock(gIrq.lock);
	if (__atomic_load_n(&gIrq.extWanted, __ATOMIC_ACQUIRE) == 0U &&
	    __atomic_load_n(&gIrq.sleeping, __ATOMIC_ACQUIRE) == 0U &&
	    __atomic_load_n(&gIrq.stats.storm_tripped, __ATOMIC_ACQUIRE) == 0U) {
		state.vblSeqStart = __atomic_load_n(&gIrq.extVblSeq, __ATOMIC_ACQUIRE);
		__atomic_store_n(&gIrq.extOwnedByDp, 1U, __ATOMIC_RELEASE);
		updateMdssIrqMaskLocked();
	}
	IOLockUnlock(gIrq.lock);
}

void dpExtIrqDisarm()
{
	if (!__atomic_load_n(&gIrq.extOwnedByDp, __ATOMIC_ACQUIRE)) return;
	if (gIrq.lock) {
		IOLockLock(gIrq.lock);
		__atomic_store_n(&gIrq.extOwnedByDp, 0U, __ATOMIC_RELEASE);
		if (gDpu.mdss.va && __atomic_load_n(&gIrq.spiAttached, __ATOMIC_ACQUIRE) != 0U &&
		    __atomic_load_n(&gIrq.sleeping, __ATOMIC_ACQUIRE) == 0U) {
			updateMdssIrqMaskLocked();
		}
		IOLockUnlock(gIrq.lock);
	} else {
		__atomic_store_n(&gIrq.extOwnedByDp, 0U, __ATOMIC_RELEASE);
	}
	thread_wakeup(reinterpret_cast<event_t>(&gIrq.extVblSeq));
	for (unsigned i = 0; i < 200U && __atomic_load_n(&gIrq.isrActive, __ATOMIC_ACQUIRE) != 0U; ++i) {
		IODelay(10);
	}
}

bool dpLatchSegEnabled()
{
	static int cached = -1;
	int v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
	if (v < 0) {
		unsigned mode = 1U;
		(void)PE_parse_boot_argn("tb-dp-latch-seg", &mode, sizeof(mode));
		v = mode != 0U ? 1 : 0;
		__atomic_store_n(&cached, v, __ATOMIC_RELEASE);
	}
	return v != 0;
}

static bool dpFlipGuardEnabled()
{
	static int cached = -1;
	int v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
	if (v < 0) {
		unsigned mode = 1U;
		(void)PE_parse_boot_argn("tb-dp-flip-guard", &mode, sizeof(mode));
		v = mode != 0U ? 1 : 0;
		__atomic_store_n(&cached, v, __ATOMIC_RELEASE);
	}
	return v != 0;
}

static uint32_t latchSleepUs(uint32_t line, uint32_t vt, uint32_t ht, uint32_t pclkKhz,
                             bool fcRolled, unsigned &wrapRetries)
{
	if (fcRolled && wrapRetries < 2U) {
		++wrapRetries;
		return 0U;
	}
	wrapRetries = 0U;
	if (!vt || !ht || !pclkKhz || line >= vt) return 1000U;
	const uint64_t remUs = (uint64_t(vt - line) * uint64_t(ht) * 1000ULL) / uint64_t(pclkKhz);
	if (remUs > 1800ULL) return 1000U;
	return remUs > 500ULL ? 200U : 50U;
}

bool latched(uintptr_t b, unsigned slot, uint32_t first, uint32_t targetOverride = 0U)
{
	uint32_t fc = first, pending = 0, addr = 0, right = 0;
	const uint32_t target = targetOverride ? targetOverride : slotPa(slot);
	bool ok = false;
	const char *why = "sleep";
	const bool useIrq = __atomic_load_n(&gIrq.extOwnedByDp, __ATOMIC_ACQUIRE) != 0U &&
	                    !__atomic_load_n(&gIrq.stats.storm_tripped, __ATOMIC_ACQUIRE);
	const bool segmented = !useIrq && dpLatchSegEnabled() && state.running &&
	                       state.plan.t.refresh_hz >= 100U && state.plan.t.pclk_khz &&
	                       state.plan.vt() && state.plan.ht();
	uint64_t limitTicks = 0ULL, stepTicks = 0ULL;
	if (useIrq) {
		uint64_t budgetTicks = 0ULL;
		nanoseconds_to_absolutetime(75000000ULL, &budgetTicks);
		limitTicks = mach_absolute_time() + budgetTicks;
		const unsigned hz = state.plan.t.refresh_hz ? state.plan.t.refresh_hz : 60U;
		uint64_t stepNs = 1000000000ULL / hz + 2000000ULL;
		if (stepNs > 20000000ULL) stepNs = 20000000ULL;
		nanoseconds_to_absolutetime(stepNs, &stepTicks);
	} else if (segmented) {
		clock_interval_to_deadline(75U, kMillisecondScale, &limitTicks);
	}
	unsigned settlePolls = 0U, wrapRetries = 0U;
	for (unsigned i = 0; segmented ? true : (i < 75U); ++i) {
		if (!segmented) {
			if (settlePolls != 0U) {
				/* R159 (A2): 6 x 15 us spin after INTF0_VSYNC IRQ instead of 1 ms IOSleep oversleep! */
				--settlePolls;
				IODelay(15);
			} else if (!useIrq ||
			    !__atomic_load_n(&gIrq.extOwnedByDp, __ATOMIC_ACQUIRE) ||
			    __atomic_load_n(&gIrq.stats.storm_tripped, __ATOMIC_ACQUIRE)) {
				IOSleep(1);
			} else {
				const uint64_t now = mach_absolute_time();
				if (now >= limitTicks) break;
				const uint32_t seq = __atomic_load_n(&gIrq.extVblSeq, __ATOMIC_ACQUIRE);
				uint64_t deadline = now + stepTicks;
				if (deadline > limitTicks) deadline = limitTicks;
				if (assert_wait_deadline(reinterpret_cast<event_t>(&gIrq.extVblSeq),
				                         THREAD_UNINT, deadline) == THREAD_WAITING) {
					if (__atomic_load_n(&gIrq.sleeping, __ATOMIC_ACQUIRE) ||
					    __atomic_load_n(&gIrq.stats.storm_tripped, __ATOMIC_ACQUIRE) ||
					    !__atomic_load_n(&gIrq.extOwnedByDp, __ATOMIC_ACQUIRE) ||
					    __atomic_load_n(&gIrq.extVblSeq, __ATOMIC_ACQUIRE) != seq ||
					    (!rd(b, ctl + BALDUR_DPU_CTL_FLUSH) && rd(b, frame) != first)) {
						clear_wait(current_thread(), THREAD_AWAKENED);
						settlePolls = 6U;
					} else if (thread_block(THREAD_CONTINUE_NULL) == THREAD_AWAKENED) {
						settlePolls = 6U;
					}
				}
			}
		}
		if (__atomic_load_n(&gIrq.sleeping, __ATOMIC_ACQUIRE)) { why = "sleep"; break; }
		pending = rd(b, ctl + BALDUR_DPU_CTL_FLUSH);
		fc = rd(b, frame);
		if (pending) {
			why = "flush";
		} else if (fc == first) {
			why = "frame";
		} else if (!active(b)) {
			why = "route";
			break;
		} else if (!panelReady()) {
			why = "panel";
			break;
		} else {
			addr = rd(b, rec + BALDUR_DPU_REC_CURRENT_ADDR);
			if (state.split) right = rd(b, recRight + BALDUR_DPU_REC_CURRENT_ADDR);
			if (addr == target && (!state.split || right == target)) {
				/* On VFP=0 wide-bus timings (4K120), ensure the active end of the prior
				 * frame has fully drained out of DMA2/3 line buffers before releasing a
				 * live zero-copy IOSurface back to WindowServer. */
				if (slot >= 2U && state.split && dpFlipGuardEnabled()) {
					for (unsigned d = 0U; d < 4U; ++d) {
						if (rd(b, out + BALDUR_DPU_INTF_LINE_COUNT) >= 16U) break;
						if (d == 0U) __atomic_fetch_add(&gDpu.zcDrainWaits, 1ULL, __ATOMIC_RELAXED);
						IODelay(20);
					}
				}
				ok = true;
				break;
			}
			why = "address";
		}
		if (!segmented) continue;
		if (mach_absolute_time() >= limitTicks) break;
		const uint32_t line = rd(b, out + BALDUR_DPU_INTF_LINE_COUNT);
		const uint32_t fc2 = rd(b, frame);
		const uint32_t sleepUs = latchSleepUs(line, state.plan.vt(), state.plan.ht(),
		                                      state.plan.t.pclk_khz, fc2 != fc, wrapRetries);
		if (!sleepUs) continue;
		uint64_t stepDl = 0ULL;
		clock_interval_to_deadline(sleepUs, kMicrosecondScale, &stepDl);
		if (stepDl > limitTicks) stepDl = limitTicks;
		if (assert_wait_deadline(reinterpret_cast<event_t>(&state.latches),
		                         THREAD_UNINT, stepDl) == THREAD_WAITING) {
			thread_block(THREAD_CONTINUE_NULL);
		}
	}
	const bool under = ok && sampleUnderrun(b);
	if (ok) {
		++state.latches;
		__atomic_fetch_add(&confirmed, 1ULL, __ATOMIC_RELAXED);
		auto &c=state.cadence;
		c.record(first,fc);
		if(c.n==120U) {
			IOLog("BALDUR-DP: cadence=%u one=%u multi=%u pre_arm=%u late_check=%u max_step=%u discontinuity=%u\n",
			      state.latches,c.single,c.multiple,c.preArm,c.lateCheck,c.maxStep,c.discontinuity);
			c.nextBatch();
		}
	}
	if (under) {
		++state.underruns;
		__atomic_fetch_add(&underAtLatch, 1ULL, __ATOMIC_RELAXED);
	}
	if (state.split && (!ok || state.latches <= 2U) && !__atomic_load_n(&gIrq.sleeping, __ATOMIC_ACQUIRE))
		baldur_boot_log("BALDUR-DP: DPU gen=%u split target=%x dma2/3=%x/%x merge=%x/%x cfg2=%x\n",
		                state.generation, target, addr, right, rd(b, ctl + mergeActive),
		                rd(b, merge + 4U), rd(b, out + 0x60U));
	if (!ok || state.latches <= 10U || !(state.latches % 60U) || (under && state.underruns == 1U))
		baldur_boot_log("BALDUR-DP: DPU gen=%u slot=%u %s%s frame=%u->%u flush=%x current=%x under=%u\n",
	                state.generation, slot, ok ? "latched" : "failed-", ok ? "" : why, first, fc, pending, addr,
	                (unsigned)under);
	state.running = ok;
	if (ok) {
		state.slot = slot;
		state.currentAddr = target;
	}
	return ok;
}

uint32_t restoreClocks(uintptr_t b)
{
	if (state.split) wr(b, dmaRight, state.clockRight);
	wr(b, dma, state.clock);
	if (state.split && rd(b, dmaRight) != state.clockRight) return dmaRight;
	return rd(b, dma) == state.clock ? 0U : dma;
}
} // namespace dpTrial
} // namespace

extern "C" bool
baldur_dpu_dp_available(void)
{
	// Called before painting either slot. A failed teardown may own one.
	return !dpTrial::state.clockHeld && !dpTrial::state.failed && dpTrial::panelReady();
}

// Only the DP worker may sample while it holds PIXEL0 and MDSS clocks.
// The full panel/route walk is too long for the 120 Hz blanking window.
extern "C" bool
baldur_dpu_dp_sample(uint32_t *fc, uint32_t *line)
{
	using namespace dpTrial;
	const uintptr_t b = gDpu.mdss.va;
	if (!state.running || !state.clockHeld || __atomic_load_n(&gIrq.sleeping, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) || !mdssClocksAlive() ||
	    rd(b, out + BALDUR_DPU_INTF_TIMING_EN) != 1U) return false;
	// If the frame rolled during the read, sample the new one once.
	uint32_t f = rd(b, frame);
	for (unsigned i = 0; i < 2U; ++i) {
		const uint32_t l = rd(b, out + BALDUR_DPU_INTF_LINE_COUNT);
		const uint32_t next = rd(b, frame);
		if (next == f) {
			*fc = f;
			*line = l;
			return true;
		}
		f = next;
	}
	return false;
}

extern "C" bool
baldur_dpu_dp_position(uint32_t *fc, uint32_t *line)
{
	// Timestamp the handoff before checking both complete routes.
	return baldur_dpu_dp_sample(fc, line) && dpTrial::panelReady() && dpTrial::active(gDpu.mdss.va);
}

extern "C" uint64_t
baldur_dpu_dp_vblank_abs(void)
{
	using namespace dpTrial;
	if (!state.running || !state.clockHeld ||
	    !__atomic_load_n(&gIrq.extOwnedByDp, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&gIrq.sleeping, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&gIrq.stats.storm_tripped, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&gIrq.extVblSeq, __ATOMIC_ACQUIRE) == state.vblSeqStart) {
		return 0ULL;
	}
	return __atomic_load_n(&gIrq.extLastAbs, __ATOMIC_ACQUIRE);
}

// A DP receiver can be synchronized while INTF0 supplies only its blue
// underrun color. Sample independent full-frame windows before acknowledging
// a high-rate mode to WindowServer. The old mode is still available here.
extern "C" bool
baldur_dpu_dp_check_feed(void)
{
	using namespace dpTrial;
	const auto &v = state.plan;
	if (!state.running || !state.clockHeld || !panelReady()) return false;
	if (!v.splitDesktop()) return true;
	const uintptr_t b = gDpu.mdss.va;
	const unsigned delay = (1000U + v.t.refresh_hz - 1U) / v.t.refresh_hz + 1U;
	uint32_t previous = rd(b, frame);
	(void)sampleUnderrun(b);
	unsigned faults = 0;
	for (unsigned i = 0; i < 5U; ++i) {
		IOSleep(delay);
		uint32_t fc = 0, line = 0;
		if (!baldur_dpu_dp_sample(&fc, &line) || fc == previous) return false;
		previous = fc;
		faults += (unsigned)sampleUnderrun(b);
	}
	const bool accept = v.t.refresh_hz <= 60U || faults < 4U;
	baldur_boot_log("BALDUR-DP: feed mode=%u under=%u/5 accept=%u\n", state.mode, faults, unsigned(accept));
	return accept && panelReady() && active(b);
}

// Only called from the DP worker. Combine events collected on a real
// flip with sticky status on an idle desktop. Never sleep on the hot path.
extern "C" bool
baldur_dpu_dp_feed_lost(void)
{
	using namespace dpTrial;
	if (!state.split || state.plan.t.refresh_hz<=60U || !mdssClocksAlive()) return false;
	uint32_t fc=0, line=0;
	if (!baldur_dpu_dp_sample(&fc,&line)) return false;
	if (state.feed.primed && fc==state.feed.frame) return false;
	if (sampleUnderrun(gDpu.mdss.va)) ++state.underruns;
	return state.feed.observe(fc,state.underruns);
}

extern "C" bool
baldur_dpu_dp_begin(uint32_t generation, unsigned mode, const baldurVideo::Mode *plan)
{
	using namespace dpTrial;
	if (!plan || mode >= baldurVideo::Count + BALDUR_DP_MAX_MODES) return false;
	const auto &v = *plan;
	const bool split = v.splitDesktop();
	const bool dsc = split && v.dsc;
	if (v.patternOnly() || !v.valid(v.slotBytes()) || state.clockHeld || state.failed ||
	    !routeIdle(generation, split) || !panelReady()) {
		baldur_boot_log("BALDUR-DP: DPU gen=%u refused route/panel/owner\n", generation);
		return false;
	}
	const uintptr_t b = gDpu.mdss.va;
	const uint32_t dsc0Before = dsc ? rd(b, BALDUR_DPU_DSC0_COMMON) : 0U;
	// CTL1 must not be running a merge, compression, writeback or CDM job.
	if (rd(b, ctl + mergeActive) || rd(b, ctl + 0xE8U) || rd(b, ctl + 0xECU) ||
	    rd(b, ctl + 0xF0U) || rd(b, ctl + 0xF8U)) {
		baldur_boot_log("BALDUR-DP: DPU gen=%u refused nonempty CTL1\n", generation);
		return false;
	}
	state.generation = generation;
	state.mode = mode;
	state.plan = v;
	state.split = split;
	state.dsc = dsc;
	state.currentAddr = slotPa(0);
	state.currentStride = v.pitch();
	state.intfFlush = rd(b, ctl + BALDUR_DPU_CTL_INTF_FLUSH);
	state.savedMergeFlush = split ? rd(b, ctl + mergeFlush) : 0U;
	state.savedDscFlush = dsc ? rd(b, ctl + BALDUR_DPU_CTL_DSC_FLUSH) : 0U;
	// Linux dpu_hw_sspp_setup_clk_force_ctrl_v13: CMN_CLK_CTRL, bit 0.
	// Acquire the pair together and keep both clocked through final readback.
	state.clock = rd(b, dma);
	state.clockRight = split ? rd(b, dmaRight) : 0U;
	if (((state.clock | state.clockRight) & 1U) || state.intfFlush > 1U ||
	    (state.savedMergeFlush & ~mergeMask)) {
		baldur_boot_log("BALDUR-DP: DPU gen=%u refused dma2clk=%x dma3clk=%x intfFlush=%x mergeFlush=%x\n",
		                generation, state.clock, state.clockRight, state.intfFlush, state.savedMergeFlush);
		return false;
	}
	state.clockHeld = true;
	wr(b, dma, state.clock | 1U);
	if (split) wr(b, dmaRight, state.clockRight | 1U);
	if (rd(b, dma) != (state.clock | 1U) || (split && rd(b, dmaRight) != (state.clockRight | 1U)) ||
	    !prepare(b) || !panelReady() || !routeIdle(generation, split)) {
		baldur_boot_log("BALDUR-DP: DPU gen=%u failed preflight\n", generation);
		baldur_dpu_dp_end();
		return false;
	}
	state.programmed = true;
	for (unsigned i = 0; i < state.count; ++i) {
		const Word &w = state.words[i];
		wr(b, w.off, w.value);
	}
	(void)sampleUnderrun(b);
	const uint32_t first = rd(b, frame);
	commitRoute(b);
	wr(b, out + BALDUR_DPU_INTF_TIMING_EN, 1U);
	if (latched(b, 0, first)) {
		if (dsc && rd(b, BALDUR_DPU_DSC0_COMMON) != dsc0Before) {
			baldur_boot_log("BALDUR-DP: WARNING DSC_0 changed unexpectedly (%x->%x)\n",
			                dsc0Before, rd(b, BALDUR_DPU_DSC0_COMMON));
		}
		dpExtIrqArm();
		return true;
	}
	baldur_dpu_dp_end();
	return false;
}

extern "C" uint64_t
baldur_dp_latches(uint64_t *underruns)
{
	*underruns = __atomic_load_n(&dpTrial::underAtLatch, __ATOMIC_RELAXED);
	return __atomic_load_n(&dpTrial::confirmed, __ATOMIC_RELAXED);
}

extern "C" bool
baldur_dpu_dp_flip_ext(uint32_t target_addr, uint32_t target_stride, uint32_t slot_tag)
{
	using namespace dpTrial;
	if (!state.running || !target_addr || !target_stride ||
	    target_stride < state.plan.pitch() || (target_stride & 3U) != 0U || target_stride > 65536U) {
		return false;
	}
	const uintptr_t b = gDpu.mdss.va;
	const uint32_t current = state.currentAddr ? state.currentAddr : slotPa(state.slot);
	if (!panelReady() || !active(b) || rd(b, ctl + BALDUR_DPU_CTL_FLUSH) ||
	    rd(b, rec + BALDUR_DPU_REC_CURRENT_ADDR) != current ||
	    (state.split && rd(b, recRight + BALDUR_DPU_REC_CURRENT_ADDR) != current)) {
		state.running = false;
		dpExtIrqDisarm();
		baldur_boot_log("BALDUR-DP: DPU gen=%u flip refused (route changed)\n", state.generation);
		return false;
	}
	/* R158: On split wide-bus timings (4K120 VFP=0), never write DMA2/3 SRC0_ADDR
	 * and CTL1_FLUSH inside the [vt-24..vt-1, 0..7] VSync latch hazard window.
	 * Bounded to 200 us so it never crosses a frame. */
	if (state.split && dpFlipGuardEnabled()) {
		const uint32_t vt = state.plan.vt();
		for (unsigned spin = 0U; spin < 10U; ++spin) {
			const uint32_t l = rd(b, out + BALDUR_DPU_INTF_LINE_COUNT);
			if (!baldur_dpu_line_in_unsafe_window(l, vt, 24U, 8U)) break;
			if (spin == 0U) __atomic_fetch_add(&gDpu.zcGuardWaits, 1ULL, __ATOMIC_RELAXED);
			IODelay(20);
		}
	}
	const uint32_t first = rd(b, frame);
	wr(b, rec + BALDUR_DPU_REC_ADDR, target_addr);
	if (state.split) wr(b, recRight + BALDUR_DPU_REC_ADDR, target_addr);
	if (target_stride != state.currentStride) {
		wr(b, rec + BALDUR_DPU_REC_STRIDE, target_stride);
		if (state.split) wr(b, recRight + BALDUR_DPU_REC_STRIDE, target_stride);
		state.currentStride = target_stride;
	}
	wr(b, ctl + BALDUR_DPU_CTL_FLUSH, state.split ? splitDmaFlush : dmaFlush);
	const bool ok = latched(b, slot_tag, first, target_addr);
	if (!ok) dpExtIrqDisarm();
	return ok;
}

extern "C" bool
baldur_dpu_dp_flip(uint32_t slot)
{
	using namespace dpTrial;
	if (!state.running || slot > 1U) return false;
	const uint32_t target = slotPa(slot);
	if (state.currentAddr == target && state.slot == slot) return false;
	return baldur_dpu_dp_flip_ext(target, state.plan.pitch(), slot);
}

extern "C" void
baldur_dpu_dp_end(void)
{
	using namespace dpTrial;
	if (!state.clockHeld) return;
	state.running = false;
	dpExtIrqDisarm();
	if (!mdssClocksAlive()) {
		state.clockHeld = false;
		state.failed = true;
		baldur_boot_log("BALDUR-DP: DPU gen=%u end aborted (MDSS clocks off)\n", state.generation);
		return;
	}
	const uintptr_t b = gDpu.mdss.va;
	uint32_t bad = 0, firstBad = 0, pending = 0;
	bool cleaned = !state.programmed;
	if (state.programmed) {
		// The DP worker pushes idle before normal teardown. Still unwind
		// on loss of HPD or a failed first latch, while PIXEL0 is available.
		// Give a late frame its final chance while video edges still exist.
		// A 23.976 Hz frame can finish after the 40 ms sample. Allow
		// another observation after the last counter change, even on
		// wrap. Never accept a live enable bit or a pending flush.
		const bool slow = state.plan.t.refresh_hz <= 25U;
		for (unsigned i = 0; i < (slow ? 50U : 40U) && rd(b, ctl + BALDUR_DPU_CTL_FLUSH); ++i)
			IOSleep(1);
		wr(b, out + BALDUR_DPU_INTF_TIMING_EN, 0U);
		// TIMING_EN is shadowed. Wait for both the live DPU13 enable bit
		// and a stationary frame counter before undoing DMA addresses.
		uint32_t fc = rd(b, frame);
		uint32_t status = 0;
		bool stopped = false;
		for (unsigned i = 0; i < (slow ? 4U : 3U); ++i) {
			IOSleep(20);
			const uint32_t next = rd(b, frame);
			status = rd(b, out + BALDUR_DPU_INTF_STATUS);
			if (next == fc && !(status & 1U) && !rd(b, out + BALDUR_DPU_INTF_TIMING_EN)) {
				stopped = true;
				break;
			}
			fc = next;
		}
		pending = rd(b, ctl + BALDUR_DPU_CTL_FLUSH);
		if (!stopped || pending) {
			// Do not overwrite a live surface or hide an unretired commit.
			// Return each DMA to its original clock policy. The two scanout slots
			// remain reserved, and no subsequent begin can reuse the route.
			const uint32_t badClock = restoreClocks(b);
			state.clockHeld = false;
			state.failed = true;
			baldur_boot_log("BALDUR-DP: DPU gen=%u restore=0 stopped=%u status=%x frame=%u flush=%x badclk=%x\n",
			                state.generation, (unsigned)stopped, status, fc, pending, badClock);
			return;
		}
		for (unsigned i = state.count; i > 0; --i) {
			const Word &w = state.words[i - 1U];
			wr(b, w.off, w.saved);
		}
		// R42 left 0x81020400 pending: a stopped INTF0 no longer supplies
		// the video edge. Follow Linux dpu_encoder_helper_phys_cleanup()
		// for DPU >= 5: flush the disconnected CTL, then trigger START
		// on that CTL only. Neither command is used to clear a pending bit.
		const uint32_t owners = rd(b, ctl + BALDUR_DPU_CTL_INTF_ACTIVE) |
		                        rd(b, ctl + BALDUR_DPU_CTL_PIPE_ACTIVE) |
		                        rd(b, ctl + BALDUR_DPU_CTL_FETCH_ACTIVE) |
		                        rd(b, ctl + BALDUR_DPU_CTL_LAYER_ACTIVE) |
		                        (state.split ? rd(b, ctl + mergeActive) : 0U) |
		                        (state.dsc ? rd(b, ctl + BALDUR_DPU_CTL_DSC_ACTIVE) : 0U);
		if (!owners && (rd(b, out + BALDUR_DPU_INTF_MUX) & 15U) == 15U) {
			commitRoute(b);
			wr(b, ctl + BALDUR_DPU_CTL_START, 1U);
			for (unsigned i = 0; i < 50; ++i) {
				pending = rd(b, ctl + BALDUR_DPU_CTL_FLUSH);
				if (!pending) break;
				IOSleep(1);
			}
			pending = rd(b, ctl + BALDUR_DPU_CTL_FLUSH);
			cleaned = !pending;
		}
		baldur_boot_log("BALDUR-DP: DPU gen=%u cleanup ctl1 owners=%x status=%x start=%x flush=%x\n",
		                state.generation, owners, status, rd(b, ctl + BALDUR_DPU_CTL_START), pending);
		if (cleaned) {
			if (state.split) {
				wr(b, ctl + mergeFlush, state.savedMergeFlush);
				if (rd(b, ctl + mergeFlush) != state.savedMergeFlush) {
					++bad;
					firstBad = ctl + mergeFlush;
				}
			}
			if (state.dsc) {
				wr(b, ctl + BALDUR_DPU_CTL_DSC_FLUSH, state.savedDscFlush);
				if (rd(b, ctl + BALDUR_DPU_CTL_DSC_FLUSH) != state.savedDscFlush) {
					if (!bad) firstBad = ctl + BALDUR_DPU_CTL_DSC_FLUSH;
					++bad;
				}
			}
			wr(b, ctl + BALDUR_DPU_CTL_INTF_FLUSH, state.intfFlush);
			if (rd(b, ctl + BALDUR_DPU_CTL_INTF_FLUSH) != state.intfFlush) {
				if (!bad) firstBad = ctl + BALDUR_DPU_CTL_INTF_FLUSH;
				++bad;
			}
		}
		if (rd(b, out + BALDUR_DPU_INTF_TIMING_EN)) { ++bad; firstBad = out; }
		for (unsigned i = 0; i < state.count; ++i) {
			const Word &w = state.words[i];
			if (rd(b, w.off) != w.saved) {
				if (!bad) firstBad = w.off;
				++bad;
			}
		}
	}
	const uint32_t badClock = restoreClocks(b);
	if (badClock) { if (!bad) firstBad = badClock; ++bad; }
	// On standby the panel check and route census are unavailable.
	// A stopped INTF0 with verified register/flush restore may be checked
	// again on wake. Never clear an actual teardown failure on wake.
	const bool restored = cleaned && !bad && !pending;
	const bool panel = panelReady();
	const bool clean = restored && panel && routeIdle(state.generation, state.split);
	if (restored && !clean)
		baldur_boot_log("BALDUR-DP: DPU gen=%u restore verified, panel/route recheck deferred\n", state.generation);
	baldur_boot_log("BALDUR-DP: DPU gen=%u restore=%u words=%u diff=%u first=%x flush=%x panel=%u\n",
	                state.generation, (unsigned)clean, state.programmed ? state.count : 0U,
	                bad, firstBad, pending, (unsigned)panel);
	baldur_boot_log("BALDUR-DP: DPU gen=%u latched=%u under_samples=%u\n",
	                state.generation, state.latches, state.underruns);
	state = {};
	// begin() always checks the panel and re-scans all CTL owners.
	state.failed = !restored;
}
