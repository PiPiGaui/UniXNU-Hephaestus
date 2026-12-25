/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Members of AuxProbe. The caller has already brought up AUX and selected
 * the connector. Only the DP half of QMP and DPTX0 link clocks belong here.
 * Register layout: Kaanapali QMP v8, dispcc-kaanapali, IcelandDp S3. */
	static constexpr uint32_t kHbrPll = BALDUR_QMP8_DP_SERDES_OFF;
	static constexpr uint32_t kHbrPhy = BALDUR_QMP8_DP_PHY_OFF;
	static constexpr uint32_t kHbrLink = 0x805cU, kHbrIntf = 0x8064U;
	static constexpr uint32_t kHbrCmd = 0x81fcU, kHbrCfg = kHbrCmd + 4U;
	static constexpr uint32_t kHbrFields = 0x371fU;
	/* V6 tuning values use the v8 status layout on this combo PHY. */
	static constexpr uint32_t kHbrReady = kHbrPll + 0x2f0U;
	static constexpr uint32_t kHbrCommon = kHbrPll + 0x2c8U;
	static constexpr uint32_t kHbrStatus = kHbrPhy + BALDUR_QMP_DP_PHY_STATUS;

	/* Preserve the AUX-only state once per register, including values
	 * overwritten by the rate table or multiple swing adjustments. */
	uint32_t hbrValues[80], hbrPd, hbrCfg;
	uint16_t hbrOffsets[80];
	unsigned hbrCount, hbrLanes, hbrRate;
	bool hbrFull, hbrRoot, hbrLinkVote, hbrIntfVote;

	void hbrWrite(uint32_t offset, uint32_t value)
	{
		unsigned i = 0;
		while (i < hbrCount && hbrOffsets[i] != offset) ++i;
		if (i == hbrCount) {
			if (i >= sizeof(hbrOffsets) / sizeof(hbrOffsets[0])) {
				hbrFull = true;
				return;
			}
			hbrOffsets[i] = static_cast<uint16_t>(offset);
			hbrValues[i] = rd32(qmp, offset);
			++hbrCount;
		}
		wr32(qmp, offset, value);
	}

	bool driveLink(unsigned swing, unsigned pre)
	{
		if (!hbrCount || !current() || swing > 3U || pre > 3U - swing) return false;
		const bool hbr = hbrRate == 0x0aU;
		const uint32_t drive = hbr ? kBaldurDpSwingHbrRbr[swing][pre] : kBaldurDpSwingHbr23[swing][pre];
		const uint32_t emp = hbr ? kBaldurDpPreHbrRbr[swing][pre] : kBaldurDpPreHbr23[swing][pre];
		if (drive == 0xffU || emp == 0xffU) return false;
		for (unsigned i = 0; i < 2U; ++i) {
			const uint32_t tx = i ? BALDUR_QMP8_DP_TX1_OFF : BALDUR_QMP8_DP_TX0_OFF;
			hbrWrite(tx + BALDUR_QMP_TX_DRV_LVL, drive | 0x20U);
			hbrWrite(tx + BALDUR_QMP_TX_EMP_POST1_LVL, emp | 0x20U);
		}
		return !hbrFull;
	}

	/* HPD may already have dropped when the link controller is stopped.
	 * A live clock, independent of generation, is required even to read it. */
	bool linkClocked() const
	{
		const uint32_t mask = kClockOff | 1U;
		return hbrLinkVote && hbrIntfVote && dispAhbLive() && !(rd32(cc, kHbrCmd) & 1U) &&
		       (rd32(cc, kHbrLink) & mask) == 1U && (rd32(cc, kHbrIntf) & mask) == 1U;
	}

	bool phyLinkOn(bool reverse, unsigned lanes, unsigned rate)
	{
		/* HBR3 is reserved for explicit four-lane pin C patterns. */
		const bool hbr = rate == 0x0aU;
		const bool hbr3 = rate == 0x1eU;
		const char *name = hbr3 ? "HBR3" : hbr ? "HBR" : "HBR2";
		if (!((hbr || hbr3) && lanes == 4U) && !(rate == 0x14U && (lanes == 2U || lanes == 4U)))
			return false;
		if (hbrCount || !qmp || !cc || !current() || !dispAhbLive() || !phyAuxLive()) return false;
		if ((rd32(cc, kHbrLink) | rd32(cc, kHbrIntf) | rd32(cc, kHbrCmd)) & 1U) {
			baldur_boot_log("BALDUR-DP: DPTX0 link clock busy\n");
			return false;
		}
		hbrRate = rate;
		hbrLanes = lanes;
		{
			ScopedUsbPhy phyGuard;
			hbrPd = rd32(qmp, kHbrPhy + BALDUR_QMP_DP_PHY_PD_CTL);
			for (const auto &r : kBaldurQmpN4DpSerdes) hbrWrite(kHbrPll + r.off, r.val);
			const auto &pll = hbr3 ? kBaldurQmpDpHbr3 : hbr ? kBaldurQmpDpHbr : kBaldurQmpDpHbr2;
			for (const auto &r : pll) hbrWrite(kHbrPll + r.off, r.val);
			for (unsigned i = 0; i < 2U; ++i) {
				const uint32_t tx = i ? BALDUR_QMP8_DP_TX1_OFF : BALDUR_QMP8_DP_TX0_OFF;
				for (const auto &r : kBaldurQmpV6DpTx) hbrWrite(tx + r.off, r.val);
				hbrWrite(tx + BALDUR_QMP_TX_DRV_LVL, 0x27U);
				hbrWrite(tx + BALDUR_QMP_TX_EMP_POST1_LVL, 0x20U);
			}
			if (!driveLink(0U, 0U)) return false;

			/* Linux phy-qcom-qmp-combo.c, qmp_combo_configure_dp_mode and
			 * qmp_v4_configure_dp_phy (Kaanapali patch 0096). In D/F the
			 * normal plug drives TX1 (lanes 2/3), reversed drives TX0 (0/1).
			 * The same pair mask selects power and bias. Leave USB PCS alone. */
			const bool pairActive[2] = { lanes == 4U || reverse, lanes == 4U || !reverse };
			const uint32_t pd = 0x65U | (pairActive[0] ? 8U : 0U) | (pairActive[1] ? 16U : 0U);
			hbrWrite(kHbrPhy + BALDUR_QMP_DP_PHY_CFG1, 0x0fU);
			wr32(qmp, kHbrPhy + BALDUR_QMP_DP_PHY_PD_CTL, pd);
			hbrWrite(kHbrPhy + BALDUR_QMP_DP_PHY_MODE, reverse ? 0x4cU : 0x5cU);
			hbrWrite(kHbrPhy + BALDUR_QMP_DP_PHY_AUX_CFG1, 0x13U);
			hbrWrite(kHbrPhy + BALDUR_QMP_DP_PHY_AUX_CFG2, 0xa4U);
			hbrWrite(kHbrPhy + BALDUR_QMP_DP_PHY_TX01_LANE_CTL, 5U);
			hbrWrite(kHbrPhy + BALDUR_QMP_DP_PHY_TX23_LANE_CTL, 5U);
			/* qmp_v3_configure_dp_clocks: 2700/2, 5400/4 or 8100/6 feeds
			 * 1350 MHz to PIXEL0. The link symbol clock follows the PLL. */
			hbrWrite(kHbrPhy + BALDUR_QMP_DP_PHY_VCO_DIV, hbr3 ? 0U : hbr ? 1U : 2U);
			const uint32_t cfg = kHbrPhy + BALDUR_QMP_DP_PHY_CFG;
			hbrWrite(cfg, 1U);
			hbrWrite(cfg, 5U);
			hbrWrite(cfg, 1U);
			hbrWrite(cfg, 9U);
			hbrWrite(kHbrPll + BALDUR_QMP_SERDES_RESETSM_CNTRL, 0x20U);
			(void)waitMask(qmp, kHbrReady, 1U, 1U, 20U, 500U);
			(void)waitMask(qmp, kHbrCommon, 3U, 3U, 20U, 500U);
			if (!current()) return false;
			hbrWrite(cfg, 0x19U);
			(void)waitMask(qmp, kHbrStatus, 3U, 3U, 20U, 500U);
			for (unsigned i = 0; i < 2U; ++i) {
				const uint32_t tx = i ? BALDUR_QMP8_DP_TX1_OFF : BALDUR_QMP8_DP_TX0_OFF;
				hbrWrite(tx + BALDUR_QMP_TX_HIGHZ_DRVR_EN, 0x10U);
				hbrWrite(tx + BALDUR_QMP_TX_TRANS_BIAS_EN, pairActive[i] ? 0x3fU : 0x15U);
			}
			hbrWrite(cfg, 0x18U);
			IODelay(2000U);
			hbrWrite(cfg, 0x19U);
			(void)waitMask(qmp, kHbrStatus, 2U, 2U, 20U, 500U);
			const uint32_t ready = rd32(qmp, kHbrReady), common = rd32(qmp, kHbrCommon);
			const uint32_t status = rd32(qmp, kHbrStatus), status8 = rd32(qmp, kHbrPhy + 0x114U);
			baldur_boot_log("BALDUR-DP: %sx%u PLL ready=%x cmn=%x PHY=%x/%x pd=%x reverse=%u old-layout=%x/%x\n",
			                name, lanes, ready, common, status, status8, pd, (unsigned)reverse,
			                rd32(qmp, kHbrPll + 0x1f8U),
			                rd32(qmp, kHbrPll + 0x1d0U));
			if (!current() || !(ready & 1U) || !((status | status8) & 2U)) return false;
			for (unsigned i = 0; i < 2U; ++i) {
				const uint32_t tx = i ? BALDUR_QMP8_DP_TX1_OFF : BALDUR_QMP8_DP_TX0_OFF;
				hbrWrite(tx + BALDUR_QMP_TX_POL_INV, 0x0aU);
				hbrWrite(tx + BALDUR_QMP_TX_DRV_LVL, 0x27U);
				hbrWrite(tx + BALDUR_QMP_TX_EMP_POST1_LVL, 0x20U);
			}
			if (hbrFull) return false;
		}
		if (!dispAhbLive()) return false;

		/* Parent 1, divide by 1. UPDATE can stay pending until the branches
		 * start. LINK_DIV is read-only, and PIXEL0 belongs to the stream. */
		hbrCfg = rd32(cc, kHbrCfg);
		hbrRoot = true;
		wr32(cc, kHbrCfg, (hbrCfg & ~kHbrFields) | 0x101U);
		wr32(cc, kHbrCmd, rd32(cc, kHbrCmd) | 1U);
		(void)waitMask(cc, kHbrCmd, 1U, 0U, 200U, 5U);
		hbrLinkVote = true;
		wr32(cc, kHbrLink, rd32(cc, kHbrLink) | 1U);
		(void)waitMask(cc, kHbrLink, kClockOff, 0U, 100U, 5U);
		hbrIntfVote = true;
		wr32(cc, kHbrIntf, rd32(cc, kHbrIntf) | 1U);
		(void)waitMask(cc, kHbrIntf, kClockOff, 0U, 100U, 5U);
		(void)waitMask(cc, kHbrCmd, 1U, 0U, 200U, 5U);
		baldur_boot_log("BALDUR-DP: %s RCG=%08x/%08x LINK=%08x INTF=%08x\n",
		                name, rd32(cc, kHbrCmd), rd32(cc, kHbrCfg),
		                rd32(cc, kHbrLink), rd32(cc, kHbrIntf));
		return current() && linkClocked() && (rd32(cc, kHbrCfg) & kHbrFields) == 0x101U;
	}

	/* Caller has stopped the stream and the mainlink. Restore the root
	 * while its PLL runs, drop only our votes, then retire the TX lanes. */
	void phyLinkOff()
	{
		if (!hbrCount) return;
		if (dispAhbLive()) {
			if (hbrRoot) {
				wr32(cc, kHbrCfg, (rd32(cc, kHbrCfg) & ~kHbrFields) | (hbrCfg & kHbrFields));
				wr32(cc, kHbrCmd, rd32(cc, kHbrCmd) | 1U);
				if (!waitMask(cc, kHbrCmd, 1U, 0U, 200U, 5U))
					baldur_boot_log("BALDUR-DP: LINK RCG restore pending\n");
			}
			if (hbrIntfVote) wr32(cc, kHbrIntf, rd32(cc, kHbrIntf) & ~1U);
			if (hbrLinkVote) wr32(cc, kHbrLink, rd32(cc, kHbrLink) & ~1U);
		}
		hbrIntfVote = hbrLinkVote = hbrRoot = false;
		if (phyAuxLive()) {
			ScopedUsbPhy phyGuard;
			wr32(qmp, kHbrPhy + BALDUR_QMP_DP_PHY_PD_CTL, 2U);
			while (hbrCount) {
				--hbrCount;
				wr32(qmp, hbrOffsets[hbrCount], hbrValues[hbrCount]);
			}
			wr32(qmp, kHbrPhy + BALDUR_QMP_DP_PHY_PD_CTL, hbrPd);
		} else {
			hbrCount = 0U;
		}
		hbrLanes = hbrRate = 0U;
		hbrFull = false;
	}
