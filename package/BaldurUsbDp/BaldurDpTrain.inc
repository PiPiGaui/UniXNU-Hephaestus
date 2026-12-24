// SPDX-License-Identifier: BSD-2-Clause-Patent
// AuxProbe internals. Only used for the isolated 4-lane HBR2 pattern.
// See the TB323FU Linux DP clock-order patches and SM8850 IcelandDp S3.

	uint8_t savedConfig[9], savedPower, savedAssr;
	uint32_t savedState, savedControl, savedLaneMap, savedConfigCtrl;
	bool sinkChanged, controllerChanged;

	bool dpcd(bool read, unsigned reg, uint8_t *bytes, unsigned n)
	{
		uint32_t rc = 0;
		for (unsigned i = 0; i < 4 && current(); ++i) {
			rc = transfer(false, read, reg, bytes, n);
			if (!rc) return true;
			if (rc & (1U << 31)) break;
			IOSleep(2);
		}
		if (current())
			baldur_boot_log("BALDUR-DP: DPCD %c %03x n=%u rc=%08x\n", read ? 'R' : 'W', reg, n, rc);
		return false;
	}

	bool put(unsigned reg, uint8_t val) { return dpcd(false, reg, &val, 1U); }

	static bool is1080(const uint8_t *d)
	{
		// Progressive 148.5 MHz, standard 2200 x 1125 total.
		return d[0] == 0x02 && d[1] == 0x3a && d[2] == 0x80 && d[3] == 0x18 &&
		       d[4] == 0x71 && d[5] == 0x38 && d[6] == 0x2d && d[7] == 0x40 &&
		       !(d[17] & 0x80U);
	}

	bool supportsPattern(const uint8_t *base)
	{
		for (unsigned off = 54; off + 18 <= 127; off += 18) {
			if (!is1080(base + off)) continue;
			baldur_boot_log("BALDUR-DP: 1080p60 from base DTD at %u\n", off);
			return true;
		}
		if (!base[126]) {
			baldur_boot_log("BALDUR-DP: no 1080p60 base DTD or extension\n");
			return false;
		}
		uint8_t ext[128] = {};
		for (unsigned off = 0; off < 128; off += 16) {
			unsigned tries = 0;
			uint32_t rc = 0;
			for (; tries < 4 && current(); ++tries) {
				uint8_t offset = (uint8_t)(128 + off);
				rc = transfer(true, false, 0x50, &offset, 1);
				if (!rc) rc = transfer(true, true, 0x50, ext + off, 16);
				if (!rc) break;
				IOSleep(1);
			}
			if (tries == 4 || !current()) {
				baldur_boot_log("BALDUR-DP: EDID ext1 offset=%u rc=%08x tries=%u\n", off, rc, tries);
				return false;
			}
		}
		uint8_t sum = 0;
		for (auto b : ext) sum += b;
		baldur_boot_log("BALDUR-DP: EDID ext1 tag=%02x rev=%u dtd=%u checksum=%02x\n",
		                (unsigned)ext[0], (unsigned)ext[1], (unsigned)ext[2], (unsigned)sum);
		if (sum || ext[0] != 2 || ext[2] < 4 || ext[2] > 127) return false;
		const unsigned end = ext[2];
		for (unsigned pos = 4; pos < end;) {
			const uint8_t tag = ext[pos++];
			const unsigned next = pos + (tag & 31);
			if (next > end) {
				baldur_boot_log("BALDUR-DP: invalid CTA block at %u next=%u end=%u\n", pos - 1, next, end);
				return false;
			}
			if ((tag >> 5) == 2) {
				for (; pos < next; ++pos) {
					if (ext[pos] != 16 && ext[pos] != 144) continue;
					baldur_boot_log("BALDUR-DP: 1080p60 from CTA VIC16 native=%u\n", (unsigned)ext[pos] >> 7U);
					return true;
				}
			}
			pos = next;
		}
		for (unsigned i = end; i + 18 <= 127; i += 18) {
			if (!is1080(ext + i)) continue;
			baldur_boot_log("BALDUR-DP: 1080p60 from CTA DTD at %u\n", i);
			return true;
		}
		baldur_boot_log("BALDUR-DP: no 1080p60 DTD or VIC16 in base and first CTA\n");
		return false;
	}

	bool trainingPhase(unsigned tps, unsigned &swing, unsigned &pre)
	{
		if (!current() || !linkClocked()) return false;
		wr32(link, 4, 0);
		wr32(link, 4, 1U << (tps - 1));
		const uint32_t ready = 1U << (tps + 2U);
		if (!waitMask(link, 0x40, ready, ready, 100, 100)) {
			baldur_boot_log("BALDUR-DP: TPS%u source not ready\n", tps);
			return false;
		}
		if (!put(0x102, tps == 4 ? 7 : (0x20U | tps))) return false;
		const bool cr = tps == 1;
		const unsigned interval = (cr && caps[0] >= 0x14) ? 0 : caps[14] & 0x7fU;
		unsigned same = 0;
		for (unsigned attempt = 0; attempt < (cr ? 12U : 6U) && current(); ++attempt) {
			if (!driveLink(swing, pre)) {
				baldur_boot_log("BALDUR-DP: TPS%u drive rejected v=%u p=%u\n", tps, swing, pre);
				return false;
			}
			uint8_t levels[4];
			const uint8_t v = swing | (pre << 3) | (swing == 3 ? 4 : 0) | (pre == 3 ? 32 : 0);
			memset(levels, v, sizeof(levels));
			if (!dpcd(false, 0x103, levels, 4)) return false;
			if (interval) IOSleep((interval > 4 ? 4 : interval) * 4);
			else IODelay(cr ? 100 : 400);
			uint8_t stat[6] = {};
			if (!dpcd(true, 0x202, stat, 6)) return false;
			unsigned lanes = 7, nextSwing = 0, nextPre = 0;
			for (unsigned i = 0; i < 4; ++i) {
				const unsigned shift = (i & 1U) * 4U;
				lanes &= stat[i / 2] >> shift;
				unsigned req = stat[4 + i / 2] >> shift;
				if ((req & 3U) > nextSwing) nextSwing = req & 3U;
				if (((req >> 2) & 3U) > nextPre) nextPre = (req >> 2) & 3U;
			}
			baldur_boot_log("BALDUR-DP: TPS%u try=%u v=%u p=%u lane=%02x/%02x align=%02x req=%02x/%02x\n",
			                tps, attempt + 1, swing, pre, stat[0], stat[1], stat[2], stat[4], stat[5]);
			if (cr ? (lanes & 1U) : (lanes == 7 && (stat[2] & 1))) {
				baldur_boot_log("BALDUR-DP: TPS%u %s passed\n", tps, cr ? "clock recovery" : "equalization");
				return true;
			}
			if ((!cr && !(lanes & 1)) || (cr && swing == 3)) {
				baldur_boot_log("BALDUR-DP: TPS%u %s\n", tps, cr ? "max swing" : "lost clock recovery");
				return false;
			}
			same = nextSwing == swing ? same + 1 : 0;
			if (cr && same >= 4) {
				baldur_boot_log("BALDUR-DP: TPS1 stalled v=%u\n", swing);
				return false;
			}
			swing = nextSwing;
			pre = nextPre + swing > 3 ? 3 - swing : nextPre;
		}
		if (current()) baldur_boot_log("BALDUR-DP: TPS%u attempts exhausted\n", tps);
		return false;
	}

	bool train(bool reverse, const char *&stage)
	{
		stage = "sink snapshot";
		if (!dpcd(true, 0x100, savedConfig, sizeof(savedConfig)) ||
		    !dpcd(true, 0x600, &savedPower, 1) ||
		    ((caps[13] & 1) && !dpcd(true, 0x10a, &savedAssr, 1))) return false;
		if (savedConfig[2] & 7U) {
			baldur_boot_log("BALDUR-DP: sink training busy pattern=%02x\n", (unsigned)savedConfig[2]);
			return false;
		}
		stage = "sink D0";
		sinkChanged = true;
		if (!put(0x600, (savedPower & ~7U) | 1U)) return false;
		IOSleep(2);
		stage = "PHY/PLL clocks";
		if (!phyLinkOn(reverse, 4, 0x14) || !current() || !linkClocked()) return false;
		stage = "mainlink";
		savedControl = rd32(link, 0);
		savedState = rd32(link, 4);
		if ((savedControl & 3U) || savedState) {
			baldur_boot_log("BALDUR-DP: mainlink occupied ctrl=%08x state=%08x\n", savedControl, savedState);
			return false;
		}
		savedConfigCtrl = rd32(link, 8);
		savedLaneMap = rd32(link, 0x38);
		controllerChanged = true;
		wr32(link, 0, savedControl | 2U);
		wr32(link, 0, savedControl);
		wr32(link, 0, savedControl | (1U << 25) | 1U);
		const bool enhanced = caps[2] & 0x80U;
		const bool assr = caps[13] & 1U;
		wr32(link, 8, 0x4137U | (enhanced ? 0x40U : 0U) | (assr ? 0x400U : 0U));
		wr32(link, 0x38, 0xe4U);
		uint8_t coding[] = { (uint8_t)((caps[3] & 1) ? 0x10 : 0), 1 };
		stage = "sink HBR2 x4";
		if (!put(0x101, enhanced ? 0x84 : 4) || !put(0x100, 0x14) ||
		    !dpcd(false, 0x107, coding, 2) || (assr && !put(0x10a, 1))) return false;
		unsigned swing = 0, pre = 0;
		const unsigned eq = (caps[3] & 0x80) ? 4 : (caps[2] & 0x40) ? 3 : 2;
		baldur_boot_log("BALDUR-DP: training TPS1/TPS%u enhanced=%u assr=%u spread=%02x interval=%02x\n",
		                eq, (unsigned)enhanced, (unsigned)assr, (unsigned)coding[0], (unsigned)caps[14]);
		stage = "clock recovery";
		if (!trainingPhase(1, swing, pre)) return false;
		stage = "equalization";
		if (!trainingPhase(eq, swing, pre) || !current() || !linkClocked()) return false;
		stage = "clear training";
		wr32(link, 4, 0);
		if (!put(0x102, 0)) return false;
		IOSleep(2);
		return current() && linkClocked();
	}

	void runPattern(const BaldurDpAltEvent &ev, const uint8_t *base)
	{
		if (ev.mux_mode != 2 || (ev.pin_assign != 3 && ev.pin_assign != 5)) {
			baldur_boot_log("BALDUR-DP: TPG needs DP4, mux=%u pin=%u\n",
			                (unsigned)ev.mux_mode, (unsigned)ev.pin_assign);
			return;
		}
		if (caps[0] < 0x12 || caps[1] < 0x14 || (caps[2] & 31) != 4) {
			baldur_boot_log("BALDUR-DP: TPG needs DP1.2 HBR2 x4, rev=%02x rate=%02x lanes=%u\n",
			                (unsigned)caps[0], (unsigned)caps[1], caps[2] & 31U);
			return;
		}
		if (!supportsPattern(base)) {
			baldur_boot_log("BALDUR-DP: TPG skipped, EDID 1080p60 not confirmed\n");
			return;
		}
		if (!current()) return;
		if (!mapWin(st->link, BALDUR_DP0_LINK_PA, 0x1000) || !mapWin(st->p0, BALDUR_DP0_P0_PA, 0x1000)) {
			baldur_boot_log("BALDUR-DP: TPG map failed at %s\n", st->link.va ? "P0" : "LINK");
			return;
		}
		link = st->link.va;
		p0 = st->p0.va;
		baldur_boot_log("BALDUR-DP: starting HBR2 x4 1080p60 test\n");
		const char *stage = "start";
		if (train(ev.reverse, stage)) {
			baldur_boot_log("BALDUR-DP: trained HBR2 x4, starting P0\n");
			const bool ready = startPattern();
			if (ready) {
				baldur_boot_log("BALDUR-DP: TPG ready for 30s\n");
				for (unsigned n = 0; n < 600 && current(); ++n) IOSleep(50);
			} else {
				baldur_boot_log("BALDUR-DP: TPG start failed pixel_owned=%u configured=%u gen_current=%u\n",
				                (unsigned)patClockOwned, (unsigned)patConfigured, (unsigned)current());
			}
			stopPattern();
		} else baldur_boot_log("BALDUR-DP: training stopped at %s gen_current=%u\n", stage, (unsigned)current());
		if (current() && sinkChanged) {
			(void)put(0x102, 0);
			(void)dpcd(false, 0x103, savedConfig + 3, 4);
			(void)dpcd(false, 0x100, savedConfig, 2);
			(void)dpcd(false, 0x107, savedConfig + 7, 2);
			if (caps[13] & 1) (void)put(0x10a, savedAssr);
			(void)put(0x600, savedPower);
		}
		if (controllerChanged && linkClocked()) {
			wr32(link, 4, 0);
			wr32(link, 0, savedControl);
			wr32(link, 0, savedControl | 2U);
			wr32(link, 0, savedControl);
			wr32(link, 8, savedConfigCtrl);
			wr32(link, 0x38, savedLaneMap);
		}
		phyLinkOff();
		baldur_boot_log("BALDUR-DP: TPG end, connected=%u\n", (unsigned)current());
	}
