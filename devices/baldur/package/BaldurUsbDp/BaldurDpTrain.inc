// SPDX-License-Identifier: BSD-2-Clause-Patent
// AuxProbe internals. Shared and standalone DisplayPort diagnostics.
// See the TB323FU Linux DP clock-order patches and SM8850 IcelandDp S3.

	uint8_t savedConfig[9], savedPower, savedAssr;
	uint32_t savedState, savedControl, savedLaneMap, savedConfigCtrl;
	bool sinkChanged, controllerChanged, dscActive, fecActive;

	bool dpDscRequested() const
	{
		static int cached = -1;
		int v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
		if (v < 0) {
			unsigned opt = 0U; /* Strictly opt-in via tb-dp-dsc=1 */
			(void)PE_parse_boot_argn("tb-dp-dsc", &opt, sizeof(opt));
			v = opt != 0U ? 1 : 0;
			__atomic_store_n(&cached, v, __ATOMIC_RELEASE);
		}
		return v != 0;
	}

	bool wantDscForMode() const
	{
		const auto &v = video();
		return dpDscRequested() && v.link == baldurVideo::Mode::QuadHbr3Rgb6 &&
		       v.t.width == 3840U && v.t.height == 2160U &&
		       receiver.revision >= 0x14U && receiver.dscValid && (receiver.dsc[0] & 1U) &&
		       receiver.fecValid && (receiver.fec & 1U);
	}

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

	bool advertised()
	{
		// Only the probe worker parses EDID. A cable change invalidates it
		// under the same lock. Match porches and polarity, not just Hz.
		bool found = false;
		IOLockLock(st->lock);
		if (current()) {
			for (unsigned i = 0; i < st->modeCount; ++i)
				if (video().matches(st->modes[i])) { found = true; break; }
		}
		IOLockUnlock(st->lock);
		return found;
	}

	bool trainingPhase(unsigned tps, unsigned count, unsigned &swing, unsigned &pre)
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
			if (!dpcd(false, 0x103, levels, count)) return false;
			if (interval) IOSleep((interval > 4 ? 4 : interval) * 4);
			else IODelay(cr ? 100 : 400);
			uint8_t stat[6] = {};
			if (!dpcd(true, 0x202, stat, 6)) return false;
			unsigned lanes = 7, nextSwing = 0, nextPre = 0;
			for (unsigned i = 0; i < count; ++i) {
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

	/* Strictly read-only, non-fatal post-training FEC/DSC/LTTPR diagnostic snapshot. */
	void probePostTrainDiag()
	{
		if (!current() || !auxClocked() || receiver.revision < 0x14) return;
		if (!receiver.fecValid) readFec(true);
		if (!current() || !auxClocked()) return;
		uint8_t fec90 = 0xff, fec120 = 0xff, fec280[3] = {0xff, 0xff, 0xff};
		uint8_t dsc60[2] = {0xff, 0xff}, dsc20f = 0xff;
		const uint32_t r90  = transfer(false, true, 0x090U, &fec90, 1U);
		const uint32_t r120 = current() && auxClocked() ? transfer(false, true, 0x120U, &fec120, 1U) : (1U << 31);
		const uint32_t r280 = current() && auxClocked() ? transfer(false, true, 0x280U, fec280, sizeof(fec280)) : (1U << 31);
		const uint32_t r60  = current() && auxClocked() ? transfer(false, true, 0x060U, dsc60, sizeof(dsc60)) : (1U << 31);
		const uint32_t r20f = current() && auxClocked() ? transfer(false, true, 0x20fU, &dsc20f, 1U) : (1U << 31);
		baldur_boot_log("BALDUR-DP: post-train diag fec90=%02x/%x fec120=%02x/%x fec280=%02x,%02x,%02x/%x dsc60=%02x,%02x/%x dsc20f=%02x/%x\n",
		                fec90, r90, fec120, r120, fec280[0], fec280[1], fec280[2], r280,
		                dsc60[0], dsc60[1], r60, dsc20f, r20f);
		probeLttprDiag("post-train");
	}

	bool train(bool reverse, unsigned lanes, unsigned rate, const char *&stage)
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
		IOSleep(30);
		if (!current() || !auxClocked()) return false;
		if (receiver.revision >= 0x14) {
			if (!receiver.dscValid)
				receiver.dscValid = dpcd(true, 0x60, receiver.dsc, 16) && receiver.dsc[0] != 0xff;
			if (!receiver.fecValid || receiver.dscValid) readFec(true);
		}
		stage = "PHY/PLL clocks";
		if (!phyLinkOn(reverse, lanes, rate) || !current() || !linkClocked()) return false;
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
		const bool wantDsc = wantDscForMode();
		if (wantDsc) {
			/* VESA DP 1.4a: set DPCD 0x120 FEC_READY before TPS1 link training. */
			if (put(BALDUR_DPCD_FEC_CONFIG, 0x01U)) {
				fecActive = true;
				baldur_boot_log("BALDUR-DP: opt-in FEC_READY=1 set before TPS1\n");
			}
		}
		const bool enhanced = caps[2] & 0x80U;
		const bool assr = caps[13] & 1U;
		const uint32_t rgb = (video().depth() == 6U && !wantDsc) ? 0x4007U : 0x4107U;
		wr32(link, 8, rgb | ((lanes - 1U) << 4) | (enhanced ? 0x40U : 0U) | (assr ? 0x400U : 0U));
		wr32(link, 0x38, 0xe4U);
		uint8_t coding[] = { (uint8_t)((caps[3] & 1) ? 0x10 : 0), 1 };
		stage = "sink bandwidth";
		if (!put(0x101, (uint8_t)(lanes | (enhanced ? 0x80U : 0U))) || !put(0x100, (uint8_t)rate) ||
		    !dpcd(false, 0x107, coding, 2) || (assr && !put(0x10a, 1))) return false;
		unsigned swing = 0, pre = 0;
		const unsigned eq = (caps[3] & 0x80) ? 4 : (caps[2] & 0x40) ? 3 : 2;
		baldur_boot_log("BALDUR-DP: training TPS1/TPS%u enhanced=%u assr=%u spread=%02x interval=%02x\n",
		                eq, (unsigned)enhanced, (unsigned)assr, (unsigned)coding[0], (unsigned)caps[14]);
		stage = "clock recovery";
		if (!trainingPhase(1, lanes, swing, pre)) return false;
		stage = "equalization";
		if (!trainingPhase(eq, lanes, swing, pre) || !current() || !linkClocked()) return false;
		stage = "clear training";
		wr32(link, 4, 0);
		if (!put(0x102, 0)) return false;
		IOSleep(2);
		if (fecActive && current() && linkClocked()) {
			wr32(link, 0, rd32(link, 0) | BALDUR_DP_MAINLINK_FEC_EN);
			IOSleep(5);
			uint8_t fecSt = 0U;
			const bool fecOk = dpcd(true, BALDUR_DPCD_FEC_STATUS, &fecSt, 1U) && (fecSt & 1U);
			baldur_boot_log("BALDUR-DP: opt-in FEC enabled status=%02x ok=%u\n", fecSt, unsigned(fecOk));
			if (fecOk) {
				dscActive = true;
			} else {
				wr32(link, 0, rd32(link, 0) & ~BALDUR_DP_MAINLINK_FEC_EN);
				(void)put(BALDUR_DPCD_FEC_CONFIG, 0x00U);
				fecActive = false;
			}
		}
		if (current() && linkClocked()) probePostTrainDiag();
		return current() && linkClocked();
	}

	// R46 reached VIDEO_READY in the middle of active scan, but the monitor
	// never recovered RX sync after PUSH_IDLE. Keep P0 transmitting until
	// DMA2 has latched. For a second, fully retrained probe use the sheng
	// sequence: configure the pixel path without ever starting the TPG.
	bool dpuTouched, missedRx;
	unsigned directRequest, nextRequest;
	bool wasOnline;

	bool canScan() const
	{
		return current() && !__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) &&
		       dispAhbLive() && patClocked() && !(rd32(cc, 0x8010U) & kClockOff);
	}

	// The bootloader supplies PLL0 at 1596 MHz and MDP at 532 MHz.
	// Leave PLL0, its other consumers and the DSI pixel clocks untouched.
	// The Kaanapali MDP OPP table covers 650 MHz at MMCX TURBO. A HID-only
	// change from /3 to /2.5 on this *measured* parent yields 638.4 MHz.
	// Use the Linux clk_rcg2 shared-root force/update sequence and never
	// drop the supply while a faster or unknown divider remains in flight.
	bool mdpVote, mdpChanged, mdpReject;
	uint32_t mdpOriginal;
	bool mdpLive() const
	{
		return cc && (rd32(cc,0x9000U)&kPowerOn) &&
		       !((rd32(cc,0x80c4U)|rd32(cc,0x8010U))&kClockOff);
	}
	bool mdpParent() const
	{
		return (rd32(cc,0x10U)&0xffffU)==0x53U && (rd32(cc,0x14U)&0xffffU)==0x2000U;
	}
	bool mdpSwitch(uint32_t from, uint32_t to)
	{
		constexpr unsigned cmd=0x8164U, cfg=0x8168U;
		if (!mdpLive() || !mdpParent() || !waitMask(cc,cmd,1U,0U,500U,2U)) return false;
		const unsigned old=rd32(cc,cmd);
		if ((old&1U) || rd32(cc,cfg)!=from) return false;
		if (!(old&2U)) wr32(cc,cmd,old|2U);
		bool ok=waitMask(cc,cmd,kClockOff|3U,2U,500U,2U) && rd32(cc,cfg)==from;
		if (ok) {
			wr32(cc,cfg,to);
			wr32(cc,cmd,rd32(cc,cmd)|1U);
			ok=waitMask(cc,cmd,kClockOff|1U,0U,500U,2U) && rd32(cc,cfg)==to;
		}
		if (!(old&2U)) wr32(cc,cmd,rd32(cc,cmd)&~2U);
		return ok && waitMask(cc,cmd,kClockOff|3U,old&2U,500U,2U);
	}
	bool mdpAcquire()
	{
		if (!external || !video().splitDesktop()) return true;
		const unsigned need=(video().t.pclk_khz+1U)/2U;
		if (need<=532000U) return true;
		if (!mdpLive() || !mdpParent() || need>638400U) return false;
		mdpOriginal=rd32(cc,0x8168U);
		if (mdpOriginal!=0x100105U || (rd32(cc,0x8164U)&1U)) return false;
		mdpVote=true;
		if (!baldur_rpmh_mdp_boost(true) || !canScan()) return false;
		mdpChanged=true;
		if (!mdpSwitch(mdpOriginal,mdpOriginal-1U)) return false;
		baldur_boot_log("BALDUR-DP: MDP raised=638400 pair=%u\n",need);
		return true;
	}
	void mdpRelease()
	{
		if (!mdpVote) return;
		bool ok=mdpLive() && mdpParent() && waitMask(cc,0x8164U,1U,0U,500U,2U);
		// Even if the original transaction timed out, reissue the old
		// configuration before releasing its power vote.
		if (ok && mdpChanged) {
			const unsigned cfg=rd32(cc,0x8168U);
			ok=(cfg==mdpOriginal || cfg==mdpOriginal-1U) && mdpSwitch(cfg,mdpOriginal);
		}
		if (ok && rd32(cc,0x8168U)==mdpOriginal)
			ok=baldur_rpmh_mdp_boost(false);
		else ok=false;
		baldur_boot_log("BALDUR-DP: MDP restored=%u\n",unsigned(ok));
		mdpVote=false;
	}

	bool selectScanout(bool cold = false)
	{
		if (video().patternOnly() || !canScan() || hbrRate != video().rate() || hbrLanes != video().lanes() ||
		    (video().largeDesktop() && !external) ||
		    (!cold && !(rd32(link, 0x40) & 1U)) || !framesPrepare() || !canScan()) return false;
		if (!mdpAcquire()) {
			mdpReject = true;
			baldur_boot_log("BALDUR-DP: MDP unavailable mode=%u\n",modeIndex);
			return false;
		}
		dpuTouched = true;
		baldurVideo::Mode activePlan = video();
		activePlan.dsc = dscActive;
		if (!baldur_dpu_dp_begin(generation, modeIndex, &activePlan) || !canScan()) return false;
		(void)patAck(1U);
		if (cold) {
			wr32(link, 4, 0);
			IODelay(200);
		}
		// Use the earlier of the MSA and DPU active starts. Split INTF0
		// folds the front porch into the back porch, so MSA is earlier.
		// A fixed 16 lines is only 58 us at 4000 pixels / 1097.75 MHz.
		const unsigned lead = video().y();
		if (!lead || !video().ht() || !video().t.refresh_hz) return false;
		const unsigned early = lead > 32U ? 16U : (lead - 1U) / 2U;
		unsigned late = early;
		if (external && !cold && video().splitDesktop() &&
		    video().t.refresh_hz >= 100U && lead >= 96U) {
			// Only after missing a frame. Leave at least half the blank
			// and 200 us for the transition, even on short line periods.
			const uint64_t scale = uint64_t(video().ht()) * 1000U;
			const unsigned reserve = unsigned((uint64_t(video().t.pclk_khz) * 200U + scale - 1U) / scale);
			const unsigned half = lead > 128U ? 64U : (lead - 1U) / 2U;
			if (reserve < lead && lead - reserve > early)
				late = lead - reserve < half ? lead - reserve : half;
		}
		uint32_t initial = 0, fc = 0, line = 0, before = 0;
		if (!canScan() || !baldur_dpu_dp_position(&initial, &line)) return false;
		const uint64_t wait = dpMirror::nowUs();
		const unsigned vt = video().vt();
		const unsigned hz = video().t.refresh_hz;
		const unsigned frameUs = (1000000U + hz - 1U) / hz;
		const unsigned leadLines = vt * hz * 4U / 1000U;
		const unsigned nearEnd = leadLines < vt ? vt - leadLines : 0U;
		uint32_t firstFrame = initial, earliest = ~0U, confirmed = 0;
		unsigned rejected = 0;
		for (;;) {
			if (!canScan() || !baldur_dpu_dp_sample(&fc, &line)) return false;
			if (fc != initial) {
				if (firstFrame == initial) firstFrame = fc;
				if (line < earliest) earliest = line;
				const unsigned limit = fc == firstFrame ? early : late;
				if (line <= limit) {
					before = rd32(link, 0x40U);
					if (!canScan() || (!cold && !(before & 1U))) return false;
					// Preserve the original fast path on long-blank modes.
					// A retry or a short porch needs a fresh sample after
					// the link and clock checks. Never carry it across wrap.
					if (line <= early && lead > 32U) break;
					uint32_t check = 0;
					if (!baldur_dpu_dp_sample(&check, &confirmed) || !current()) return false;
					if (check == fc && confirmed >= line && confirmed <= limit &&
					    dpMirror::nowUs() - wait < 50000ULL + frameUs) break;
					++rejected;
				}
			}
			if (dpMirror::nowUs() - wait >= 50000ULL + (fc != initial ? frameUs : 0U)) {
				baldur_boot_log("BALDUR-DP: blank timeout gen=%u frame=%u:%u min=%u limits=%u/%u rejected=%u\n",
				                generation, fc, line, earliest, early, late, rejected);
				return false;
			}
			if (line < nearEnd) IOSleep(1);
			else IODelay(25);
		}
		if (!cold) disablePattern();
		wr32(link, 4, 0x80U);
		const uint64_t start = dpMirror::nowUs();
		uint32_t next = 0, at = 0, firstRxFrame = 0;
		if (!canScan() || !baldur_dpu_dp_position(&next, &at) ||
		    rd32(p0, 0x60U) || rd32(p0, 0U) || (rd32(p0, 0x10U) & 1U) ||
		    (quad && (!(rd32(p0, 0x10U) & 0x100U) || !(rd32(p0, 0x14U) & 0x10U))))
			return false;
		baldur_boot_log("BALDUR-DP: video gen=%u cold=%u frame=%u:%u->%u:%u before=%x min=%u limits=%u/%u check=%u rejected=%u\n",
		                generation, unsigned(cold), fc, line, next, at, before, earliest, early, late,
		                line <= early && lead > 32U ? line : confirmed, rejected);

		// Do not accept a leftover sync bit from the pattern. Wait a full
		// frame, then require two positive reads on different scan frames.
		bool event = false, sync = false;
		unsigned samples = 0, missing = 0;
		uint8_t s[8] = {};
		while (canScan() && dpMirror::nowUs() - start < 2000000ULL) {
			event |= patAck(1U);
			const uint32_t ready = rd32(link, 0x40U);
			if (!(ready & 1U)) { sync = false; missing = 0; IOSleep(5); continue; }
			if (!canScan() || !auxClocked() || !dpcd(true, 0x200, s, sizeof(s)) || !canScan() ||
			    (s[2] & 0x77U) != 0x77U || (quad && (s[3] & 0x77U) != 0x77U) || !(s[4] & 1U)) {
				baldur_boot_log("BALDUR-DP: handoff lost lane=%02x align=%02x rx=%02x\n", s[2], s[4], s[5]);
				return false;
			}
			++samples;
			missing = (s[5] & 1U) ? 0U : missing + 1U;
			if (!baldur_dpu_dp_position(&next, &at)) return false;
			const unsigned elapsed = unsigned(dpMirror::nowUs() - start);
			const bool positive = (s[5] & 1U) && next != fc && elapsed >= 1000000U / video().t.refresh_hz;
			const bool locked = positive && sync && next != firstRxFrame;
			if (samples == 1 || samples == 40 || locked)
				baldur_boot_log("BALDUR-DP: handoff gen=%u cold=%u event=%u main=%x frame=%u:%u rx=%02x n=%u us=%u locked=%u\n",
				                generation, unsigned(cold), unsigned(event), ready, next, at, s[5], samples, elapsed, unsigned(locked));
			if (locked) {
				if (!external || !video().splitDesktop()) return true;
				// Kaanapali dispcc MDP RCG and Taycan-EKO-T PLL0. Report
				// the live parent and divider, never assume a boot OPP.
				const unsigned cfg = rd32(cc, 0x8168U);
				const unsigned l = rd32(cc, 0x10U) & 0xffffU;
				const unsigned alpha = rd32(cc, 0x14U) & 0xffffU;
				const unsigned div = cfg & 31U;
				const uint64_t pll = (19200ULL * ((uint64_t(l) << 16) | alpha) + 32768U) >> 16;
				const unsigned khz = (cfg & 0x371fU) == (0x100U | div) && div && l < 132U ?
				    unsigned(pll * 2U / (div + 1U)) : 0U;
				baldur_boot_log("BALDUR-DP: MDP cfg=%x pll=%x/%x kHz=%u pixelPair=%u\n",
				                cfg, l, alpha, khz, video().t.pclk_khz / 2U);
				if (!canScan()) return false;
				if (!baldur_dpu_dp_check_feed()) {
					mdpReject=true;
					return false;
				}
				return canScan();
			}
			if (positive && !sync) firstRxFrame = next;
			sync = positive;
			IOSleep(elapsed < 300000U || positive ? 5 : 25);
		}
		missedRx = !cold && missing >= 3U && canScan() && (rd32(link, 0x40U) & 1U) && next != fc;
		baldur_boot_log("BALDUR-DP: handoff timeout cold=%u samples=%u rx=%02x retry=%u\n",
		                unsigned(cold), samples, s[5], unsigned(missedRx));
		return false;
	}

	/* Explicit 60 s demonstration only. The source hook can drop a frame
	 * without delaying the primary output. Poll the sink independently of
	 * frame submissions so a still desktop remains visible until unplug. */
	void runMirror()
	{
		unsigned flips = 0, reads = 0, irq = 0, misses = 0, slow = 0;
		uint64_t latchUs = 0, queueUs = 0, lastLatch = 0;
		unsigned worstLatch = 0;
		const uint64_t start = dpMirror::nowUs();
		uint64_t nextCheck = start;
		dpMirror::start(dpFrames->getVirtualAddress(), modeIndex);
		const auto &v = video();
		baldur_boot_log("BALDUR-DP: mirror start gen=%u 3040x1904 -> %ux%u RGB8 output=%ux%u@%u pitch=%u\n",
		                generation, v.imageWidth, v.t.height, v.t.width, v.t.height, v.t.refresh_hz, v.pitch());
		while (current() && !dpMirror::stopping() && canScan() &&
		       !__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE)) {
			const uint64_t now = dpMirror::nowUs();
			if (now - start >= 60000000ULL) break;
			IOLockLock(st->lock);
			const uint32_t notices = st->serviceIrqs;
			IOLockUnlock(st->lock);
			if (now >= nextCheck || notices != irq) {
				if (!canScan() || !auxClocked()) break;
				uint8_t s[8] = {};
				if (!dpcd(true, 0x200, s, sizeof(s)) || !current() || !canScan() ||
				    (s[2] & 0x77U) != 0x77U || !(s[4] & 1U)) {
					baldur_boot_log("BALDUR-DP: mirror lost lane=%02x align=%02x rx=%02x\n",
					                s[2], s[4], s[5]);
					break;
				}
				// A transient service IRQ need not end a healthy stream.
				// Pause flips and sample again. Never retrain a running mirror.
				if (!(s[5] & 1U)) {
					if (++misses >= 3U) {
						baldur_boot_log("BALDUR-DP: mirror rx lost checks=%u rx=%02x\n", reads, s[5]);
						break;
					}
					IOSleep(10);
					continue;
				}
				misses = 0;
				irq = notices;
				nextCheck = now + 500000ULL;
				++reads;
			}
			if (!dpMirror::claim(dpMirror::Ready, dpMirror::Flipping)) {
				dpMirror::waitReady();
				continue;
			}
			const uint64_t beginFlip = dpMirror::nowUs();
			if (dpMirror::stopping() || !current() || !canScan() ||
			    !baldur_dpu_dp_flip(dpMirror::m.slot)) break;
			const uint64_t done = dpMirror::nowUs();
			const unsigned elapsed = (unsigned)(done - beginFlip);
			queueUs += beginFlip - dpMirror::m.readyUs;
			if (lastLatch && done - lastLatch > 1500000U / v.t.refresh_hz) ++slow;
			lastLatch = done;
			latchUs += elapsed;
			if (elapsed > worstLatch) worstLatch = elapsed;
			dpMirror::m.slot ^= 1U;
			++flips;
			__atomic_store_n(&dpMirror::m.phase, dpMirror::Free, __ATOMIC_RELEASE);
		}
		dpMirror::stop();
		baldur_boot_log("BALDUR-DP: mirror wait_flip_us=%u max_us=%u ready_to_submit_us=%u latch_gaps=%u\n",
		                flips ? (unsigned)(latchUs / flips) : 0U, worstLatch,
		                flips ? (unsigned)(queueUs / flips) : 0U, slow);
		baldur_boot_log("BALDUR-DP: mirror end gen=%u flips=%u checks=%u elapsed_ms=%u current=%u\n",
		                generation, flips, reads, (unsigned)((dpMirror::nowUs()-start)/1000U),
		                (unsigned)current());
	}

	// WindowServer owns the second display. Keep it alive across idle
	// desktops. Retire the old slot only after the hardware latch.
	void runDesktop()
	{
		const auto publishLocked = [&]() {
			if (!video().splitDesktop() || video().t.refresh_hz <= 60U) {
				st->haveStable = true;
				st->stableMode = modeIndex;
			}
			st->shownMode = modeIndex;
			st->deskBase = dpFrames->getVirtualAddress();
			st->backSlot = 1;
			st->changing = st->queued = false;
			st->online = true;
			wasOnline = true;
		};
		IOLockLock(st->lock);
		if (!current() || !st->desktop || st->reconnect ||
		    (st->changing && st->wantMode != modeIndex)) {
			IOLockUnlock(st->lock);
			return;
		}
		const bool modeset = st->changing;
		if (!modeset) publishLocked();
		IOLockUnlock(st->lock);
		bool attached = baldur_external_attach();
		if (attached) baldur_external_latched(&video().t);
		if (modeset) {
			IOLockLock(st->lock);
			const bool live = attached && current() && st->desktop && st->changing &&
			                  !st->reconnect && st->wantMode == modeIndex;
			if (live) {
				publishLocked();
				IOLockWakeup(st->lock, &st->changing, false);
			} else {
				attached = false;
			}
			IOLockUnlock(st->lock);
		}
		baldur_boot_log("BALDUR-DP: independent gen=%u mode=%u attached=%u\n",
		                generation, modeIndex, unsigned(attached));
		unsigned flips = 0, irq = 0, misses = 0, reads = 0;
		uint64_t nextCheck = 0, batchStart = dpMirror::nowUs(), latchUs = 0;
		const auto checkHealth = [&](unsigned seenNotices) -> int {
			if (!canScan() || !auxClocked()) return -1;
			uint8_t s[8] = {};
			const bool sampled = dpcd(true, 0x200, s, sizeof(s));
			if (!current() || !canScan()) return -1;
			// Treat AUX, alignment and RX as a single health check.
			// Pause flips during transient errors. HPD low cancels at once.
			if (!sampled || (s[2] & 0x77U) != 0x77U ||
			    (quad && (s[3] & 0x77U) != 0x77U) || !(s[4] & 1U) || !(s[5] & 1U)) {
				if (++misses == 3U) {
					baldur_boot_log("BALDUR-DP: independent lost aux=%u lane=%02x align=%02x rx=%02x\n",
					                unsigned(sampled), s[2], s[4], s[5]);
					return -1;
				}
				IOSleep(50);
				return 1;
			}
			++reads;
			irq = seenNotices;
			misses = 0;
			nextCheck = dpMirror::nowUs() + 500000ULL;
			return 0;
		};
		const auto handleFeedLost = [&]() -> bool {
			// The worker alone owns the active scanout. Sample DPU underrun
			// windows outside st->lock; wait for two independent bad windows.
			if (!baldur_dpu_dp_feed_lost()) return false;
			IOLockLock(st->lock);
			if (!current() || !st->desktop || st->changing) {
				IOLockUnlock(st->lock);
				return true;
			}
			st->starved[modeIndex] = true;
			st->reconnect = true;
			const bool restore = st->haveStable && desktopSupported(st, st->stableMode);
			if (restore) {
				++st->changeID;
				st->wantMode = st->stableMode;
				st->changing = true;
			} else {
				st->desktop = false;
			}
			const unsigned target = restore ? st->wantMode : ~0U;
			IOLockUnlock(st->lock);
			baldur_boot_log("BALDUR-DP: persistent underrun gen=%u mode=%u restore=%u\n",
			                generation, modeIndex, target);
			return true;
		};
		while (attached && canScan()) {
			if (handleFeedLost()) break;
			bool stop = false, pending = false, urgentCheck = false, periodicCheck = false, slept = false;
			bool isZc = false;
			unsigned notices = 0;
			uint32_t slot = 0, zcIova = 0, zcStride = 0;
			uint64_t frameSeq = 0ULL;
			int zcSlot = -1;
			IOMemoryDescriptor *zcMem = nullptr;
			IOLockLock(st->lock);
			for (unsigned pass = 0; pass < 2U; ++pass) {
				if (!current() || !st->desktop || st->changing) {
					stop = true;
					break;
				}
				notices = st->serviceIrqs;
				pending = st->queued;
				slot = st->backSlot;
				frameSeq = st->queuedSeq;
				isZc = st->pendingZc;
				zcIova = st->pendingZcIova;
				zcStride = st->pendingZcStride;
				zcSlot = st->pendingZcSlot;
				zcMem = st->pendingZcMem;
				const uint64_t now = dpMirror::nowUs();
				urgentCheck = (notices != irq) || (misses != 0U);
				periodicCheck = !urgentCheck && (now >= nextCheck);
				if (pass == 0U && !pending && !urgentCheck && !periodicCheck) {
					uint64_t dl = 0;
					clock_interval_to_deadline(20U, NSEC_PER_MSEC, &dl);
					IOLockSleepDeadline(st->lock, &st->queued, dl, THREAD_UNINT);
					slept = true;
					continue;
				}
				break;
			}
			IOLockUnlock(st->lock);
			if (stop) break;
			if (slept && handleFeedLost()) break;
			if (urgentCheck || (!pending && periodicCheck)) {
				const int hc = checkHealth(notices);
				if (hc < 0) break;
				if (hc > 0) continue;
			}
			if (!pending) continue;
			const uint64_t startUs = dpMirror::nowUs();
			const bool flipped = canScan() && (isZc
			    ? baldur_dpu_dp_flip_ext(zcIova, zcStride, 2U + (unsigned)zcSlot)
			    : baldur_dpu_dp_flip(slot));
			if (!flipped) break;
			const uint64_t shownUs = dpMirror::nowUs();
			latchUs += shownUs - startUs;
			/* R158 (B3): Keep st->queued=true until SMMU slot state, previous
			 * IOSurface completion, AND latchedSeq publication are all finished.
			 * Prevents tbExtTimer from colliding with pending_slot >= 0 or reading
			 * a stale latchedSeq before relbuf retirement. */
			baldur_dpu_ext_zc_latched(isZc ? zcSlot : -1);
			IOMemoryDescriptor *retireMem = nullptr;
			IOLockLock(st->lock);
			if (isZc) {
				retireMem = st->shownZcMem;
				st->shownZcMem = zcMem;
			} else if (st->shownZcMem) {
				retireMem = st->shownZcMem;
				st->shownZcMem = nullptr;
			}
			IOLockUnlock(st->lock);
			if (retireMem) {
				retireMem->complete(kIODirectionOut);
				retireMem->release();
			}
			__atomic_store_n(&st->latchedSeq, frameSeq, __ATOMIC_RELEASE);
			IOLockLock(st->lock);
			if (!isZc) st->backSlot ^= 1U;
			if (isZc) {
				st->pendingZc = false;
				st->pendingZcIova = 0U;
				st->pendingZcStride = 0U;
				st->pendingZcSlot = -1;
				st->pendingZcMem = nullptr;
			}
			st->queued = false;
			IOLockUnlock(st->lock);
			baldur_external_latched(&video().t);
			if (!(++flips % 120U)) {
				baldur_boot_log("BALDUR-DP: independent flips=%u last120_ms=%llu latch_us=%u\n",
				                flips, (unsigned long long)((shownUs - batchStart) / 1000U), unsigned(latchUs / 120U));
				batchStart = shownUs;
				latchUs = 0;
			}
			if (periodicCheck && current() && canScan()) {
				if (checkHealth(notices) < 0) break;
			}
		}
		IOLockLock(st->lock);
		st->online = false;
		while (st->writing) IOLockSleep(st->lock, &st->queued, THREAD_UNINT);
		st->deskBase = 0;
		st->queued = false;
		__atomic_store_n(&st->latchedSeq, st->nextFrameSeq, __ATOMIC_RELEASE);
		IOLockUnlock(st->lock);
		baldur_external_latched(nullptr);
		baldur_boot_log("BALDUR-DP: independent end gen=%u flips=%u rx=%u\n", generation, flips, reads);
	}

	/* A short HPD pulse is acknowledged by PAN. Only this worker can
	 * operate AUX. Sample sink status also without an interrupt, so the
	 * source's VIDEO_READY cannot be mistaken for sink lane lock. */
	bool monitorPattern(unsigned lanes, bool scan = false)
	{
		uint32_t seen = 0;
		unsigned lost = 0, reads = 0, locked = 0, syncReads = 0;
		bool retry = false, offered = false;
		unsigned flips = 0, switchTick = 0U, limit = scan ? 401U : 600U;
		for (unsigned tick = 0; tick < limit && current(); ++tick) {
			IOSleep(50);
			IOLockLock(st->lock);
			const uint32_t irq = st->serviceIrqs;
			const bool cancelled = external && !st->desktop;
			const unsigned request = external && !cancelled && tick >= 19U ? 11U :
			                         current() && st->canSwitch ? st->switchRequested : 0U;
			if (request) { st->canSwitch = false; st->switchRequested = 0; }
			IOLockUnlock(st->lock);
			if (cancelled || !current() || !patClocked() || !auxClocked() ||
			    __atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE)) break;
			if ((scan || request) && !canScan()) break;
			const bool flip = scan && tick > switchTick && (tick - switchTick) % 40U == 0U;
			if (!request && !flip && seen == irq && !lost && tick && tick != 19 &&
			    (tick + 1) % 100U && tick + 1 != limit && (!scan || tick != switchTick + 1U)) continue;
			uint8_t s[8] = {};
			if (!dpcd(true, 0x200, s, sizeof(s)) || !current()) {
				if (scan || request) break;
				lost = 0;
				seen = irq;
				continue;
			}
			const bool synced = (s[2] & 0x77U) == 0x77U &&
			                    (lanes == 2U || (s[3] & 0x77U) == 0x77U) && (s[4] & 1U);
			++reads;
			locked += (unsigned)synced;
			if (synced && (s[5] & 1U)) ++syncReads;
			if (reads <= 12U || tick + 1 == limit || !synced || scan)
				baldur_boot_log("BALDUR-DP: sink gen=%u tick=%u irq=%u vec=%02x lane=%02x/%02x align=%02x rx=%02x lock=%u main=%x\n",
				                generation, tick + 1, irq, s[1], s[2], s[3], s[4], s[5],
				                (unsigned)synced, rd32(link, 0x40));
			seen = irq;
			if (!synced) {
				if (scan || request || ++lost == 3U) {
					retry = !scan && !request;
					break;
				}
				continue;
			}
			lost = 0;
			if (request) {
				if (external && !(s[5] & 1U) && tick < 49U) continue;
				if (!(s[5] & 1U) || !selectScanout()) {
					if (missedRx || (external && request == 11U)) nextRequest = request;
					baldur_boot_log("BALDUR-DP: INTF0 start refused gen=%u\n", generation);
					break;
				}
				if (request == 11U) {
					runDesktop();
					break;
				}
				if (request == 3U) {
					runMirror();
					break;
				}
				scan = true;
				switchTick = tick;
				limit = tick + 401U; /* 20 s, switch every 2 s */
			} else if (flip && tick + 1 < limit) {
				if (!canScan() || !(s[5] & 1U) || !baldur_dpu_dp_flip((flips + 1U) & 1U)) {
					baldur_boot_log("BALDUR-DP: INTF0 flip stopped after %u\n", flips);
					break;
				}
				++flips;
			} else if (!external && !video().patternOnly() && !scan && !offered && tick >= 19U && tick < 580U && locked >= 2U && (s[5] & 1U) &&
			           hbrRate == 0x14U && lanes == 2U && canScan()) {
				IOLockLock(st->lock);
				if (current()) st->canSwitch = offered = true;
				IOLockUnlock(st->lock);
				baldur_boot_log("BALDUR-DP: dp-scanout available gen=%u\n", generation);
			}
		}
		IOLockLock(st->lock);
		st->canSwitch = false;
		st->switchRequested = 0;
		IOLockUnlock(st->lock);
		if (video().patternOnly())
			baldur_boot_log("BALDUR-DP: UHD rx=%u/%u lock=%u kHz=%u\n",
			                syncReads, reads, locked, video().t.pclk_khz);
		if (scan) baldur_boot_log("BALDUR-DP: INTF0 gen=%u flips=%u current=%u\n",
		                          generation, flips, (unsigned)current());
		baldur_boot_log("BALDUR-DP: stream gen=%u locked=%u/%u irq=%u lost=%u current=%u\n",
		                generation, locked, reads, seen, lost, (unsigned)current());
		return retry && current();
	}

	bool runPattern(const BaldurDpAltEvent &ev, unsigned profile)
	{
		const bool direct = ev.mux_mode == 2 && (ev.pin_assign == 3 || ev.pin_assign == 5);
		const bool dock = ev.mux_mode == 3 && (ev.pin_assign == 4 || ev.pin_assign == 6);
		/* R41 sustained 1080p60 on HBR2 x2 after losing lock on x4.
		 * Try that first. Only a direct four-lane plug can take x4. */
		const unsigned available = caps[2] & 31U;
		// Only the explicit pin C test may request x4 on the UTMI host.
		// Never use an FHD fallback TU with an UHD timing.
		const bool four = !st->shared && direct && available >= 4U;
		const unsigned lanes = quad ? video().lanes() : four && (profile || caps[1] < 0x14U) ? 4U : 2U;
		const unsigned rate = quad ? video().rate() :
		                      lanes == 4U && (profile == 2U || caps[1] < 0x14U) ? 0x0aU : 0x14U;
		if ((quad && (!direct || ev.pin_assign != 3U || profile ||
		              (directRequest && !(external && directRequest == 11U && video().splitDesktop())))) ||
		    (rate == 0x1eU && (caps[0] < 0x14U || !(caps[3] & 0x80U))) ||
		    (!quad && st->shared && (profile || rate != 0x14U || lanes != 2U)) ||
		    (!direct && !dock) || caps[0] < 0x12 || caps[1] < rate || available < lanes ||
		    (profile && (!four || caps[1] < 0x14U))) {
			baldur_boot_log("BALDUR-DP: unsupported mux=%u pin=%u rev=%02x rate=%02x lanes=%u\n",
			                ev.mux_mode, ev.pin_assign, caps[0], caps[1], caps[2] & 31U);
			return false;
		}
		const auto &timing = video().t;
		if ((modeIndex != baldurVideo::FHD && (rate != video().rate() || lanes != video().lanes())) || !advertised()) {
			baldur_boot_log("BALDUR-DP: TPG skipped, no route/EDID match for %ux%u@%u\n",
			                timing.width, timing.height, timing.refresh_hz);
			return false;
		}
		if (!current()) return false;
		if (!mapWin(st->link, BALDUR_DP0_LINK_PA, 0x1000) || !mapWin(st->p0, BALDUR_DP0_P0_PA, 0x1000)) {
			baldur_boot_log("BALDUR-DP: TPG map failed at %s\n", st->link.va ? "P0" : "LINK");
			return false;
		}
		link = st->link.va;
		p0 = st->p0.va;
		bool retry = false;
		baldur_boot_log("BALDUR-DP: starting %ux%u@%u kHz=%u rate=%02x lanes=%u profile=%u\n",
		                timing.width, timing.height, timing.refresh_hz, timing.pclk_khz, rate, lanes, profile);
		const char *stage = "start";
		if (train(ev.reverse, lanes, rate, stage)) {
			baldur_boot_log("BALDUR-DP: trained rate=%02x lanes=%u, starting P0\n", rate, lanes);
			const bool ready = startPattern(lanes, rate, directRequest != 0);
			if (ready && directRequest) {
				if (selectScanout(true)) {
					if (directRequest == 11U) runDesktop();
					else if (directRequest == 3U) runMirror();
					else (void)monitorPattern(lanes, true);
				} else {
					baldur_boot_log("BALDUR-DP: INTF0 direct refused gen=%u\n", generation);
				}
			} else if (ready) {
				if (external) baldur_boot_log("BALDUR-DP: TPG ready for desktop handoff\n");
				else baldur_boot_log("BALDUR-DP: TPG ready for 30s\n");
				IOLockLock(st->lock);
				if (current() && patClocked() && (rd32(cc, 0x9000U) & kPowerOn) &&
				    !((rd32(cc, 0x80C4U) | rd32(cc, 0x8010U)) & kClockOff))
					baldur_dpu_log_dp_route(generation);
				IOLockUnlock(st->lock);
				retry = monitorPattern(lanes);
			} else {
				baldur_boot_log("BALDUR-DP: TPG start failed pixel_owned=%u configured=%u gen_current=%u\n",
				                (unsigned)patClockOwned, (unsigned)patConfigured, (unsigned)current());
			}
			stopPattern();
			if (dpuTouched) baldur_dpu_dp_end();
			{
				IOMemoryDescriptor *dropPending = nullptr, *dropShown = nullptr;
				IOLockLock(st->lock);
				dropPending = st->pendingZcMem;
				dropShown = st->shownZcMem;
				st->pendingZc = false;
				st->pendingZcIova = 0U;
				st->pendingZcStride = 0U;
				st->pendingZcSlot = -1;
				st->pendingZcMem = nullptr;
				st->shownZcMem = nullptr;
				IOLockUnlock(st->lock);
				baldur_dpu_ext_zc_reset_active();
				if (dropPending) {
					dropPending->complete(kIODirectionOut);
					dropPending->release();
				}
				if (dropShown) {
					dropShown->complete(kIODirectionOut);
					dropShown->release();
				}
			}
			mdpRelease();
			// Check the restored route before dropping the DPU clocks.
			if (nextRequest && (!canScan() || !baldur_dpu_dp_available())) nextRequest = 0;
			framesRelease();
		} else {
			retry = controllerChanged && (!strcmp(stage, "clock recovery") || !strcmp(stage, "equalization"));
			baldur_boot_log("BALDUR-DP: training stopped at %s gen_current=%u\n", stage, (unsigned)current());
		}
		const bool standby = __atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) != 0;
		bool keepAwakeForSwitch = false;
		if (st && !standby) {
			IOLockLock(st->lock);
			keepAwakeForSwitch = st->changing;
			IOLockUnlock(st->lock);
		}
		if (current() && sinkChanged && auxClocked()) {
			/* Never push an awake monitor back into D3 (0x02) on teardown/mode-switch,
			 * which drops DPCD 0x2200 HBR3 capabilities on the subsequent probe. */
			const uint8_t awakePower = ((savedPower & 7U) == 2U) ?
			                           static_cast<uint8_t>((savedPower & ~7U) | 1U) : savedPower;
			const uint8_t targetPower = (st->sleepD3 && standby) ?
			                            static_cast<uint8_t>((savedPower & ~7U) | 2U) : awakePower;
			(void)put(0x102, 0);
			if (dscActive) (void)put(BALDUR_DPCD_DSC_ENABLE, 0x00U);
			if (fecActive) (void)put(BALDUR_DPCD_FEC_CONFIG, 0x00U);
			(void)dpcd(false, 0x103, savedConfig + 3, lanes);
			(void)dpcd(false, 0x100, savedConfig, 2);
			(void)dpcd(false, 0x107, savedConfig + 7, 2);
			if (caps[13] & 1) (void)put(0x10a, savedAssr);
			if (!keepAwakeForSwitch) (void)put(0x600, targetPower);
		} else if (!current() && sinkChanged && st->sleepD3 && standby && auxClocked()) {
			IOLockLock(st->lock);
			const bool plugged = st->alt.connected;
			IOLockUnlock(st->lock);
			if (plugged && auxClocked()) {
				uint8_t zero = 0U;
				uint8_t d3 = static_cast<uint8_t>((savedPower & ~7U) | 2U);
				(void)transfer(false, false, 0x102U, &zero, 1U, true);
				const uint32_t d3Rc = auxClocked() ?
				                      transfer(false, false, 0x600U, &d3, 1U, true) : (1U << 31);
				baldur_boot_log("BALDUR-DP: standby sink D3=%02x rc=%08x\n", d3, d3Rc);
			}
		}
		/* R39: a link-local reset left the next TPS1 stuck. Follow
		 * msm_dp_ctrl_off_link / Iceland s3_down: disable mainlink, pulse
		 * controller SW_RESET with the link clocks still on, then unwind. */
		if (controllerChanged) {
			if (linkClocked()) {
				wr32(link, 4, 0);
				wr32(link, 0, rd32(link, 0) & ~1U);
			}
			if (auxClocked()) {
				wr32(dp, kDpSwReset, oldReset | 1U);
				IOSleep(1);
				if (auxClocked()) wr32(dp, kDpSwReset, oldReset & ~1U);
			}
		}
		restorePattern();
		if (controllerChanged && linkClocked()) {
			wr32(link, 0, savedControl);
			wr32(link, 8, savedConfigCtrl);
			wr32(link, 0x38, savedLaneMap);
		}
		phyLinkOff();
		baldur_boot_log("BALDUR-DP: TPG end, connected=%u\n", (unsigned)current());
		return retry && current();
	}
