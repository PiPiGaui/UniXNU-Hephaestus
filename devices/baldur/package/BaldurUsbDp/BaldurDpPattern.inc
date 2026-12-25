/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* AuxProbe member definitions for dp=2 tb-tpg=1. DP P0 supplies the pixels,
 * independent of the DPU and the internal DSI scanout. Register layout
 * from SM8850 dispcc-kaanapali, msm DP and IcelandDp S3. */
	static constexpr uint32_t patRcg = 0x8218U, patBranch = 0x806cU;
	uint32_t patOldClock[4], patSaved[36];
	bool patClockOwned, patConfigured;

	bool patClocked() const
	{
		return linkClocked() && (rd32(cc, patBranch) & (kClockOff | 1U)) == 1U;
	}

	/* DP_INTR_STATUS2 has adjacent status, ack and enable bits. */
	bool patAck(uint32_t bit)
	{
		const uint32_t v = rd32(dp, 0x24U);
		if (!(v & bit)) return false;
		wr32(dp, 0x24U, (v & (0x249U << 2)) | (bit << 1));
		return true;
	}

	bool patPixelClock()
	{
		// HBR through HBR3 use 1350 MHz. RCG N encodes ~(N-M), D encodes ~N.
		const auto &v = video();
		const uint32_t cb = rd32(cc, patBranch);
		if ((cb & 1U) || !waitMask(cc, patRcg, 1U, 0U, 100U, 5U)) return false;
		patClockOwned = true;
		for (unsigned i = 0; i < 4; ++i) patOldClock[i] = rd32(cc, patRcg + 4 + i * 4);
		const uint32_t cfg = (patOldClock[0] & ~0x371fU) | 0x2201U;
		wr32(cc, patRcg + 8, (patOldClock[1] & 0xffff0000U) | v.m);
		wr32(cc, patRcg + 12, (patOldClock[2] & 0xffff0000U) | (0xffffU - (v.n - v.m)));
		wr32(cc, patRcg + 16, (patOldClock[3] & 0xffff0000U) | (0xffffU - v.n));
		wr32(cc, patRcg + 4, cfg);
		wr32(cc, patRcg, rd32(cc, patRcg) | 1U);
		/* An idle RCG can defer UPDATE until its branch is requested. */
		wr32(cc, patBranch, cb | 1U);
		return waitMask(cc, patBranch, kClockOff, 0, 500, 5) &&
		       waitMask(cc, patRcg, 1, 0, 1000, 5) && patClocked() &&
		       (rd32(cc, patRcg + 4) & 0x371fU) == 0x2201U;
	}

	void patTiming(bool restore)
	{
		const auto &v = video();
		const auto &t = v.t;
		const unsigned ht = v.ht(), vt = v.vt(), x = v.x(), y = v.y();
		const uint32_t sync = (t.v_sync_width << 16) | t.h_sync_width |
		                      (!t.vsync_pos ? 1U << 31 : 0U) | (!t.hsync_pos ? 1U << 15 : 0U);
		// Retain the R41 four-lane fallbacks for the isolated FHD test.
		const bool four = hbrLanes == 4U && !quad, hbr = hbrRate == 0x0aU;
		// SM8850 dp_panel_tpg_config and ShengDp.cpp halve active
		// samples only. Test half blanking separately with identical MSA.
		const unsigned active = quad ? t.width / 2U : t.width;
		const unsigned div = halfBlank ? 2U : 1U;
		const unsigned left = x / div, right = t.h_front_porch / div;
		const unsigned period = left + active + right;
		struct Word { bool pixel; uint8_t offset; uint32_t value; };
		const Word words[] = {
			{false, 0x00, 3U << 23}, {false, 0x2c, (v.depth() == 6U && !dscActive) ? 1U : 0x21U},
			{false, 0x1c, (vt << 16) | ht}, {false, 0x20, (y << 16) | x},
			{false, 0x24, sync}, {false, 0x28, (t.height << 16) | t.width},
			{true, 0x14, quad ? 0x10U : 0U}, /* DATABUS_WIDEN */
			{false, 0x10, v.mvid}, {false, 0x18, hbr ? 100U * 327U : v.nvid},
			{true, 0x7c, dscActive ? BALDUR_DP_P0_DSC_DTO_3TO1 : 0U}, /* DSC DTO (3:1 when opt-in DSC active) */
			{false, 0x30, !four ? v.boundary : hbr ? 0x1f000eU : 0x370009U},
			{false, 0x4c, four && !hbr ? 39U : v.tuMinusOne},
			{false, 0x34, four && !hbr ? 0x310011U : v.boundary2},
			{true, 0x18, (period << 16) | (t.h_sync_width / div)}, {true, 0x1c, vt * period},
			{true, 0x24, t.v_sync_width * period},
			{true, 0x20, 0}, {true, 0x28, 0},
			{true, 0x4c, ((left + active - 1U) << 16) | left}, {true, 0x50, 0},
			{true, 0x2c, y * period + left}, {true, 0x34, (y + t.height) * period - right - 1U},
			{true, 0x30, 0}, {true, 0x38, 0}, {true, 0x3c, 0}, {true, 0x40, 0},
			{true, 0x44, 0}, {true, 0x48, 0}, {true, 0x58, 0}, {true, 0x64, 5},
			// Four-lane SST only. Keep RGB8 test pixels, set output depth on LINK.
			{true, 0x88, 0}, {false, 0x44, 5}, {true, 0x10, 0x100}
		};
		constexpr unsigned count = sizeof(words) / sizeof(words[0]);
		static_assert(count <= sizeof(patSaved) / sizeof(patSaved[0]), "pattern register snapshot");
		for (unsigned n = 0; n < count; ++n) {
			const unsigned i = restore ? count - 1U - n : n;
			const Word &w = words[i];
			if (!quad && i >= count - 3U) continue;
			const uintptr_t base = w.pixel ? p0 : link;
			uint32_t value = patSaved[i];
			if (!restore) {
				const uint32_t old = patSaved[i] = rd32(base, w.offset);
				value = w.value;
				if (i == 0) value = quad ? old & ~(3U << 23) : old | value;
				if (!w.pixel && w.offset == 0x44) value |= old & 0xfe0U;
				if (w.pixel && w.offset == 0x10) value |= old;
				if (i == 1) value |= old & ~0xffU;
				if (w.pixel && w.offset == 0x14) value |= old & ~0x10U;
			} else if (i == 0) {
				/* LINK_CTRL was captured after training enabled the link.
				 * The caller restores its actual pre-training value. */
				continue;
			}
			wr32(base, w.offset, value);
		}
	}

	// FRAME_END is a sticky status bit, not a frame counter. Sample
	// frequently for a short window and report raw intervals (scheduler
	// delays can only hide edges). Sink RX and monitor OSD are separate.
	void samplePattern()
	{
		constexpr uint32_t end = 1U << 6;
		const uint64_t start = dpMirror::nowUs();
		uint64_t first = 0, last = 0;
		unsigned edges = 0;
		(void)patAck(end);
		while (current() && patClocked() && edges < 33U && dpMirror::nowUs() - start < 650000ULL) {
			if (patAck(end)) {
				last = dpMirror::nowUs();
				if (!edges++) first = last;
			}
			IOSleep(1);
		}
		baldur_boot_log("BALDUR-DP: P0 kHz=%u rgb=%u wide=%u halfblank=%u edges=%u span_us=%u\n",
		                video().t.pclk_khz, video().depth(), unsigned(quad), unsigned(halfBlank),
		                edges, unsigned(last - first));
	}

	bool startPattern(unsigned lanes, unsigned rate, bool direct = false)
	{
		if (lanes != hbrLanes || rate != hbrRate || !current() || !linkClocked() || !p0 || patClockOwned)
			return false;
		if (!patPixelClock()) {
			baldur_boot_log("BALDUR-DP: PIXEL0 unavailable cmd=%x cb=%x\n",
			                rd32(cc, patRcg), rd32(cc, patBranch));
			return false;
		}
		if (!current() || !patClocked() || (rd32(p0, 0x10) & 1U) ||
		    (rd32(p0, 0) & 1U) || rd32(p0, 0x60)) return false;
		patTiming(false);
		if (dscActive) {
			uint8_t pps[128];
			uint32_t sdpHdr[2], sdpBody[32];
			if (baldur_dp_dsc_build_pps_8bpc_8bpp(pps, uint16_t(video().t.width),
			                                      uint16_t(video().t.height),
			                                      uint16_t(video().t.width / 4U), 108U)) {
				baldur_dp_dsc_pack_sdp(pps, sdpHdr, sdpBody);
				wr32(link, BALDUR_DP_PPS_SDP_HEADER0, sdpHdr[0]);
				wr32(link, BALDUR_DP_PPS_SDP_HEADER1, sdpHdr[1]);
				for (unsigned i = 0U; i < 32U; ++i) {
					wr32(link, BALDUR_DP_PPS_SDP_BODY0 + 4U * i, sdpBody[i]);
				}
				wr32(link, BALDUR_DP_COMPRESSION_MODE_CTRL, 0x00000017U);
				(void)put(BALDUR_DPCD_DSC_ENABLE, 0x01U);
				baldur_boot_log("BALDUR-DP: opt-in DSC 1.2 8-bpc 4-slice PPS SDP armed\n");
			} else {
				dscActive = false;
			}
		}
		patConfigured = true;
		// Direct scanout must supply the first video after training.
		if (direct) return current() && patClocked();
		(void)patAck(1U);
		wr32(p0, 0x60, 0x100U); /* checkered rectangles */
		wr32(p0, 0, 1U);        /* BIST */
		wr32(p0, 0x10, quad ? rd32(p0, 0x10) | 1U : 1U); /* timing engine */
		wr32(link, 4, 0x80U);   /* SEND_VIDEO */
		bool event = false;
		uint32_t ready = 0;
		for (unsigned i = 0; i < 500 && current() && patClocked(); ++i) {
			event |= patAck(1U);
			ready = rd32(link, 0x40);
			if (event && (ready & 1U)) break;
			IOSleep(1);
		}
		baldur_boot_log("BALDUR-DP: TPG %ux%u@%u event=%u mainlink=%x %sx%u\n",
		                video().t.width, video().t.height, video().t.refresh_hz,
		                (unsigned)event, ready, rate == 0x1eU ? "HBR3" : rate == 0x0aU ? "HBR" : "HBR2", lanes);
		if (event && (ready & 1U) && video().patternOnly() && current() && patClocked()) {
			samplePattern();
			if (!current() || !patClocked()) return false;
			ready = rd32(link, 0x40);
		}
		return event && (ready & 1U) && current() && patClocked();
	}

	// PUSH_IDLE finishes the current frame. Keep the old pixel source live
	// until IDLE_PATTERN_SENT, and acknowledge only our own status bits.
	bool pushIdle()
	{
		if (!patClocked()) return false;
		const uint32_t ready = rd32(link, 0x40);
		if (!(ready & 1U)) return false;
		(void)patAck(8U);
		wr32(link, 4, 0x100U);
		bool idle = patAck(8U);
		const unsigned limit = video().t.refresh_hz < 60U ? 70U : 35U;
		for (unsigned i = 0; !idle && i < limit; ++i) {
			IOSleep(1);
			if (!patClocked()) return false;
			idle = patAck(8U);
		}
		baldur_boot_log("BALDUR-DP: TPG idle %s mainlink=%x->%x intr2=%x\n",
		                idle ? "sent" : "timeout", ready, rd32(link, 0x40), rd32(dp, 0x24));
		return idle;
	}

	void disablePattern()
	{
		wr32(p0, 0x60, 0);
		wr32(p0, 0, 0);
		wr32(p0, 0x10, quad ? rd32(p0, 0x10) & ~1U : 0U);
	}

	void stopPattern()
	{
		if (!patClockOwned || !patConfigured || !patClocked()) return;
		(void)pushIdle();
		if (patClocked()) disablePattern();
	}

	/* Called after the controller reset, with LINK and PIXEL0 still on. */
	void restorePattern()
	{
		if (!patClockOwned) return;
		if (patConfigured && patClocked()) {
			if (dscActive) wr32(link, BALDUR_DP_COMPRESSION_MODE_CTRL, 0U);
			patTiming(true);
		}
		patConfigured = false;
		if (dispAhbLive()) {
			/* Switch back while the PHY clock still runs, then release PIXEL0. */
			for (unsigned i = 4; i; --i) wr32(cc, patRcg + i * 4, patOldClock[i - 1]);
			wr32(cc, patRcg, rd32(cc, patRcg) | 1U);
			if (!waitMask(cc, patRcg, 1, 0, 1000, 5))
				baldur_boot_log("BALDUR-DP: PIXEL0 restore timeout\n");
			wr32(cc, patBranch, rd32(cc, patBranch) & ~1U);
		}
		patClockOwned = false;
	}
