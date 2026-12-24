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
		/* HBR and HBR2 VCO_DIV = 1350 MHz. Full-width RGB888 requires 148.5 MHz,
		 * M/N = 11/100. RCG N encodes ~(N-M) and D encodes ~N. */
		const uint32_t cb = rd32(cc, patBranch);
		if ((cb & 1U) || !waitMask(cc, patRcg, 1U, 0U, 100U, 5U)) return false;
		patClockOwned = true;
		for (unsigned i = 0; i < 4; ++i) patOldClock[i] = rd32(cc, patRcg + 4 + i * 4);
		const uint32_t cfg = (patOldClock[0] & ~0x371fU) | 0x2201U;
		wr32(cc, patRcg + 8, (patOldClock[1] & 0xffff0000U) | 11U);
		wr32(cc, patRcg + 12, (patOldClock[2] & 0xffff0000U) | (0xffffU - 89U));
		wr32(cc, patRcg + 16, (patOldClock[3] & 0xffff0000U) | (0xffffU - 100U));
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
		/* CTA VIC 16, positive sync. MVID/NVID = 148500 / link symbol kHz.
		 * Linux TU rows recorded in IcelandDp.c (tu_fact): HBR2 x4 sends
		 * 8.25 symbols per TU of 40. HBR2 x2 and HBR x4 both send 13.2 per
		 * TU of 32 but need different start delays in link clock cycles. */
		constexpr uint32_t ht = 2200, vt = 1125, x = ht - 1920 - 88, y = vt - 1080 - 4;
		constexpr uint32_t scale = 0x8000U / 100U;
		const bool hbr = hbrRate == 0x0aU;
		struct Word { bool pixel; uint8_t offset; uint32_t value; };
		static const Word words[] = {
			{false, 0x00, 3U << 23}, {false, 0x2c, 0x21},
			{false, 0x1c, (vt << 16) | ht}, {false, 0x20, (y << 16) | x},
			{false, 0x24, (5U << 16) | 44U}, {false, 0x28, (1080U << 16) | 1920U},
			{true, 0x14, 0}, /* single pixel per clock */
			{false, 0x10, 55U * scale}, {false, 0x18, 200U * scale},
			{true, 0x7c, 0}, /* no DSC */
			{false, 0x30, (55U << 16) | 9U}, {false, 0x4c, 39}, {false, 0x34, 0x310011},
			{true, 0x18, (ht << 16) | 44U}, {true, 0x1c, vt * ht}, {true, 0x24, 5U * ht},
			{true, 0x20, 0}, {true, 0x28, 0},
			{true, 0x4c, ((x + 1919U) << 16) | x}, {true, 0x50, 0},
			{true, 0x2c, y * ht + x}, {true, 0x34, (y + 1080U) * ht - 89U},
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
				if (!w.pixel && (hbr || hbrLanes == 2U)) {
					if (hbr && w.offset == 0x18U) value = 100U * scale;
					if (w.offset == 0x30U) value = ((hbr ? 31U : 38U) << 16) | 14U;
					if (w.offset == 0x4cU) value = 31U;
					if (w.offset == 0x34U) value = 0x41001bU;
				}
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

	bool startPattern(unsigned lanes, unsigned rate)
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
		baldur_boot_log("BALDUR-DP: TPG 1920x1080@60 event=%u mainlink=%x %sx%u\n",
		                (unsigned)event, ready, rate == 0x0aU ? "HBR" : "HBR2", lanes);
		return event && (ready & 1U) && current() && patClocked();
	}

	void stopPattern()
	{
		if (!patClockOwned || !patConfigured || !patClocked()) return;
		/* msm_dp_display_disable_helper pushes idle on active streams.
		 * Keep P0 timing running until the stream can finish a frame.
		 * The source must still stop if HPD dropped in the meantime. */
		const uint32_t ready = rd32(link, 0x40);
		if (ready & 1U) {
			(void)patAck(8U);
			wr32(link, 4, 0x100U); /* PUSH_IDLE */
			bool idle = patAck(8U);
			for (unsigned i = 0; !idle && i < 30; ++i) {
				IOSleep(1);
				idle = patAck(8U);
			}
			if (!patClocked()) return;
			baldur_boot_log("BALDUR-DP: TPG idle %s mainlink=%x->%x intr2=%x\n",
			                idle ? "sent" : "timeout", ready, rd32(link, 0x40), rd32(dp, 0x24));
		} else baldur_boot_log("BALDUR-DP: TPG idle skipped mainlink=%x\n", ready);
		wr32(p0, 0x60, 0);
		wr32(p0, 0, 0);
		wr32(p0, 0x10, 0);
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
