/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* AuxProbe member definitions for dp=2 tb-tpg=1. DP P0 supplies the pixels,
 * independent of the DPU and the internal DSI scanout. Register layout
 * from SM8850 dispcc-kaanapali, msm DP and IcelandDp S3. */
	static constexpr uint32_t patRcg = 0x8218U, patBranch = 0x806cU;
	uint32_t patOldClock[4], patSaved[32];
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
		// HBR/HBR2 use 1350 MHz. RCG N encodes ~(N-M), D encodes ~N.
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
		const bool four = hbrLanes == 4U, hbr = hbrRate == 0x0aU;
		struct Word { bool pixel; uint8_t offset; uint32_t value; };
		const Word words[] = {
			{false, 0x00, 3U << 23}, {false, 0x2c, 0x21},
			{false, 0x1c, (vt << 16) | ht}, {false, 0x20, (y << 16) | x},
			{false, 0x24, sync}, {false, 0x28, (t.height << 16) | t.width},
			{true, 0x14, 0}, /* single pixel per clock */
			{false, 0x10, v.mvid}, {false, 0x18, hbr ? 100U * 327U : v.nvid},
			{true, 0x7c, 0}, /* no DSC */
			{false, 0x30, !four ? v.boundary : hbr ? 0x1f000eU : 0x370009U},
			{false, 0x4c, four && !hbr ? 39U : v.tuMinusOne},
			{false, 0x34, four && !hbr ? 0x310011U : v.boundary2},
			{true, 0x18, (ht << 16) | t.h_sync_width}, {true, 0x1c, vt * ht}, {true, 0x24, t.v_sync_width * ht},
			{true, 0x20, 0}, {true, 0x28, 0},
			{true, 0x4c, ((x + t.width - 1U) << 16) | x}, {true, 0x50, 0},
			{true, 0x2c, y * ht + x}, {true, 0x34, (y + t.height) * ht - t.h_front_porch - 1U},
			{true, 0x30, 0}, {true, 0x38, 0}, {true, 0x3c, 0}, {true, 0x40, 0},
			{true, 0x44, 0}, {true, 0x48, 0}, {true, 0x58, 0}, {true, 0x64, 5}
		};
		constexpr unsigned count = sizeof(words) / sizeof(words[0]);
		static_assert(count <= sizeof(patSaved) / sizeof(patSaved[0]), "pattern register snapshot");
		for (unsigned n = 0; n < count; ++n) {
			const unsigned i = restore ? count - 1U - n : n;
			const Word &w = words[i];
			const uintptr_t base = w.pixel ? p0 : link;
			uint32_t value = patSaved[i];
			if (!restore) {
				const uint32_t old = patSaved[i] = rd32(base, w.offset);
				value = w.value;
				if (i == 0) value |= old;
				if (i == 1) value |= old & ~0xffU;
				if (w.pixel && w.offset == 0x14) value = old & ~0x10U;
			} else if (i == 0) {
				/* LINK_CTRL was captured after training enabled the link.
				 * The caller restores its actual pre-training value. */
				continue;
			}
			wr32(base, w.offset, value);
		}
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
		patConfigured = true;
		// Direct scanout must supply the first video after training.
		if (direct) return current() && patClocked();
		(void)patAck(1U);
		wr32(p0, 0x60, 0x100U); /* checkered rectangles */
		wr32(p0, 0, 1U);        /* BIST */
		wr32(p0, 0x10, 1U);     /* timing engine */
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
		                (unsigned)event, ready, rate == 0x0aU ? "HBR" : "HBR2", lanes);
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
		for (unsigned i = 0; !idle && i < 35; ++i) {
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
		wr32(p0, 0x10, 0);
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
		if (patConfigured && patClocked()) patTiming(true);
		patConfigured = false;
		/* Switch back while the PHY clock still runs, then release PIXEL0. */
		for (unsigned i = 4; i; --i) wr32(cc, patRcg + i * 4, patOldClock[i - 1]);
		wr32(cc, patRcg, rd32(cc, patRcg) | 1U);
		if (!waitMask(cc, patRcg, 1, 0, 1000, 5))
			baldur_boot_log("BALDUR-DP: PIXEL0 restore timeout\n");
		wr32(cc, patBranch, rd32(cc, patBranch) & ~1U);
		patClockOwned = false;
	}
