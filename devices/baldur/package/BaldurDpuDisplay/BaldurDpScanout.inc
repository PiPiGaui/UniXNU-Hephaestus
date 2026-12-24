// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB323FU isolated DP0 scanout. RGB888 link, single pixel/clock.
// Kaanapali routing and timing based on UniXNU-iceland ed9dc17
// package/IcelandDpuDirect.cpp (dpoComputeTiming, dpoStart, dpoOff) and
// Linux msm/dpu1 dpu_hw_{ctl,intf,sspp_v13}.c. Included by BaldurDpu13.cpp.
//
// Only the serialized DP probe can enter this code. It owns the HPD generation,
// PIXEL0 and MDSS clocks through rollback. It has already filled both slots.
// Nothing below votes clocks outside DMA2, switches the SMMU, enables an IRQ,
// changes the DSI path, or publishes an external framebuffer.
#include "../BaldurUsbDp/BaldurDpVideo.h"
namespace {
namespace dpTrial {
constexpr uint32_t dma = BALDUR_DPU_DMA0 + 2U * BALDUR_DPU_DMA_STEP;
constexpr uint32_t rec = dma + BALDUR_DPU_DMA_REC0;
constexpr uint32_t lm = BALDUR_DPU_LM0 + 4U * BALDUR_DPU_LM_STEP;
constexpr uint32_t ctl = BALDUR_DPU_CTL_BASE + BALDUR_DPU_CTL_STEP;
constexpr uint32_t out = BALDUR_DPU_INTF0_BASE;
constexpr uint32_t frame = out + BALDUR_DPU_INTF_FRAME_COUNT;
constexpr uint32_t dmaFlush = 1U << 24; // DMA2, not DMA0/1 + 2
constexpr uint32_t routeFlush = dmaFlush | (1U << 10) | BALDUR_DPU_FLUSH_CTL |
                                BALDUR_DPU_FLUSH_INTF_SUMMARY;
constexpr uint32_t slotPa[2] = { BALDUR_DPU_OVERLAY_FIRST,
                                 BALDUR_DPU_OVERLAY_FIRST + BALDUR_DPU_OVERLAY_SLOT_BYTES };
static_assert(baldurVideo::modes[baldurVideo::HD].valid(BALDUR_DPU_OVERLAY_SLOT_BYTES) &&
              baldurVideo::modes[baldurVideo::FHD].valid(BALDUR_DPU_OVERLAY_SLOT_BYTES) &&
              baldurVideo::modes[baldurVideo::Fast].valid(BALDUR_DPU_OVERLAY_SLOT_BYTES) &&
              baldurVideo::modes[baldurVideo::QHD].valid(BALDUR_DPU_OVERLAY_SLOT_BYTES),
              "DP slot, stride, bandwidth or clock");
static_assert(dma == 0xAA000U && lm == 0x124000U && ctl == 0x21000U && out == 0x18E000U,
              "Kaanapali DMA2/LM4/CTL1/INTF0");
static_assert(slotPa[0] >= BALDUR_SPLASH_FB_PA + BALDUR_PANEL_STRIDE * BALDUR_PANEL_HEIGHT &&
              uint64_t(slotPa[1]) + BALDUR_DPU_OVERLAY_SLOT_BYTES <= BALDUR_SPLASH_FB_PA + BALDUR_SPLASH_FB_SIZE,
              "DP scanout must fit outside the internal splash image");

struct Word { uint32_t off, saved, value; };
struct Trial {
	Word words[72];
	unsigned count, mode;
	uint32_t generation, clock, intfFlush, slot, latches, underruns;
	bool clockHeld, programmed, running, failed;
};
static Trial state = {};

bool panelReady()
{
	// Mode 1 never attaches the overlay writer. Require exactly the R41
	// split layout and revalidate the live SMMU bypass and both VIG routes.
	return __atomic_load_n(&gOverlayMode, __ATOMIC_ACQUIRE) == 1U &&
	       !gDpu.live && gDpu.ctlIdx == 0 && !gOv.lock && !gOv.mask && !gOv.touched &&
	       gOv.status && !strcmp(gOv.status, "split") &&
	       !__atomic_load_n(&native_external_display_active, __ATOMIC_ACQUIRE) &&
	       !__atomic_load_n(&gIrq.extWanted, __ATOMIC_ACQUIRE) &&
	       !__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) && !overlayCheck();
}

// The journal contains configuration only. The timing-engine enable, clock
// force bit and self-clearing flush commands have distinct lifetimes.
bool prepare(uintptr_t b)
{
	const uint32_t vig = kVigRec0[0] - BALDUR_DPU_DMA_REC0;
	const auto &v = baldurVideo::modes[state.mode];
	const unsigned width = v.t.width, height = v.t.height;
	const unsigned size = (height << 16) | width, plane = (height << 16) | v.planeWidth;
	// Linux mdp_format.c and dpu_hw_sspp.c: tightly packed RGB888
	// (B,G,R in memory), or R45 XRGB8888. No alpha blending or scaling.
	const bool packed = v.bpp == 3U;
	const uint32_t values[] = {
		0U, rd(b, vig + 0x28U), rd(b, vig + 0x2CU), rd(b, vig + 0x30U),
		rd(b, vig + 0x34U), rd(b, vig + 0x38U),
		packed ? 0x2243FU : 0x236FFU, packed ? 0x020001U : 0x03020001U,
		1U << 31, plane, 0U, plane, (width - v.planeWidth) / 2U,
		0U, 0U, 0U, 0U, slotPa[0], 0U, 0U, 0U, v.pitch(), 0U, rd(b, kVigRec0[0] + 0x78U)
	};
	static_assert(sizeof(values) == kDmaWords * sizeof(uint32_t), "DMA2 register count");
	const unsigned ht = v.ht(), vt = v.vt(), x = v.x(), y = v.y();
	const unsigned dh = ((x + width - 1U) << 16) | x;
	const unsigned vs = y * ht + x, ve = (y + height) * ht - 1U - v.t.h_front_porch;
	const uint32_t mux = rd(b, out + BALDUR_DPU_INTF_MUX);
	const uint32_t cfg = rd(b, out + BALDUR_DPU_INTF_CONFIG);
	const uint32_t op = rd(b, lm);
	if ((mux & 15U) != 15U || mux == ~0U || cfg == ~0U || op == ~0U) return false;
	struct Setting { uint32_t off, value; };
	const Setting pipe[] = {
		{lm, op & ~(1U << 31)}, {lm + BALDUR_DPU_LM_SIZE, size},
		{lm + BALDUR_DPU_LM_BG, BALDUR_DPU_LM_EMPTY}, {lm + 0x1CU, 0}, {lm + 0x20U, 0},
		{lm + 0x40U, 0x100U}, {lm + 0x44U, 0xC002U}, {lm + 0x48U, 0x03FF0000U},
		{out + 0x08U, (ht << 16) | v.t.h_sync_width}, {out + 0x0CU, vt * ht}, {out + 0x14U, v.t.v_sync_width * ht},
		{out + 0x3CU, dh}, {out + 0x1CU, vs}, {out + 0x24U, ve}, {out + 0x40U, dh},
		{out + 0x2CU, vs}, {out + 0x34U, vs + height * ht - 1U},
		{out + 0x44U, 0}, {out + 0x48U, 0xFFU}, {out + 0x4CU, 0}, {out + 0x50U, v.polarity()},
		{out + 0xA8U, 3}, {out + BALDUR_DPU_INTF_CONFIG, (cfg & ~(1U << 31)) | (3U << 29)},
		{out + 0x90U, 0x213FU}, {out + 0x60U, 0x10U}, {out + 0x64U, dh}, {out + 0x68U, 0},
		{out + BALDUR_DPU_INTF_MUX, (mux & ~15U) | 4U},
		{ctl + BALDUR_DPU_CTL_TOP, 0xF0000000U}, {ctl + BALDUR_DPU_CTL_INTF_ACTIVE, 1},
		{ctl + BALDUR_DPU_CTL_FETCH_ACTIVE, 4}, {ctl + BALDUR_DPU_CTL_PIPE_ACTIVE, 4},
		{ctl + BALDUR_DPU_CTL_LAYER_ACTIVE, 16}
	};
	static_assert(kDmaWords + BALDUR_DPU_LM_STAGES - 1 + sizeof(pipe) / sizeof(Setting)
	              <= sizeof(state.words) / sizeof(Word), "DP journal capacity");
	const auto save = [b](uint32_t off, uint32_t value) {
		state.words[state.count++] = {off, rd(b, off), value};
	};
	for (unsigned i = 0; i < kDmaWords; ++i) save(dma + kDmaRegs[i], values[i]);
	for (unsigned i = 1; i < BALDUR_DPU_LM_STAGES; ++i) {
		save(lm + BALDUR_DPU_LM_STAGE0 + BALDUR_DPU_LM_SRC + i * BALDUR_DPU_LM_STAGE_STEP,
		     BALDUR_DPU_LM_EMPTY);
	}
	for (const auto &s : pipe) save(s.off, s.value);
	return true;
}

void commitRoute(uintptr_t b)
{
	wr(b, ctl + BALDUR_DPU_CTL_INTF_FLUSH, 1U);
	wr(b, ctl + BALDUR_DPU_CTL_FLUSH, routeFlush);
}

bool active(uintptr_t b)
{
	return rd(b, ctl + BALDUR_DPU_CTL_INTF_ACTIVE) == 1U &&
	       rd(b, ctl + BALDUR_DPU_CTL_PIPE_ACTIVE) == 4U &&
	       rd(b, ctl + BALDUR_DPU_CTL_FETCH_ACTIVE) == 4U &&
	       rd(b, ctl + BALDUR_DPU_CTL_LAYER_ACTIVE) == 16U &&
	       rd(b, out + BALDUR_DPU_INTF_TIMING_EN) == 1U &&
	       (rd(b, out + BALDUR_DPU_INTF_MUX) & 15U) == 4U &&
	       rd(b, rec + BALDUR_DPU_REC_STRIDE) == baldurVideo::modes[state.mode].pitch();
}

bool latched(uintptr_t b, unsigned slot, uint32_t first)
{
	uint32_t fc = first, pending = 0, addr = 0;
	bool ok = false;
	const char *why = "sleep";
	for (unsigned i = 0; i < 75; ++i) {
		IOSleep(1);
		if (__atomic_load_n(&gIrq.sleeping, __ATOMIC_ACQUIRE)) { why = "sleep"; break; }
		pending = rd(b, ctl + BALDUR_DPU_CTL_FLUSH);
		fc = rd(b, frame);
		if (pending) { why = "flush"; continue; }
		if (fc == first) { why = "frame"; continue; }
		if (!active(b)) { why = "route"; break; }
		if (!panelReady()) { why = "panel"; break; }
		addr = rd(b, rec + BALDUR_DPU_REC_CURRENT_ADDR);
		if (addr == slotPa[slot]) {
			ok = true;
			break;
		}
		why = "address";
	}
	const bool under = !!(rd(b, BALDUR_DPU_MDP_INTR_STATUS) & BALDUR_DPU_IRQ_INTF0_UNDERRUN);
	if (ok) ++state.latches;
	if (under) ++state.underruns;
	if (!ok || state.latches <= 10U || !(state.latches % 60U) || (under && state.underruns == 1U))
		baldur_boot_log("BALDUR-DP: DPU gen=%u slot=%u %s%s frame=%u->%u flush=%x current=%x under=%u\n",
	                state.generation, slot, ok ? "latched" : "failed-", ok ? "" : why, first, fc, pending, addr,
	                (unsigned)under);
	state.running = ok;
	if (ok) state.slot = slot;
	return ok;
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
	    __atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) ||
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

extern "C" bool
baldur_dpu_dp_begin(uint32_t generation, unsigned mode)
{
	using namespace dpTrial;
	if (mode >= baldurVideo::Count || baldurVideo::modes[mode].patternOnly() ||
	    state.clockHeld || state.failed || !dpRouteCandidate(generation) || !panelReady()) {
		baldur_boot_log("BALDUR-DP: DPU gen=%u refused route/panel/owner\n", generation);
		return false;
	}
	const uintptr_t b = gDpu.mdss.va;
	// CTL1 must not be running a merge, compression, writeback or CDM job.
	if (rd(b, ctl + 0xE4U) || rd(b, ctl + 0xE8U) || rd(b, ctl + 0xECU) ||
	    rd(b, ctl + 0xF0U) || rd(b, ctl + 0xF8U)) {
		baldur_boot_log("BALDUR-DP: DPU gen=%u refused nonempty CTL1\n", generation);
		return false;
	}
	state.generation = generation;
	state.mode = mode;
	state.intfFlush = rd(b, ctl + BALDUR_DPU_CTL_INTF_FLUSH);
	// Linux dpu_hw_sspp_setup_clk_force_ctrl_v13: CMN_CLK_CTRL, bit 0.
	// Keep DMA2 clocked until the last readback, even after removing its route.
	state.clock = rd(b, dma);
	if ((state.clock & 1U) || state.intfFlush > 1U) {
		baldur_boot_log("BALDUR-DP: DPU gen=%u refused dma2clk=%x intfFlush=%x\n",
		                generation, state.clock, state.intfFlush);
		return false;
	}
	state.clockHeld = true;
	wr(b, dma, state.clock | 1U);
	if (rd(b, dma) != (state.clock | 1U) || !prepare(b) ||
	    !panelReady() || !dpRouteCandidate(generation)) {
		baldur_boot_log("BALDUR-DP: DPU gen=%u failed preflight\n", generation);
		baldur_dpu_dp_end();
		return false;
	}
	state.programmed = true;
	for (unsigned i = 0; i < state.count; ++i) {
		const Word &w = state.words[i];
		wr(b, w.off, w.value);
	}
	const uint32_t first = rd(b, frame);
	commitRoute(b);
	wr(b, out + BALDUR_DPU_INTF_TIMING_EN, 1U);
	if (latched(b, 0, first)) return true;
	baldur_dpu_dp_end();
	return false;
}

extern "C" bool
baldur_dpu_dp_flip(uint32_t slot)
{
	using namespace dpTrial;
	if (!state.running || slot > 1 || slot == state.slot) return false;
	const uintptr_t b = gDpu.mdss.va;
	if (!panelReady() || !active(b) || rd(b, ctl + BALDUR_DPU_CTL_FLUSH) ||
	    rd(b, rec + BALDUR_DPU_REC_CURRENT_ADDR) != slotPa[state.slot]) {
		state.running = false;
		baldur_boot_log("BALDUR-DP: DPU gen=%u flip refused (route changed)\n", state.generation);
		return false;
	}
	const uint32_t first = rd(b, frame);
	wr(b, rec + BALDUR_DPU_REC_ADDR, slotPa[slot]);
	wr(b, ctl + BALDUR_DPU_CTL_FLUSH, dmaFlush);
	return latched(b, slot, first);
}

extern "C" void
baldur_dpu_dp_end(void)
{
	using namespace dpTrial;
	if (!state.clockHeld) return;
	state.running = false;
	const uintptr_t b = gDpu.mdss.va;
	uint32_t bad = 0, firstBad = 0, pending = 0;
	bool cleaned = !state.programmed;
	if (state.programmed) {
		// The DP worker pushes idle before normal teardown. Still unwind
		// on loss of HPD or a failed first latch, while PIXEL0 is available.
		// Give a late frame its final chance while video edges still exist.
		for (unsigned i = 0; i < 40 && rd(b, ctl + BALDUR_DPU_CTL_FLUSH); ++i)
			IOSleep(1);
		wr(b, out + BALDUR_DPU_INTF_TIMING_EN, 0U);
		// TIMING_EN is shadowed. Wait for both the live DPU13 enable bit
		// and a stationary frame counter before undoing DMA addresses.
		uint32_t fc = rd(b, frame);
		uint32_t status = 0;
		bool stopped = false;
		for (unsigned i = 0; i < 3; ++i) {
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
			// Return DMA2 to its original clock policy. The two scanout slots
			// remain reserved, and no subsequent begin can reuse the route.
			wr(b, dma, state.clock);
			state.clockHeld = false;
			state.failed = true;
			baldur_boot_log("BALDUR-DP: DPU gen=%u restore=0 stopped=%u status=%x frame=%u flush=%x clk=%x\n",
			                state.generation, (unsigned)stopped, status, fc, pending, rd(b, dma));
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
		                        rd(b, ctl + BALDUR_DPU_CTL_LAYER_ACTIVE);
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
			wr(b, ctl + BALDUR_DPU_CTL_INTF_FLUSH, state.intfFlush);
			if (rd(b, ctl + BALDUR_DPU_CTL_INTF_FLUSH) != state.intfFlush) {
				++bad;
				firstBad = ctl + BALDUR_DPU_CTL_INTF_FLUSH;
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
	wr(b, dma, state.clock);
	if (rd(b, dma) != state.clock) { if (!bad) firstBad = dma; ++bad; }
	// On standby the panel check and route census are unavailable.
	// A stopped INTF0 with verified register/flush restore may be checked
	// again on wake. Never clear an actual teardown failure on wake.
	const bool restored = cleaned && !bad && !pending;
	const bool panel = panelReady();
	const bool clean = restored && panel && dpRouteCandidate(state.generation);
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
