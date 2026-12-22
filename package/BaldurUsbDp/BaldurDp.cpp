/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * DisplayPort 1.4 Alt-Mode Controller Driver (Bottom Type-C Port 0):
 *   - mdss_dp0 @ 0x09AD2000 (AHB +0x0000, AUX +0x0200, LINK +0x1000, P0 +0x2000, P1 +0x3000)
 *   - wide_bus_supported = true (2 pixels/clk); 4-lane HBR3 up to 8.1 Gbps/lane
 *   - QMP v8 Combo PHY (0x088E8000: DP_SERDES +0x3000, TX0 +0x3400, TX1 +0x3800, PHY +0x3C00)
 *   - Kaanapali DISPCC (0x09BA2000: DPTX0 AUX/LINK/LINK_INTF/PIXEL0 clocks)
 *   - Polled DP AUX CH (DPCD + EDID 1.4 DTD parser), CR+EQ Link Training, MSA/TU/MVID/NVID
 *   - DPU v13.0 second scanout pipeline (CTL_1 + DMA4 + LM_4 + PP_4 + INTF_0)
 *   - Safe teardown guard (patch 0051: never write DP_STATE_CTRL when link clock is off).
 */
#include <stdint.h>
#include <string.h>

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>

#include "../BaldurHardware.h"
#include "../BaldurPlatformIpc/BaldurPlatformIpc.h"
#include "../BaldurDpuDisplay/BaldurDpuDisplay.h"
#include "BaldurQmpV8Tables.h"
#include "BaldurUsbDp.h"

namespace {

/* Verified Kaanapali DISPCC (0x09BA2000) DPTX0 clock offsets from dispcc-kaanapali.c */
constexpr uint32_t kDispCcDptx0LinkCbcr     = 0x805CU;
constexpr uint32_t kDispCcDptx0LinkIntfCbcr = 0x8064U;
constexpr uint32_t kDispCcDptx0Pixel0Cbcr   = 0x806CU;
constexpr uint32_t kDispCcDptx0AuxCbcr      = 0x8074U;
constexpr uint32_t kDispCcDptx0LinkRcg      = 0x81FCU;
constexpr uint32_t kDispCcDptx0LinkDiv      = 0x8214U;
constexpr uint32_t kDispCcDptx0Pixel0Rcg    = 0x8218U;
constexpr uint32_t kDispCcDptx0AuxRcg       = 0x8248U;

/* Verified Kaanapali mdss_dp0 (0x09AD2000) sub-block offsets (baldur-dp.dtsi + patch 0051) */
constexpr uint32_t kDpAhbOff  = 0x0000U;
constexpr uint32_t kDpAuxOff  = 0x0200U;
constexpr uint32_t kDpLinkOff = 0x1000U;
constexpr uint32_t kDpP0Off   = 0x2000U;

/* DP AHB offsets */
constexpr uint32_t kDpHwVersion  = 0x000U;
constexpr uint32_t kDpSwReset    = 0x010U;
constexpr uint32_t kDpPhyCtrl    = 0x014U;
constexpr uint32_t kDpIntrStat   = 0x020U;
constexpr uint32_t kDpIntrStat2  = 0x024U;

/* DP AUX offsets */
constexpr uint32_t kDpAuxCtrl    = 0x030U;
constexpr uint32_t kDpAuxData    = 0x034U;
constexpr uint32_t kDpAuxTrans   = 0x038U;
constexpr uint32_t kDpAuxTimeout = 0x03CU;
constexpr uint32_t kDpAuxLimits  = 0x040U;

/* DP LINK offsets */
constexpr uint32_t kDpMainlinkCtrl   = 0x000U;
constexpr uint32_t kDpStateCtrl      = 0x004U;
constexpr uint32_t kDpConfigCtrl     = 0x008U;
constexpr uint32_t kDpSwMvid         = 0x014U;
constexpr uint32_t kDpSwNvid         = 0x018U;
constexpr uint32_t kDpTotalHoriVer   = 0x01CU;
constexpr uint32_t kDpStartHoriVer   = 0x020U;
constexpr uint32_t kDpHsyncVsync     = 0x024U;
constexpr uint32_t kDpActiveHoriVer  = 0x028U;
constexpr uint32_t kDpMisc1Misc0     = 0x02CU;
constexpr uint32_t kDpValidBoundary  = 0x030U;
constexpr uint32_t kDpValidBoundary2 = 0x034U;
constexpr uint32_t kDpTu             = 0x038U;
constexpr uint32_t kDpMainlinkReady  = 0x040U;
constexpr uint32_t kDpMainlinkLevels = 0x044U;
constexpr uint32_t kDpP0TpgMainCtrl  = 0x000U;

/* DPU v13.0 secondary external scanout blocks (MDSS 0x09800000 + MDP 0x01000) */
constexpr uint32_t kMdpOff      = 0x01000U;
constexpr uint32_t kCtl1Off     = kMdpOff + 0x16000U; /* CTL_1 (CTL_0 is 0x15000 for internal DSI) */
constexpr uint32_t kSsppDma4Off = kMdpOff + 0x2C000U;
constexpr uint32_t kIntf0Off    = kMdpOff + 0x34000U; /* INTF_0 = mdss_dp0 */

struct MmioWin {
	IOMemoryMap *map = nullptr;
	uintptr_t    va  = 0;
};

struct DpState {
	IOLock  *lock = nullptr;
	MmioWin  qmp, dispCc, dp, mdss;
	uint8_t  dpLevel = 0U;
	bool     dirty = false;
	bool     auxClkOn = false;
	bool     linkClkOn = false;
	bool     linkReady = false;
	bool     dpuActive = false;
	uint8_t  linkRateCode = 0x0AU; /* 0x06=1.62G, 0x0A=2.7G, 0x14=5.4G, 0x1E=8.1G */
	uint8_t  laneCount = 2U;
	struct BaldurDpAltEvent alt = {};
	uint8_t  dpcd[16] = {};
	uint8_t  edid[512] = {};
	unsigned edidLen = 0U;
	struct BaldurDpTiming modes[BALDUR_DP_MAX_MODES] = {};
	unsigned modeCount = 0U;
	struct BaldurDpTiming activeMode = {};
	BaldurDpHotplugCb hotplugCb = nullptr;
	void *hotplugCtx = nullptr;
	bool hotplugSent = false;
};

DpState *volatile gDp = nullptr;
volatile uint32_t gDpStarted = 0U;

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

void writeQmpTable(uintptr_t base, const struct BaldurQmpRegPair *tbl, size_t n)
{
	for (size_t i = 0; i < n; ++i) wr32(base, tbl[i].off, tbl[i].val);
}

void enableDispCcAux(DpState *st, bool on)
{
	if (!st->dispCc.va) return;
	if (on) {
		wr32(st->dispCc.va, kDispCcDptx0AuxRcg + 4U, 0U); /* bi_tcxo 19.2 MHz */
		wr32(st->dispCc.va, kDispCcDptx0AuxRcg, 1U);
		(void)waitMask(st->dispCc.va, kDispCcDptx0AuxRcg, 1U, 0U, 200U, 5U);
		wr32(st->dispCc.va, kDispCcDptx0AuxCbcr, rd32(st->dispCc.va, kDispCcDptx0AuxCbcr) | 1U);
		(void)waitMask(st->dispCc.va, kDispCcDptx0AuxCbcr, 1U << 31, 0U, 200U, 10U);
	} else {
		wr32(st->dispCc.va, kDispCcDptx0AuxCbcr, rd32(st->dispCc.va, kDispCcDptx0AuxCbcr) & ~1U);
	}
	st->auxClkOn = on;
}

void enableDispCcLinkPixel(DpState *st, bool on, uint32_t pclkKhz, uint8_t rateCode)
{
	if (!st->dispCc.va) return;
	if (!on) {
		wr32(st->dispCc.va, kDispCcDptx0Pixel0Cbcr, rd32(st->dispCc.va, kDispCcDptx0Pixel0Cbcr) & ~1U);
		wr32(st->dispCc.va, kDispCcDptx0LinkIntfCbcr, rd32(st->dispCc.va, kDispCcDptx0LinkIntfCbcr) & ~1U);
		wr32(st->dispCc.va, kDispCcDptx0LinkCbcr, rd32(st->dispCc.va, kDispCcDptx0LinkCbcr) & ~1U);
		st->linkClkOn = false;
		return;
	}
	/* Link clock parent = DP0 PHY link clk (src=1 in disp_cc_parent_map_8) */
	wr32(st->dispCc.va, kDispCcDptx0LinkRcg + 4U, (1U << 8));
	wr32(st->dispCc.va, kDispCcDptx0LinkRcg, 1U);
	(void)waitMask(st->dispCc.va, kDispCcDptx0LinkRcg, 1U, 0U, 200U, 5U);
	wr32(st->dispCc.va, kDispCcDptx0LinkDiv, (rateCode >= 0x14U) ? 3U : 1U);

	/* Pixel0 clock parent = DP0 PHY VCO div clk (src=2 in disp_cc_parent_map_5), wide-bus /2 */
	(void)pclkKhz;
	wr32(st->dispCc.va, kDispCcDptx0Pixel0Rcg + 4U, (2U << 8));
	wr32(st->dispCc.va, kDispCcDptx0Pixel0Rcg, 1U);
	(void)waitMask(st->dispCc.va, kDispCcDptx0Pixel0Rcg, 1U, 0U, 200U, 5U);

	wr32(st->dispCc.va, kDispCcDptx0LinkCbcr, rd32(st->dispCc.va, kDispCcDptx0LinkCbcr) | 1U);
	wr32(st->dispCc.va, kDispCcDptx0LinkIntfCbcr, rd32(st->dispCc.va, kDispCcDptx0LinkIntfCbcr) | 1U);
	wr32(st->dispCc.va, kDispCcDptx0Pixel0Cbcr, rd32(st->dispCc.va, kDispCcDptx0Pixel0Cbcr) | 1U);
	(void)waitMask(st->dispCc.va, kDispCcDptx0LinkCbcr, 1U << 31, 0U, 200U, 10U);
	st->linkClkOn = true;
}

void initQmpDpAux(DpState *st)
{
	uintptr_t phy = st->qmp.va + BALDUR_QMP8_DP_PHY_OFF;
	static const struct BaldurQmpRegPair kAuxCfg[10] = {
		{ BALDUR_QMP_DP_PHY_AUX_CFG0, 0x00U }, { BALDUR_QMP_DP_PHY_AUX_CFG1, 0x13U },
		{ BALDUR_QMP_DP_PHY_AUX_CFG2, 0xA4U }, { BALDUR_QMP_DP_PHY_AUX_CFG3, 0x00U },
		{ BALDUR_QMP_DP_PHY_AUX_CFG4, 0x0AU }, { BALDUR_QMP_DP_PHY_AUX_CFG5, 0x26U },
		{ BALDUR_QMP_DP_PHY_AUX_CFG6, 0x0AU }, { BALDUR_QMP_DP_PHY_AUX_CFG7, 0x03U },
		{ BALDUR_QMP_DP_PHY_AUX_CFG8, 0xB7U }, { BALDUR_QMP_DP_PHY_AUX_CFG9, 0x03U },
	};
	wr32(phy, BALDUR_QMP_DP_PHY_PD_CTL, 0x02U); /* PWRDN_B */
	IODelay(100);
	wr32(phy, BALDUR_QMP_DP_PHY_PD_CTL, 0x3EU); /* AUX + PLL + L0..L3 power-up */
	writeQmpTable(phy, kAuxCfg, 10U);
	wr32(phy, BALDUR_QMP_DP_PHY_AUX_INT_MASK, 0x1FU);
}

bool configQmpDpPll(DpState *st, uint8_t rateCode, uint8_t lanes, bool reverse)
{
	uintptr_t ser = st->qmp.va + BALDUR_QMP8_DP_SERDES_OFF;
	uintptr_t tx0 = st->qmp.va + BALDUR_QMP8_DP_TX0_OFF;
	uintptr_t tx1 = st->qmp.va + BALDUR_QMP8_DP_TX1_OFF;
	uintptr_t phy = st->qmp.va + BALDUR_QMP8_DP_PHY_OFF;

	wr32(phy, BALDUR_QMP_DP_PHY_CFG, 0x01U);
	writeQmpTable(ser, kBaldurQmpN4DpSerdes, 22U);
	if (rateCode == 0x1EU)      writeQmpTable(ser, kBaldurQmpDpHbr3, 9U);
	else if (rateCode == 0x14U) writeQmpTable(ser, kBaldurQmpDpHbr2, 9U);
	else if (rateCode == 0x0AU) writeQmpTable(ser, kBaldurQmpDpHbr, 9U);
	else                        writeQmpTable(ser, kBaldurQmpDpRbr, 9U);

	writeQmpTable(tx0, kBaldurQmpV6DpTx, 11U);
	writeQmpTable(tx1, kBaldurQmpV6DpTx, 11U);
	uint8_t bias0 = (lanes >= 4U || !reverse) ? 0x3FU : 0x00U;
	uint8_t bias1 = (lanes >= 4U ||  reverse) ? 0x3FU : 0x00U;
	wr32(tx0, BALDUR_QMP_TX_TRANS_BIAS_EN, bias0);
	wr32(tx1, BALDUR_QMP_TX_TRANS_BIAS_EN, bias1);
	wr32(tx0, BALDUR_QMP_TX_HIGHZ_DRVR_EN, (bias0 ? 0x10U : 0x1FU));
	wr32(tx1, BALDUR_QMP_TX_HIGHZ_DRVR_EN, (bias1 ? 0x10U : 0x1FU));

	wr32(phy, BALDUR_QMP_DP_PHY_VCO_DIV, (rateCode == 0x1EU) ? 0x00U : ((rateCode == 0x14U) ? 0x01U : 0x02U));
	wr32(phy, BALDUR_QMP_DP_PHY_MODE, reverse ? 0x4CU : 0x5CU);
	wr32(phy, BALDUR_QMP_DP_PHY_CFG, 0x19U);
	IODelay(100);
	bool pllOk = waitMask(ser, BALDUR_QMP_SERDES_C_READY_STATUS, 0x01U, 0x01U, 200U, 50U);
	bool phyOk = waitMask(phy, BALDUR_QMP_DP_PHY_STATUS, 0x03U, 0x03U, 200U, 50U);
	return pllOk && phyOk;
}

void setQmpSwingPre(DpState *st, uint8_t rateCode, uint8_t swing, uint8_t pre)
{
	if (swing > 3U) swing = 3U;
	if (pre > 3U) pre = 3U;
	const bool high = (rateCode >= 0x14U);
	uint8_t sv = high ? kBaldurDpSwingHbr23[swing][pre] : kBaldurDpSwingHbrRbr[swing][pre];
	uint8_t pv = high ? kBaldurDpPreHbr23[swing][pre]   : kBaldurDpPreHbrRbr[swing][pre];
	if (sv == 0xFFU) sv = 0x3FU;
	if (pv == 0xFFU) pv = 0x20U;
	uintptr_t tx0 = st->qmp.va + BALDUR_QMP8_DP_TX0_OFF;
	uintptr_t tx1 = st->qmp.va + BALDUR_QMP8_DP_TX1_OFF;
	wr32(tx0, BALDUR_QMP_TX_DRV_LVL, sv);
	wr32(tx0, BALDUR_QMP_TX_EMP_POST1_LVL, pv);
	wr32(tx1, BALDUR_QMP_TX_DRV_LVL, sv);
	wr32(tx1, BALDUR_QMP_TX_EMP_POST1_LVL, pv);
}

/* ---- Polled DP AUX CH Transactions (Native DPCD & I2C-over-AUX EDID) ---- */
int dpAuxTransfer(DpState *st, uint8_t cmd, uint32_t addr, uint8_t *buf, uint8_t len, bool isRead)
{
	if (!st->dp.va || !st->auxClkOn || len > 16U) return -1;
	uintptr_t aux = st->dp.va + kDpAuxOff;
	uintptr_t ahb = st->dp.va + kDpAhbOff;

	wr32(ahb, kDpIntrStat, 0xFFFFFFFFU);
	wr32(aux, kDpAuxCtrl, 0x01U); /* AUX_ENABLE */
	wr32(aux, kDpAuxTimeout, 0xFFFFU);
	wr32(aux, kDpAuxLimits, 0xFFFFU);

	uint32_t hdr[4] = {
		((uint32_t)(cmd & 0x0FU) << 4) | ((addr >> 16) & 0x0FU),
		(addr >> 8) & 0xFFU,
		addr & 0xFFU,
		len ? (uint32_t)(len - 1U) : 0U,
	};
	for (unsigned i = 0; i < 4U; ++i) {
		uint32_t w = (hdr[i] << 8) | ((i == 0U) ? (1U << 31) : 0U);
		wr32(aux, kDpAuxData, w);
	}
	if (!isRead && buf) {
		for (unsigned i = 0; i < len; ++i) {
			wr32(aux, kDpAuxData, ((uint32_t)buf[i] << 8));
		}
	}
	wr32(aux, kDpAuxTrans, (1U << 9) | ((len == 0U) ? (1U << 8) : 0U)); /* GO */

	/* Poll AUX_DONE (bit 0) or AUX_ERROR (bits 1..7) */
	uint32_t isr = 0U;
	for (unsigned t = 0; t < 200U; ++t) {
		isr = rd32(ahb, kDpIntrStat);
		if ((isr & 0xFFU) != 0U) break;
		IODelay(100);
	}
	wr32(ahb, kDpIntrStat, isr & 0xFFU);
	if ((isr & 0x01U) == 0U) return -2; /* timeout or NACK/DEFER */

	/* Read response header + payload */
	wr32(aux, kDpAuxData, (1U << 31) | 1U); /* INDEX_WRITE + READ mode */
	uint32_t reply = (rd32(aux, kDpAuxData) >> 8) & 0xFFU;
	if ((reply & 0x30U) != 0U) return -3; /* NACK or DEFER */
	if (isRead && buf) {
		for (unsigned i = 0; i < len; ++i) {
			buf[i] = (uint8_t)((rd32(aux, kDpAuxData) >> 8) & 0xFFU);
		}
	}
	return 0;
}

int dpAuxDpcdRead(DpState *st, uint32_t reg, uint8_t *dst, uint8_t len)
{
	for (unsigned retry = 0; retry < 5U; ++retry) {
		if (dpAuxTransfer(st, 0x09U, reg, dst, len, true) == 0) return 0;
		IODelay(500);
	}
	return -1;
}

int dpAuxDpcdWrite(DpState *st, uint32_t reg, const uint8_t *src, uint8_t len)
{
	uint8_t tmp[16];
	memcpy(tmp, src, len);
	for (unsigned retry = 0; retry < 5U; ++retry) {
		if (dpAuxTransfer(st, 0x08U, reg, tmp, len, false) == 0) return 0;
		IODelay(500);
	}
	return -1;
}

unsigned dpReadEdid(DpState *st)
{
	uint8_t zero = 0U;
	if (dpAuxTransfer(st, 0x04U, 0x50U, &zero, 1U, false) != 0) return 0U;
	for (unsigned off = 0; off < 128U; off += 16U) {
		if (dpAuxTransfer(st, 0x05U, 0x50U, st->edid + off, 16U, true) != 0) return 0U;
	}
	(void)dpAuxTransfer(st, 0x01U, 0x50U, nullptr, 0U, true); /* STOP */
	static const uint8_t kHdr[8] = { 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0 };
	if (memcmp(st->edid, kHdr, 8U) != 0) return 0U;
	st->edidLen = 128U;
	return 128U;
}

void parseEdidModes(DpState *st)
{
	st->modeCount = 0U;
	if (st->edidLen >= 128U) {
		for (unsigned i = 0; i < 4U && st->modeCount < BALDUR_DP_MAX_MODES; ++i) {
			const uint8_t *d = st->edid + 54U + i * 18U;
			uint32_t pclk10 = (uint32_t)d[0] | ((uint32_t)d[1] << 8);
			if (pclk10 == 0U) continue;
			uint32_t hact = (uint32_t)d[2] | (((uint32_t)(d[4] >> 4)) << 8);
			uint32_t hblk = (uint32_t)d[3] | (((uint32_t)(d[4] & 0xFU)) << 8);
			uint32_t vact = (uint32_t)d[5] | (((uint32_t)(d[7] >> 4)) << 8);
			uint32_t vblk = (uint32_t)d[6] | (((uint32_t)(d[7] & 0xFU)) << 8);
			if (hact < 640U || vact < 480U || hblk == 0U || vblk == 0U) continue;
			struct BaldurDpTiming &m = st->modes[st->modeCount++];
			m.width         = hact;
			m.height        = vact;
			m.pclk_khz      = pclk10 * 10U;
			m.h_front_porch = (uint16_t)(d[8] | (((d[11] >> 6) & 3U) << 8));
			m.h_sync_width  = (uint16_t)(d[9] | (((d[11] >> 4) & 3U) << 8));
			m.h_back_porch  = (uint16_t)(hblk - m.h_front_porch - m.h_sync_width);
			m.v_front_porch = (uint16_t)((d[10] >> 4) | (((d[11] >> 2) & 3U) << 4));
			m.v_sync_width  = (uint16_t)((d[10] & 0xFU) | ((d[11] & 3U) << 4));
			m.v_back_porch  = (uint16_t)(vblk - m.v_front_porch - m.v_sync_width);
			m.hsync_pos     = (d[17] >> 1) & 1U;
			m.vsync_pos     = (d[17] >> 2) & 1U;
			uint64_t total  = (uint64_t)(hact + hblk) * (uint64_t)(vact + vblk);
			m.refresh_hz    = total ? (uint32_t)(((uint64_t)m.pclk_khz * 1000ULL + total / 2ULL) / total) : 60U;
		}
	}
	/* Always provide safe 1920x1080@60 fallback if EDID lacked DTDs */
	if (st->modeCount == 0U) {
		struct BaldurDpTiming &m = st->modes[st->modeCount++];
		m = { 1920U, 1080U, 60U, 148500U, 88U, 44U, 148U, 4U, 5U, 36U, 1U, 1U };
	}
}

bool trainDpLink(DpState *st, uint8_t maxRate, uint8_t maxLanes)
{
	static const uint8_t kRates[4] = { 0x1EU, 0x14U, 0x0AU, 0x06U };
	uintptr_t link = st->dp.va + kDpLinkOff;

	for (unsigned ri = 0; ri < 4U; ++ri) {
		uint8_t rate = kRates[ri];
		if (rate > maxRate) continue;
		uint8_t lanes = maxLanes;
		if (!configQmpDpPll(st, rate, lanes, st->alt.reverse)) continue;
		enableDispCcLinkPixel(st, true, 148500U, rate);

		uint8_t setPower = 1U; /* D0 active */
		(void)dpAuxDpcdWrite(st, 0x600U, &setPower, 1U);
		uint8_t cfg[2] = { rate, (uint8_t)(lanes | 0x80U) }; /* enhanced framing */
		if (dpAuxDpcdWrite(st, 0x100U, cfg, 2U) != 0) continue;

		/* Step 1: Clock Recovery (TPS1) */
		wr32(link, kDpStateCtrl, 0x01U); /* TPS1 */
		uint8_t tps1 = 0x21U;
		(void)dpAuxDpcdWrite(st, 0x102U, &tps1, 1U);
		uint8_t sw = 0U, pre = 0U;
		bool crOk = false;
		for (unsigned iter = 0; iter < 5U; ++iter) {
			setQmpSwingPre(st, rate, sw, pre);
			uint8_t lset[4] = { (uint8_t)(sw | (pre << 3)), (uint8_t)(sw | (pre << 3)),
			                    (uint8_t)(sw | (pre << 3)), (uint8_t)(sw | (pre << 3)) };
			(void)dpAuxDpcdWrite(st, 0x103U, lset, lanes);
			IODelay(200);
			uint8_t status[6] = {};
			if (dpAuxDpcdRead(st, 0x202U, status, 6U) != 0) break;
			bool allCr = true;
			for (uint8_t l = 0; l < lanes; ++l) {
				uint8_t ls = (status[l / 2U] >> ((l & 1U) * 4U)) & 0x0FU;
				if ((ls & 0x01U) == 0U) allCr = false;
			}
			if (allCr) { crOk = true; break; }
			sw = status[4] & 3U;
			pre = (status[4] >> 2) & 3U;
		}
		if (!crOk) continue;

		/* Step 2: Channel Equalization (TPS2/TPS3) */
		uint8_t tpsEq = (rate >= 0x14U) ? 0x23U : 0x22U;
		wr32(link, kDpStateCtrl, (rate >= 0x14U) ? 0x04U : 0x02U);
		(void)dpAuxDpcdWrite(st, 0x102U, &tpsEq, 1U);
		bool eqOk = false;
		for (unsigned iter = 0; iter < 5U; ++iter) {
			setQmpSwingPre(st, rate, sw, pre);
			IODelay(500);
			uint8_t status[6] = {};
			if (dpAuxDpcdRead(st, 0x202U, status, 6U) != 0) break;
			bool allEq = ((status[2] & 0x01U) != 0U);
			for (uint8_t l = 0; l < lanes; ++l) {
				uint8_t ls = (status[l / 2U] >> ((l & 1U) * 4U)) & 0x0FU;
				if ((ls & 0x07U) != 0x07U) allEq = false;
			}
			if (allEq) { eqOk = true; break; }
			sw = status[4] & 3U;
			pre = (status[4] >> 2) & 3U;
		}
		uint8_t tpsOff = 0x00U;
		(void)dpAuxDpcdWrite(st, 0x102U, &tpsOff, 1U);
		if (eqOk) {
			st->linkRateCode = rate;
			st->laneCount = lanes;
			wr32(link, kDpStateCtrl, 0x00U);
			return true;
		}
	}
	return false;
}

void teardownDpSafe(DpState *st)
{
	/* Patch 0051 critical safety guard: ONLY write DP_STATE_CTRL PUSH_IDLE when link clocks are ON! */
	if (st->linkReady && st->linkClkOn && st->dp.va) {
		wr32(st->dp.va + kDpLinkOff, kDpStateCtrl, 0x40U); /* PUSH_IDLE */
		IOSleep(20);
		wr32(st->dp.va + kDpLinkOff, kDpMainlinkCtrl, 0U);
	}
	st->linkReady = false;
	baldur_dp_dpu_stop();
	enableDispCcLinkPixel(st, false, 0U, 0U);
	enableDispCcAux(st, false);
	(void)baldur_qmp_set_dp_mode(false, false, false);
	(void)baldur_fsa4480_set_mode(0U, 0U, false);
}

void dpWorkerThread(void *arg, wait_result_t)
{
	DpState *st = static_cast<DpState *>(arg);
	IOSleep(2000);
	if (!mapWin(st->qmp, BALDUR_USB_DP_QMPPHY_PA, BALDUR_USB_DP_QMPPHY_SIZE) ||
	    !mapWin(st->dispCc, BALDUR_DISPCC_PA, BALDUR_DISPCC_SIZE) ||
	    !mapWin(st->dp, BALDUR_DP0_AHB_PA, 0x4000ULL) ||
	    !mapWin(st->mdss, BALDUR_MDSS_PA, 0x100000ULL)) {
		baldur_boot_log("BALDUR-DP: MMIO map failed\n");
		thread_terminate(current_thread());
	}
	baldur_boot_log("BALDUR-DP: mdss_dp0 ready hw_ver=0x%08x level=%u\n",
	                rd32(st->dp.va + kDpAhbOff, kDpHwVersion), (unsigned)st->dpLevel);

	for (;;) {
		IOLockLock(st->lock);
		while (!st->dirty) {
			IOLockSleep(st->lock, &st->dirty, THREAD_UNINT);
		}
		st->dirty = false;
		struct BaldurDpAltEvent ev = st->alt;
		IOLockUnlock(st->lock);

		if (!ev.connected) {
			teardownDpSafe(st);
			if (st->hotplugSent && st->hotplugCb) {
				st->hotplugSent = false;
				st->hotplugCb(false, st->hotplugCtx);
			}
			continue;
		}

		const bool fourLane = (ev.mux_mode == 2U);
		(void)baldur_fsa4480_set_mode(0U, 1U, ev.reverse);
		(void)baldur_qmp_set_dp_mode(true, fourLane, ev.reverse);
		enableDispCcAux(st, true);
		initQmpDpAux(st);

		/* Reset DP controller */
		wr32(st->dp.va + kDpAhbOff, kDpSwReset, 1U);
		IODelay(1000);
		wr32(st->dp.va + kDpAhbOff, kDpSwReset, 0U);
		wr32(st->dp.va + kDpAhbOff, kDpPhyCtrl, 0U);

		if (dpAuxDpcdRead(st, 0x000U, st->dpcd, 16U) != 0) {
			baldur_boot_log("BALDUR-DP: DPCD read failed on HPD\n");
			continue;
		}
		(void)dpReadEdid(st);
		parseEdidModes(st);

		uint8_t sinkRate  = st->dpcd[1] ? st->dpcd[1] : 0x0AU;
		uint8_t sinkLanes = st->dpcd[2] & 0x1FU;
		if (sinkLanes == 0U || sinkLanes > (fourLane ? 4U : 2U)) {
			sinkLanes = fourLane ? 4U : 2U;
		}
		if (st->dpLevel >= 2U && trainDpLink(st, sinkRate, sinkLanes)) {
			st->linkReady = true;
			st->activeMode = st->modes[0];
			(void)baldur_dp_set_mode(&st->activeMode, st->dpLevel == 2U);
			baldur_boot_log("BALDUR-DP: link UP rate=0x%02x lanes=%u mode=%ux%u@%uHz\n",
			                (unsigned)st->linkRateCode, (unsigned)st->laneCount,
			                st->activeMode.width, st->activeMode.height, st->activeMode.refresh_hz);
			if (st->dpLevel >= 3U && st->hotplugCb && !st->hotplugSent) {
				st->hotplugSent = true;
				st->hotplugCb(true, st->hotplugCtx);
			}
		}
	}
}

} /* namespace */

extern "C" void
baldur_dp_notify_altmode(const struct BaldurDpAltEvent *ev)
{
	DpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!st || !ev) return;
	IOLockLock(st->lock);
	st->alt = *ev;
	st->dirty = true;
	IOLockWakeup(st->lock, &st->dirty, false);
	IOLockUnlock(st->lock);
}

extern "C" void
baldur_dp_start(void)
{
	if (__atomic_exchange_n(&gDpStarted, 1U, __ATOMIC_ACQ_REL)) return;
	uint32_t lvl = 0U;
	if (!PE_parse_boot_argn("dp", &lvl, sizeof(lvl)) || lvl == 0U) return;

	DpState *st = static_cast<DpState *>(IOMallocZeroData(sizeof(DpState)));
	if (!st) return;
	st->lock = IOLockAlloc();
	st->dpLevel = (uint8_t)(lvl > 3U ? 3U : lvl);
	__atomic_store_n(&gDp, st, __ATOMIC_RELEASE);

	thread_t th = nullptr;
	if (kernel_thread_start(dpWorkerThread, st, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
}

extern "C" bool     baldur_dp_is_ready(void) { DpState *s = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE); return s && s->linkReady; }
extern "C" unsigned baldur_dp_get_edid(uint8_t *out, unsigned max_bytes)
{
	DpState *s = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!s || !out || !s->edidLen) return 0U;
	unsigned n = (s->edidLen < max_bytes) ? s->edidLen : max_bytes;
	memcpy(out, s->edid, n);
	return n;
}
extern "C" unsigned baldur_dp_get_modes(struct BaldurDpTiming *out, unsigned max_modes)
{
	DpState *s = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!s || !out || !s->modeCount) return 0U;
	unsigned n = (s->modeCount < max_modes) ? s->modeCount : max_modes;
	memcpy(out, s->modes, n * sizeof(struct BaldurDpTiming));
	return n;
}
extern "C" bool baldur_dp_get_active_mode(struct BaldurDpTiming *out)
{
	DpState *s = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!s || !out || !s->linkReady) return false;
	*out = s->activeMode;
	return true;
}
extern "C" void baldur_dp_set_hotplug_cb(BaldurDpHotplugCb cb, void *ctx)
{
	DpState *s = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!s) return;
	s->hotplugCb = cb;
	s->hotplugCtx = ctx;
	if (s->linkReady && cb && !s->hotplugSent) {
		s->hotplugSent = true;
		cb(true, ctx);
	}
}

extern "C" bool
baldur_dp_set_mode(const struct BaldurDpTiming *m, bool enable_tpg)
{
	DpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!st || !m || !st->linkReady || !st->dp.va) return false;
	uintptr_t link = st->dp.va + kDpLinkOff;
	uintptr_t p0   = st->dp.va + kDpP0Off;

	uint32_t htot = m->width + m->h_front_porch + m->h_sync_width + m->h_back_porch;
	uint32_t vtot = m->height + m->v_front_porch + m->v_sync_width + m->v_back_porch;
	uint32_t hsta = m->h_sync_width + m->h_back_porch;
	uint32_t vsta = m->v_sync_width + m->v_back_porch;

	/* Kaanapali wide_bus_supported = true (2 pixels/clk): set WIDE_BUS bit (1<<2) */
	uint32_t cfg = (1U << 2) | (1U << 0); /* WIDE_BUS | SYNC_CLK */
	wr32(link, kDpConfigCtrl, cfg);
	wr32(link, kDpTotalHoriVer, (vtot << 16) | htot);
	wr32(link, kDpStartHoriVer, (vsta << 16) | hsta);
	wr32(link, kDpHsyncVsync, ((uint32_t)m->v_sync_width << 16) | m->h_sync_width |
	     (m->hsync_pos ? 0U : (1U << 15)) | (m->vsync_pos ? 0U : (1U << 31)));
	wr32(link, kDpActiveHoriVer, (m->height << 16) | m->width);
	wr32(link, kDpMisc1Misc0, (1U << 5) | 0x01U); /* 8bpc RGB, sync clock */
	wr32(link, kDpSwMvid, m->pclk_khz);
	wr32(link, kDpSwNvid, (uint32_t)st->linkRateCode * 27000U);
	wr32(link, kDpTu, (64U << 16) | 32U);
	wr32(link, kDpValidBoundary, 32U);
	wr32(link, kDpValidBoundary2, 0U);
	wr32(p0, kDpP0TpgMainCtrl, enable_tpg ? 0x01U : 0x00U);
	wr32(link, kDpMainlinkCtrl, 0x01U | (1U << 25)); /* ENABLE | SW_MAINLINK_READY */
	wr32(link, kDpStateCtrl, 0x08U); /* SEND_VIDEO */
	st->activeMode = *m;
	return true;
}

extern "C" bool
baldur_dp_dpu_start(const struct BaldurDpTiming *m, uint32_t iova, uint32_t stride, bool solid_black)
{
	DpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!st || !m || !st->mdss.va || !st->linkReady) return false;
	/* Program DPU v13.0 SSPP DMA4 + CTL_1 + INTF_0 (completely independent of internal DSI CTL_0/INTF_1) */
	uintptr_t dma4 = st->mdss.va + kSsppDma4Off;
	uintptr_t ctl1 = st->mdss.va + kCtl1Off;
	uint32_t wh = ((m->height & 0xFFFFU) << 16) | (m->width & 0xFFFFU);
	wr32(dma4, 0x000U, wh);           /* SRC_SIZE */
	wr32(dma4, 0x008U, wh);           /* OUT_SIZE */
	wr32(dma4, 0x014U, iova);         /* SRC0_ADDR */
	wr32(dma4, 0x024U, stride);       /* SRC_YSTRIDE0 */
	wr32(dma4, 0x034U, solid_black ? (1U << 22) : 0U); /* SRC_OP_MODE: SOLID_FILL */
	wr32(ctl1, 0x018U, (1U << 17) | (1U << 31)); /* FLUSH_ACTIVE: DMA4 + CTL */
	wr32(ctl1, 0x01CU, 1U);           /* CTL_START */
	st->dpuActive = true;
	__atomic_store_n(&native_external_display_active, 1U, __ATOMIC_RELEASE);
	baldur_ext_vblank_enable(true);
	return true;
}

extern "C" bool
baldur_dp_dpu_flip(uint32_t iova, uint32_t stride, uint32_t width, uint32_t height, bool solid_black)
{
	DpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!st || !st->mdss.va || !st->dpuActive) return false;
	uintptr_t dma4 = st->mdss.va + kSsppDma4Off;
	uintptr_t ctl1 = st->mdss.va + kCtl1Off;
	uint32_t wh = ((height & 0xFFFFU) << 16) | (width & 0xFFFFU);
	wr32(dma4, 0x000U, wh);
	wr32(dma4, 0x008U, wh);
	wr32(dma4, 0x014U, iova);
	wr32(dma4, 0x024U, stride);
	wr32(dma4, 0x034U, solid_black ? (1U << 22) : 0U);
	wr32(ctl1, 0x018U, (1U << 17) | (1U << 31));
	return true;
}

extern "C" void
baldur_dp_dpu_stop(void)
{
	DpState *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!st || !st->dpuActive) return;
	st->dpuActive = false;
	baldur_ext_vblank_enable(false);
	__atomic_store_n(&native_external_display_active, 0U, __ATOMIC_RELEASE);
}
