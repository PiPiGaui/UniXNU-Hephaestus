// SPDX-License-Identifier: BSD-2-Clause-Patent
// AuxProbe internals. Only used for the isolated 1080p60 pattern on two or four lanes.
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
		IOSleep(2);
		if (!receiver.fecValid && receiver.revision >= 0x14 && current()) readFec(true);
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
		const bool enhanced = caps[2] & 0x80U;
		const bool assr = caps[13] & 1U;
		wr32(link, 8, 0x4107U | ((lanes - 1U) << 4) | (enhanced ? 0x40U : 0U) | (assr ? 0x400U : 0U));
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
		return current() && linkClocked();
	}

	/* Keep the tested PLL, pixel clock and stream timing. Once CTL1 has
	 * started, follow Iceland DP10: replace TPG pixels with INTF0 pixels
	 * on the existing mainlink. A running SEND_VIDEO need not emit a
	 * second VIDEO_READY edge, so read back the source and sink as well. */
	bool dpuTouched;
	bool canScan() const
	{
		return current() && patClocked() && (rd32(cc, 0x9000U) & kPowerOn) &&
		       !((rd32(cc, 0x80C4U) | rd32(cc, 0x8010U)) & kClockOff);
	}

	bool selectScanout()
	{
		if (!canScan() || hbrRate != 0x14U || hbrLanes != 2U ||
		    !(rd32(link, 0x40) & 1U) || !framesPrepare() || !canScan()) return false;
		dpuTouched = true;
		if (!baldur_dpu_dp_begin(generation) || !canScan()) return false;
		(void)patAck(1U);
		wr32(p0, 0x60U, 0U);
		wr32(p0, 0U, 0U);
		wr32(p0, 0x10U, 0U);
		wr32(link, 4U, 0x80U);
		bool event = false;
		for (unsigned i = 0; i < 100U && canScan(); ++i) {
			event |= patAck(1U);
			if (event && (rd32(link, 0x40U) & 1U)) break;
			IOSleep(1);
		}
		if (!canScan()) return false;
		const uint32_t ready = rd32(link, 0x40U);
		const uint32_t tpg = rd32(p0, 0x60U) | rd32(p0, 0U) | rd32(p0, 0x10U);
		baldur_boot_log("BALDUR-DP: INTF0 gen=%u video-event=%u main=%x tpg=%x\n",
		                generation, (unsigned)event, ready, tpg);
		return (ready & 1U) && !tpg;
	}

	/* Explicit 60 s demonstration only. The source hook can drop a frame
	 * without delaying the primary output. Poll the sink independently of
	 * frame submissions so a still desktop remains visible until unplug. */
	void runMirror()
	{
		unsigned flips = 0, reads = 0, irq = 0, settling = 0;
		uint64_t latchUs = 0;
		unsigned worstLatch = 0;
		const uint64_t start = dpMirror::nowUs();
		uint64_t nextCheck = start;
		dpMirror::start(dpFrames->getVirtualAddress());
		baldur_boot_log("BALDUR-DP: mirror start gen=%u 3040x1904 -> 1724x1080 RGB8\n", generation);
		while (current() && !dpMirror::stopping() && canScan()) {
			const uint64_t now = dpMirror::nowUs();
			if (now - start >= 60000000ULL) break;
			IOLockLock(st->lock);
			const uint32_t notices = st->serviceIrqs;
			IOLockUnlock(st->lock);
			if (now >= nextCheck || notices != irq) {
				uint8_t s[8] = {};
				if (!dpcd(true, 0x200, s, sizeof(s)) || !current() ||
				    (s[2] & 0x77U) != 0x77U || !(s[4] & 1U)) {
					baldur_boot_log("BALDUR-DP: mirror lost lane=%02x align=%02x rx=%02x\n",
					                s[2], s[4], s[5]);
					break;
				}
				// PG27UCDM can drop PORT_0_IN_SYNC momentarily when
				// INTF0 replaces the generator. Keep slot 0 scanning.
				// Never retry a cable change, lost EQ or a running stream.
				if (!(s[5] & 1U)) {
					if (reads || dpMirror::nowUs() - start >= 300000ULL) {
						baldur_boot_log("BALDUR-DP: mirror rx pending=%u checks=%u rx=%02x\n",
						                settling, reads, s[5]);
						break;
					}
					++settling;
					IOSleep(10);
					continue;
				}
				if (!reads)
					baldur_boot_log("BALDUR-DP: mirror ready after_us=%u retries=%u\n",
					                (unsigned)(dpMirror::nowUs()-start), settling);
				irq = notices;
				nextCheck = now + 500000ULL;
				++reads;
			}
			if (!dpMirror::claim(dpMirror::Ready, dpMirror::Flipping)) {
				IOSleep(2);
				continue;
			}
			const uint64_t beginFlip = dpMirror::nowUs();
			if (dpMirror::stopping() || !current() || !canScan() ||
			    !baldur_dpu_dp_flip(dpMirror::m.slot)) break;
			const unsigned elapsed = (unsigned)(dpMirror::nowUs() - beginFlip);
			latchUs += elapsed;
			if (elapsed > worstLatch) worstLatch = elapsed;
			dpMirror::m.slot ^= 1U;
			++flips;
			__atomic_store_n(&dpMirror::m.phase, dpMirror::Free, __ATOMIC_RELEASE);
		}
		dpMirror::stop();
		baldur_boot_log("BALDUR-DP: mirror wait_flip_us=%u max_us=%u\n",
		                flips ? (unsigned)(latchUs / flips) : 0U, worstLatch);
		baldur_boot_log("BALDUR-DP: mirror end gen=%u flips=%u checks=%u elapsed_ms=%u current=%u\n",
		                generation, flips, reads, (unsigned)((dpMirror::nowUs()-start)/1000U),
		                (unsigned)current());
	}

	/* A short HPD pulse is acknowledged by PAN. Only this worker can
	 * operate AUX. Sample sink status also without an interrupt, so the
	 * source's VIDEO_READY cannot be mistaken for sink lane lock. */
	bool monitorPattern(unsigned lanes)
	{
		uint32_t seen = 0;
		unsigned lost = 0, reads = 0, locked = 0;
		bool retry = false, scan = false, offered = false;
		unsigned flips = 0, switchTick = 0U, limit = 600U;
		for (unsigned tick = 0; tick < limit && current(); ++tick) {
			IOSleep(50);
			IOLockLock(st->lock);
			const uint32_t irq = st->serviceIrqs;
			const unsigned request = current() && st->canSwitch ? st->switchRequested : 0U;
			if (request) { st->canSwitch = false; st->switchRequested = 0; }
			IOLockUnlock(st->lock);
			if (!current() || !patClocked()) break;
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
				if (!(s[5] & 1U) || !selectScanout()) {
					baldur_boot_log("BALDUR-DP: INTF0 start refused gen=%u\n", generation);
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
			} else if (!scan && !offered && tick >= 19U && tick < 580U && locked >= 2U && (s[5] & 1U) &&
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
		if (scan) baldur_boot_log("BALDUR-DP: INTF0 gen=%u flips=%u current=%u\n",
		                          generation, flips, (unsigned)current());
		baldur_boot_log("BALDUR-DP: stream gen=%u locked=%u/%u irq=%u lost=%u current=%u\n",
		                generation, locked, reads, seen, lost, (unsigned)current());
		return retry && current();
	}

	bool runPattern(const BaldurDpAltEvent &ev, const uint8_t *base, unsigned profile)
	{
		const bool direct = ev.mux_mode == 2 && (ev.pin_assign == 3 || ev.pin_assign == 5);
		const bool dock = ev.mux_mode == 3 && (ev.pin_assign == 4 || ev.pin_assign == 6);
		/* R41 sustained 1080p60 on HBR2 x2 after losing lock on x4.
		 * Try that first. Only a direct four-lane plug can take x4. */
		const unsigned available = caps[2] & 31U;
		// Train only the assigned pair in the shared test. Keep the
		// USB2 UTMI clock and do not fall back to HBR/HBR2 x4.
		const bool four = !st->shared && direct && available >= 4U;
		const unsigned lanes = four && (profile || caps[1] < 0x14U) ? 4U : 2U;
		const unsigned rate = lanes == 4U && (profile == 2U || caps[1] < 0x14U) ? 0x0aU : 0x14U;
		if ((st->shared && (profile || rate != 0x14U || lanes != 2U)) ||
		    (!direct && !dock) || caps[0] < 0x12 || caps[1] < rate || available < lanes ||
		    (profile && (!four || caps[1] < 0x14U))) {
			baldur_boot_log("BALDUR-DP: unsupported mux=%u pin=%u rev=%02x rate=%02x lanes=%u\n",
			                ev.mux_mode, ev.pin_assign, caps[0], caps[1], caps[2] & 31U);
			return false;
		}
		if (!supportsPattern(base)) {
			baldur_boot_log("BALDUR-DP: TPG skipped, EDID 1080p60 not confirmed\n");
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
		baldur_boot_log("BALDUR-DP: starting 1080p60 rate=%02x lanes=%u profile=%u\n", rate, lanes, profile);
		const char *stage = "start";
		if (train(ev.reverse, lanes, rate, stage)) {
			baldur_boot_log("BALDUR-DP: trained rate=%02x lanes=%u, starting P0\n", rate, lanes);
			const bool ready = startPattern(lanes, rate);
			if (ready) {
				baldur_boot_log("BALDUR-DP: TPG ready for 30s\n");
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
			framesRelease();
		} else {
			retry = controllerChanged && (!strcmp(stage, "clock recovery") || !strcmp(stage, "equalization"));
			baldur_boot_log("BALDUR-DP: training stopped at %s gen_current=%u\n", stage, (unsigned)current());
		}
		if (current() && sinkChanged) {
			(void)put(0x102, 0);
			(void)dpcd(false, 0x103, savedConfig + 3, lanes);
			(void)dpcd(false, 0x100, savedConfig, 2);
			(void)dpcd(false, 0x107, savedConfig + 7, 2);
			if (caps[13] & 1) (void)put(0x10a, savedAssr);
			(void)put(0x600, savedPower);
		}
		/* R39: a link-local reset left the next TPS1 stuck. Follow
		 * msm_dp_ctrl_off_link / Iceland s3_down: disable mainlink, pulse
		 * controller SW_RESET with the link clocks still on, then unwind. */
		if (controllerChanged) {
			if (linkClocked()) {
				wr32(link, 4, 0);
				wr32(link, 0, rd32(link, 0) & ~1U);
			}
			wr32(dp, kDpSwReset, oldReset | 1U);
			IOSleep(1);
			wr32(dp, kDpSwReset, oldReset & ~1U);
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
