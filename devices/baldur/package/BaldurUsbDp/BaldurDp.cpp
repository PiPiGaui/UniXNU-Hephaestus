/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * TB323FU: DP Alt Mode on the long edge (SoCCP port 0).
 * dp=1 logs PAN/HPD only. dp=2 (default on the USB2-only host) probes
 * after a valid HPD. Only the isolated usb=0 dp=2 tb-tpg=1 test drives
 * a 1080p pattern. The independent DPU test additionally requires
 * an explicit request during a stable two-lane test stream.
 *
 * Register sources: baldur-dp.dtsi, gcc-/dispcc-kaanapali.c, dp_reg.h,
 * dp_aux.c, qmp_v4_dp_aux_init, SM8850 IcelandDp.c S2. Board-specific
 * SBU routing is I2C5 FSA4480 at 0x43 (baldur-power.dtsi, patch 0134).
 */
#include <stdint.h>
#include <string.h>

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>

#include "../BaldurHardware.h"
#include "../BaldurPlatformIpc/BaldurPlatformIpc.h"
#include "../BaldurDpuDisplay/BaldurDpuProto.h"
#include "../BaldurPlatformIpc/BaldurGccArbiter.h"
#include "BaldurQmpV8Tables.h"
#include "BaldurUsbDp.h"

namespace {

constexpr uint32_t kDispCcDptx0AuxCbcr      = 0x8074U;
constexpr uint32_t kDispCcDptx0AuxRcg       = 0x8248U;
constexpr uint32_t kDpAuxOff  = 0x0200U;
constexpr uint32_t kDpHwVersion  = 0x000U;
constexpr uint32_t kDpSwReset    = 0x010U;
constexpr uint32_t kDpPhyCtrl    = 0x014U;
constexpr uint32_t kDpIntrStat   = 0x020U;
/* DP AUX offsets */
constexpr uint32_t kDpAuxCtrl    = 0x030U;
constexpr uint32_t kDpAuxData    = 0x034U;
constexpr uint32_t kDpAuxTrans   = 0x038U;
constexpr uint32_t kDpAuxTimeout = 0x03CU;
constexpr uint32_t kDpAuxLimits  = 0x040U;
constexpr uint32_t kDpAuxStatus = 0x044U;
constexpr uint32_t kDpPhyIntClear = 0x04CU;
constexpr uint32_t kAuxDone = 1U << 3;
constexpr uint32_t kAuxStatusMask = kAuxDone | (1U << 6) | (1U << 9) | (1U << 12) |
    (1U << 15) | (1U << 18) | (1U << 21) | (1U << 24) | (1U << 27);
constexpr uint32_t kClockOff = 1U << 31;
constexpr uint32_t kPowerOn = 1U << 31;
constexpr uint32_t kComOffsets[] = {0U, 4U, 8U, 12U, 16U, 28U};

/* Never substitute VIG0_REC0 (+0x2d000, internal display) for a DMA
 * pipeline. The external INTF is beyond the former 1 MiB MDSS mapping. */
static_assert(BALDUR_DPU_CTL_BASE + BALDUR_DPU_CTL_STEP == 0x21000U, "CTL_1 offset");
static_assert(BALDUR_DPU_INTF0_BASE == 0x18E000U, "DP INTF_0 offset");

struct MmioWin {
	IOMemoryMap *map = nullptr;
	uintptr_t    va  = 0;
};

struct DpState {
	IOLock *lock;
	MmioWin gcc, qmp, dispCc, dp, tcsr, link, p0;
	BaldurDpAltEvent alt;
	uint32_t generation, serviceIrqs;
	bool dirty, testPattern, shared, retry, running;
	bool canSwitch, switchRequested;
	unsigned profile;
	uint8_t edid[128];
	unsigned edidLen, modeCount;
	BaldurDpTiming modes[BALDUR_DP_MAX_MODES];
};

DpState *volatile gDp = nullptr;
volatile uint32_t gDpStarted = 0U;

/* Under st->lock, or before the state is published. A new HPD generation
 * invalidates the previous EDID immediately, including a change on a dock
 * that stays connected to USB. These are probe results, not a framebuffer. */
void reportSink(DpState *st, const char *status)
{
	auto *r = IOService::getResourceService();
	if (!r) return;
	if (!st->edidLen) r->removeProperty("BaldurDPBaseEDID");
	r->setProperty("BaldurDPGeneration", __atomic_load_n(&st->generation, __ATOMIC_ACQUIRE), 32);
	r->setProperty("BaldurDPHPD", st->alt.connected);
	r->setProperty("BaldurDPMux", st->alt.mux_mode, 32);
	r->setProperty("BaldurDPPin", st->alt.pin_assign, 32);
	r->setProperty("BaldurDPReverse", st->alt.reverse);
	r->setProperty("BaldurDPModeCount", st->modeCount, 32);
	if (st->edidLen) r->setProperty("BaldurDPBaseEDID", st->edid, st->edidLen);
	r->setProperty("BaldurDPState", status);
}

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

/* One serialized probe. Save only the registers touched by this probe,
 * leaving other users' clock votes and existing USB switch state intact. */
struct AuxProbe {
	DpState *st;
	uint32_t generation;
	uintptr_t gcc, cc, dp, qmp, link, p0;
	uint8_t caps[16];
	uint32_t hostRails;
	uint32_t oldCfg, oldAux, oldPd, oldBias, oldMask, oldAuxCfg[10], oldCom[6];
	uint32_t oldCtrl, oldTimeout, oldLimits, oldPhy, oldReset;
	uint8_t fsaEn, fsaSel;
	bool savedClocks, changedCfg, savedPhy, savedController, savedSwitch;
	bool acquiredGdsc, acquiredAux, acquiredCom, acquiredRef;

	bool current() const {
		return generation == __atomic_load_n(&st->generation, __ATOMIC_ACQUIRE);
	}

	bool clocks()
	{
		if (!mapWin(st->gcc, BALDUR_GCC_PA, 0x60000U) ||
		    !mapWin(st->dispCc, BALDUR_DISPCC_PA, BALDUR_DISPCC_SIZE) ||
		    !mapWin(st->tcsr, 0x01FD5000ULL, 0x1000U) ||
		    !mapWin(st->qmp, BALDUR_USB_DP_QMPPHY_PA, BALDUR_USB_DP_QMPPHY_SIZE) ||
		    !mapWin(st->dp, BALDUR_DP0_AHB_PA, 0x1000U)) return false;
		gcc = st->gcc.va; cc = st->dispCc.va; dp = st->dp.va; qmp = st->qmp.va;
		const uint32_t disp = rd32(gcc, 0x27004U);
		if ((disp & kClockOff) && (disp & 3U) != 3U) {
			baldur_boot_log("BALDUR-DP: DISP_AHB off %08x\n", disp);
			return false;
		}
		const uint32_t domain = rd32(cc, 0x9000U), ahb = rd32(cc, 0x80C4U), mdp = rd32(cc, 0x8010U);
		const uint32_t link = rd32(cc, 0x805CU);
		baldur_boot_log("BALDUR-DP: mdss=%08x ahb=%08x mdp=%08x link=%08x\n", domain, ahb, mdp, link);
		if (!(domain & kPowerOn) || ((ahb | mdp) & kClockOff) || (link & 1U)) return false;
		oldCfg = rd32(cc, kDispCcDptx0AuxRcg + 4U);
		oldAux = rd32(cc, kDispCcDptx0AuxCbcr);
		savedClocks = true;
		if (oldCfg & 0x700U) {
			changedCfg = true;
			wr32(cc, kDispCcDptx0AuxRcg + 4U, (oldCfg & ~0x71fU) | 1U);
			wr32(cc, kDispCcDptx0AuxRcg, rd32(cc, kDispCcDptx0AuxRcg) | 1U);
			if (!waitMask(cc, kDispCcDptx0AuxRcg, 1U, 0U, 500U, 5U)) return false;
		}
		if (!(oldAux & 1U)) wr32(cc, kDispCcDptx0AuxCbcr, oldAux | 1U);
		if (!waitMask(cc, kDispCcDptx0AuxCbcr, kClockOff, 0U, 200U, 10U)) return false;

		uint32_t rails = hostRails;
		if (!st->shared) (void)baldur_rpmh_vote_usb_rails(&rails);
		uint32_t gdsc = rd32(gcc, 0x50018U);
		baldur_boot_log("BALDUR-DP: rpmh=%x USB3_PHY_GDSC=%08x AUX=%08x\n",
		                rails, gdsc, rd32(cc, kDispCcDptx0AuxCbcr));
		if (rails != 0xfU || !current()) return false;
		if (!(gdsc & kPowerOn)) {
			if (st->shared) return false; /* Never resume or collapse the host's PHY. */
			acquiredGdsc = (gdsc & 1U) != 0;
			wr32(gcc, 0x50018U, gdsc & ~1U);
			if (!waitMask(gcc, 0x50018U, kPowerOn, kPowerOn, 2000U, 10U)) return false;
		}
		acquiredAux = !(rd32(gcc, 0x39068U) & 1U);
		acquiredRef = !(rd32(st->tcsr.va, 0x4cU) & 1U);
		acquiredCom = !(rd32(gcc, 0x3906cU) & 1U);
		if (acquiredAux) wr32(gcc, 0x39068U, rd32(gcc, 0x39068U) | 1U);
		if (acquiredRef) wr32(st->tcsr.va, 0x4cU, rd32(st->tcsr.va, 0x4cU) | 1U);
		IODelay(10);
		if (acquiredCom) wr32(gcc, 0x3906cU, rd32(gcc, 0x3906cU) | 1U);
		return waitMask(gcc, 0x39068U, kClockOff, 0U, 200U, 10U) &&
		       waitMask(gcc, 0x3906cU, kClockOff, 0U, 200U, 10U);
	}

	bool routeSbu(bool reverse)
	{
		/* Verify SE5 and its wrapper clocks before touching GENI registers. */
		auto *vote = reinterpret_cast<volatile uint32_t *>(gcc + BALDUR_GCC_VOTE_REG_52008);
		if (baldur_gcc_52008_mmio_rmw(vote, BALDUR_GCC_OWNER_USBC,
		                                BALDUR_GCC_52008_USBC_MUX_ALL, 0U, nullptr, nullptr)) return false;
		static const uint32_t branches[] = {0x23140U, 0x23144U, 0x23148U, 0x2315CU, 0x18508U};
		for (uint32_t off : branches) {
			if (!waitMask(gcc, off, kClockOff, 0U, 200U, 10U)) {
				baldur_boot_log("BALDUR-DP: I2C5 clock off GCC+%x\n", off);
				return false;
			}
		}
		const unsigned bus = BALDUR_I2C_BUS_5_USBC;
		const uint8_t addr = BALDUR_FSA4480_ADDR_BOTTOM;
		baldur_boot_log("BALDUR-DP: reading FSA4480 I2C5 @%x\n", (unsigned)addr);
		if (baldur_i2c_reg_read8(bus, addr, 4U, &fsaEn) ||
		    baldur_i2c_reg_read8(bus, addr, 5U, &fsaSel)) return false;
		savedSwitch = true;
		uint8_t en = 0, sel = 0;
		if ((fsaEn & 0x60U) && baldur_i2c_reg_write8(bus, addr, 4U, fsaEn & ~0x60U)) return false;
		IODelay(50);
		if (baldur_fsa4480_set_mode(0U, 1U, reverse)) return false;
		IODelay(100);
		if (baldur_i2c_reg_read8(bus, addr, 4U, &en) || baldur_i2c_reg_read8(bus, addr, 5U, &sel))
			return false;
		baldur_boot_log("BALDUR-DP: FSA4480 en=%02x sel=%02x\n", (unsigned)en, (unsigned)sel);
		return (en & 0xf8U) == 0xf8U && (sel & 0x78U) == (reverse ? 0x78U : 0x18U);
	}

	bool init(bool reverse, bool combo)
	{
		const uintptr_t phy = qmp + BALDUR_QMP8_DP_PHY_OFF;
		const uintptr_t ser = qmp + BALDUR_QMP8_DP_SERDES_OFF;
		const uintptr_t aux = dp + kDpAuxOff;
		const uint32_t ver = rd32(dp, kDpHwVersion);
		baldur_boot_log("BALDUR-DP: AUX hw=%08x reverse=%u\n", ver, (unsigned)reverse);
		if (!ver || ver == 0xffffffffU) return false;
		for (unsigned i = 0; i < 6U; ++i) oldCom[i] = rd32(qmp, kComOffsets[i]);
		oldPd = rd32(phy, BALDUR_QMP_DP_PHY_PD_CTL);
		oldBias = rd32(ser, BALDUR_QMP_SERDES_BIAS_CLKBUF);
		oldMask = rd32(phy, BALDUR_QMP_DP_PHY_AUX_INT_MASK);
		for (unsigned i = 0; i < 10U; ++i) oldAuxCfg[i] = rd32(phy, BALDUR_QMP_DP_PHY_AUX_CFG0 + 4U*i);
		savedPhy = true;
		wr32(qmp, BALDUR_QMP_COM_POWER_DOWN_CTRL, oldCom[2] | 1U);
		wr32(qmp, BALDUR_QMP_COM_RESET_OVRD_CTRL, oldCom[5] | 3U);
		wr32(qmp, BALDUR_QMP_COM_TYPEC_CTRL, (st->shared ? oldCom[4] & ~3U : 0U) | 2U | (reverse ? 1U : 0U));
		/* D/F reserves the other pair for USB. Only the isolated test
		 * selects combo mode. The shared AUX probe preserves its host. */
		wr32(qmp, BALDUR_QMP_COM_PHY_MODE_CTRL, oldCom[0] | (combo ? 3U : 2U));
		wr32(qmp, BALDUR_QMP_COM_RESET_OVRD_CTRL, oldCom[5] & ~3U);
		wr32(qmp, BALDUR_QMP_COM_SWI_CTRL, oldCom[3] & ~3U);
		wr32(qmp, BALDUR_QMP_COM_SW_RESET, oldCom[1] & ~1U);

		oldCtrl = rd32(aux, kDpAuxCtrl);
		oldTimeout = rd32(aux, kDpAuxTimeout);
		oldLimits = rd32(aux, kDpAuxLimits);
		oldPhy = rd32(dp, kDpPhyCtrl);
		oldReset = rd32(dp, kDpSwReset);
		savedController = true;
		wr32(dp, kDpSwReset, oldReset | 1U);
		IOSleep(1);
		wr32(dp, kDpSwReset, oldReset & ~1U);
		wr32(aux, kDpAuxTimeout, 0xffffU);
		wr32(aux, kDpAuxLimits, 0xffffU);
		wr32(aux, kDpAuxCtrl, rd32(aux, kDpAuxCtrl) | 1U);
		/* PHY reset precedes configuration or the AUX settings are lost. */
		wr32(dp, kDpPhyCtrl, 5U);
		IOSleep(1);
		wr32(dp, kDpPhyCtrl, 0U);
		static const uint8_t cfg[] = {0x00,0x13,0xa4,0x00,0x0a,0x26,0x0a,0x03,0xb7,0x03};
		wr32(phy, BALDUR_QMP_DP_PHY_PD_CTL, 0x67U);
		wr32(ser, BALDUR_QMP_SERDES_BIAS_CLKBUF, 0x17U);
		for (unsigned i = 0; i < sizeof(cfg); ++i) {
			const uint32_t reg = BALDUR_QMP_DP_PHY_AUX_CFG0 + 4U*i;
			wr32(phy, reg, cfg[i]);
			if ((rd32(phy, reg) & 0xffU) != cfg[i]) return false;
		}
		wr32(phy, BALDUR_QMP_DP_PHY_AUX_INT_MASK, 0x1fU);
		return (rd32(phy, BALDUR_QMP_DP_PHY_PD_CTL) & 0x7fU) == 0x67U;
	}

	void restore()
	{
		if (savedController) {
			const uintptr_t aux = dp + kDpAuxOff;
			wr32(aux, kDpAuxTrans, 0U);
			wr32(aux, kDpAuxCtrl, oldCtrl);
			wr32(aux, kDpAuxTimeout, oldTimeout);
			wr32(aux, kDpAuxLimits, oldLimits);
			wr32(dp, kDpPhyCtrl, oldPhy);
			wr32(dp, kDpSwReset, oldReset);
		}
		if (savedPhy) {
			const uintptr_t phy = qmp + BALDUR_QMP8_DP_PHY_OFF;
			wr32(phy, BALDUR_QMP_DP_PHY_PD_CTL, oldPd);
			wr32(phy, BALDUR_QMP_DP_PHY_AUX_INT_MASK, oldMask);
			for (unsigned i = 0; i < 10U; ++i) wr32(phy, BALDUR_QMP_DP_PHY_AUX_CFG0 + 4U*i, oldAuxCfg[i]);
			wr32(qmp + BALDUR_QMP8_DP_SERDES_OFF, BALDUR_QMP_SERDES_BIAS_CLKBUF, oldBias);
			wr32(qmp, BALDUR_QMP_COM_RESET_OVRD_CTRL, oldCom[5] | 3U);
			static const unsigned order[] = {0, 4, 1, 3, 5, 2};
			for (unsigned i : order) wr32(qmp, kComOffsets[i], oldCom[i]);
		}
		if (savedSwitch) {
			const unsigned bus = BALDUR_I2C_BUS_5_USBC;
			const uint8_t addr = BALDUR_FSA4480_ADDR_BOTTOM;
			(void)baldur_i2c_reg_write8(bus, addr, 4U, fsaEn & ~0x60U);
			IODelay(50);
			(void)baldur_i2c_reg_write8(bus, addr, 5U, fsaSel);
			(void)baldur_i2c_reg_write8(bus, addr, 4U, fsaEn);
		}
		if (acquiredCom) wr32(gcc, 0x3906cU, rd32(gcc, 0x3906cU) & ~1U);
		if (acquiredRef) wr32(st->tcsr.va, 0x4cU, rd32(st->tcsr.va, 0x4cU) & ~1U);
		if (acquiredAux) wr32(gcc, 0x39068U, rd32(gcc, 0x39068U) & ~1U);
		if (acquiredGdsc) wr32(gcc, 0x50018U, rd32(gcc, 0x50018U) | 1U);
		if (savedClocks && !(oldAux & 1U)) wr32(cc, kDispCcDptx0AuxCbcr, oldAux);
		if (changedCfg) {
			wr32(cc, kDispCcDptx0AuxRcg + 4U, oldCfg);
			wr32(cc, kDispCcDptx0AuxRcg, rd32(cc, kDispCcDptx0AuxRcg) | 1U);
			(void)waitMask(cc, kDispCcDptx0AuxRcg, 1U, 0U, 500U, 5U);
		}
	}

	/* AHB interrupt status is grouped as status/ack/enable triples. Never
	 * enable interrupts or clear HPD while polling the AUX engine. */
	uint32_t status()
	{
		const uint32_t raw = rd32(dp, kDpIntrStat);
		const uint32_t bits = raw & kAuxStatusMask;
		if (bits) wr32(dp, kDpIntrStat, (bits << 1) | (raw & (kAuxStatusMask << 2)));
		// PLL_UNLOCK_DET is not an AUX reply. Acknowledge the latch
		// but continue polling if that was all we saw (board patch 0203).
		return bits & ~(1U << 24);
	}

	uint32_t transfer(bool i2c, bool read, uint32_t addr, uint8_t *buf, unsigned len)
	{
		if (!current() || !buf || !len || len > 16U || (!read && !i2c && !st->testPattern))
			return 1U << 31;
		const uintptr_t aux = dp + kDpAuxOff;
		(void)status();
		/* Only the read flag goes into the header. Native vs I2C is
		 * selected by AUX_TRANS_CTRL, not by the DPCD command nibble. */
		const uint32_t hdr[] = {((addr >> 16) & 15U) | (read ? 0x10U : 0U),
		                        (addr >> 8) & 0xffU, addr & 0xffU, len - 1U};
		for (unsigned i = 0; i < 4U; ++i)
			wr32(aux, kDpAuxData, (hdr[i] << 8) | (i ? 0U : 0x80000000U));
		if (!read) for (unsigned i = 0; i < len; ++i)
			wr32(aux, kDpAuxData, (uint32_t)buf[i] << 8);
		wr32(aux, kDpAuxTrans, 0U);
		wr32(aux, kDpPhyIntClear, 0x1fU);
		wr32(aux, kDpPhyIntClear, 0x9fU);
		wr32(aux, kDpPhyIntClear, 0U);
		wr32(aux, kDpAuxTrans, 0x200U | (i2c ? (read ? 0x500U : 0xd00U) : 0U));
		uint32_t intr = 0;
		for (unsigned i = 0; i < 250U && current(); ++i) {
			intr = status();
			if (intr) break;
			if (i < 20U) IODelay(10);
			else IOSleep(1);
		}
		wr32(aux, kDpAuxTrans, 0U);
		if (intr != kAuxDone) return intr ? intr : 1U << 31;
		if (read) {
			wr32(aux, kDpAuxData, 0x80000001U);
			(void)rd32(aux, kDpAuxData); /* reply command */
			for (unsigned i = 0; i < len; ++i) {
				const uint32_t word = rd32(aux, kDpAuxData);
				if (((word >> 16) & 0xffU) != i) return 1U << 30;
				buf[i] = (uint8_t)(word >> 8);
			}
		}
		return 0U;
	}

	bool sink(uint8_t *edid)
	{
		uint8_t dummy = 0;
		(void)transfer(false, true, 0x102U, &dummy, 1U);
		uint32_t rc = 0;
		for (unsigned n = 0; n < 8U && current(); ++n) {
			rc = transfer(false, true, 0U, caps, sizeof(caps));
			if (!rc || (rc & (1U << 31))) break;
			IODelay(500);
		}
		if (!current()) return false;
		baldur_boot_log("BALDUR-DP: DPCD rc=%08x aux=%08x rev=%02x rate=%02x lanes=%u\n", rc,
		                rd32(dp + kDpAuxOff, kDpAuxStatus), (unsigned)caps[0], (unsigned)caps[1], caps[2] & 31U);
		if (rc || !caps[0] || caps[0] == 0xffU) return false;
		for (unsigned i = 0; i < 128U; i += 16U) {
			for (unsigned n = 0; n < 4U; ++n) {
				if (!current()) return false;
				uint8_t offset = (uint8_t)i;
				rc = transfer(true, false, 0x50U, &offset, 1U);
				if (!rc && current()) rc = transfer(true, true, 0x50U, edid + i, 16U);
				if (!rc) break;
				IODelay(500);
			}
			if (rc) {
				baldur_boot_log("BALDUR-DP: EDID offset=%u rc=%08x\n", i, rc);
				return false;
			}
		}
		static const uint8_t header[8] = {0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0};
		unsigned sum = 0;
		for (unsigned i = 0; i < 128U; ++i) sum += edid[i];
		const bool headerOK = !memcmp(edid, header, sizeof(header));
		if (!headerOK || (sum & 0xffU)) {
			baldur_boot_log("BALDUR-DP: EDID invalid header_ok=%u checksum=%02x\n",
			                (unsigned)headerOK, sum & 0xffU);
			return false;
		}
		return true;
	}

#include "BaldurDpPhy.inc"
#include "BaldurDpPattern.inc"
#include "BaldurDpFrames.inc"
#include "BaldurDpTrain.inc"
};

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
			struct BaldurDpTiming &m = st->modes[st->modeCount];
			m.width         = hact;
			m.height        = vact;
			m.pclk_khz      = pclk10 * 10U;
			m.h_front_porch = (uint16_t)(d[8] | (((d[11] >> 6) & 3U) << 8));
			m.h_sync_width  = (uint16_t)(d[9] | (((d[11] >> 4) & 3U) << 8));
			if (hblk < (uint32_t)m.h_front_porch + m.h_sync_width) continue;
			m.h_back_porch  = (uint16_t)(hblk - m.h_front_porch - m.h_sync_width);
			m.v_front_porch = (uint16_t)((d[10] >> 4) | (((d[11] >> 2) & 3U) << 4));
			m.v_sync_width  = (uint16_t)((d[10] & 0xFU) | ((d[11] & 3U) << 4));
			if (vblk < (uint32_t)m.v_front_porch + m.v_sync_width) continue;
			++st->modeCount;
			m.v_back_porch  = (uint16_t)(vblk - m.v_front_porch - m.v_sync_width);
			m.hsync_pos     = (d[17] >> 1) & 1U;
			m.vsync_pos     = (d[17] >> 2) & 1U;
			uint64_t total  = (uint64_t)(hact + hblk) * (uint64_t)(vact + vblk);
			m.refresh_hz    = total ? (uint32_t)(((uint64_t)m.pclk_khz * 1000ULL + total / 2ULL) / total) : 60U;
		}
	}
}

void dpWorkerThread(void *arg, wait_result_t)
{
	auto *st = static_cast<DpState *>(arg);
	for (;;) {
		IOLockLock(st->lock);
		st->running = st->canSwitch = st->switchRequested = false;
		while (!st->dirty) IOLockSleep(st->lock, &st->dirty, THREAD_UNINT);
		st->dirty = false;
		st->running = true;
		const unsigned profile = st->profile;
		const BaldurDpAltEvent ev = st->alt;
		const bool retry = st->retry;
		AuxProbe probe = {};
		probe.st = st;
		probe.generation = __atomic_load_n(&st->generation, __ATOMIC_ACQUIRE);
		IOLockUnlock(st->lock);
		baldur_boot_log("BALDUR-DP: gen=%u connected=%u irq=%u mux=%u pin=%u reverse=%u\n",
		                probe.generation, (unsigned)ev.connected, (unsigned)ev.hpd_irq,
		                (unsigned)ev.mux_mode, (unsigned)ev.pin_assign, (unsigned)ev.reverse);
		if (!ev.connected) continue;
		IOSleep(retry || profile ? 500U : 100U);
		if (!probe.current()) continue;
		uint8_t edid[128] = {};
		const bool held = st->shared && baldur_usb_aux_acquire(&probe.hostRails);
		const bool allowed = !st->shared || held;
		const char *step = allowed ? "clocks" : "USB2";
		bool ok = false, triedSink = false, linkLost = false;
		if (allowed && probe.current() && probe.clocks() && probe.current()) {
			step = "FSA4480";
			if (probe.routeSbu(ev.reverse) && probe.current()) {
				step = "PHY";
				if (probe.init(ev.reverse, st->testPattern && ev.mux_mode == 3U) && probe.current()) {
					step = "DPCD/EDID";
					triedSink = true;
					ok = probe.sink(edid);
				}
			}
		}
		if (ok && probe.current()) {
			/* Report the base block before training. A disconnect during the
			 * 30 s test must not erase the evidence of a valid AUX read. */
			IOLockLock(st->lock);
			const bool valid = probe.current();
			if (valid) {
				memcpy(st->edid, edid, sizeof(edid));
				st->edidLen = sizeof(edid);
				parseEdidModes(st);
				reportSink(st, "edid-valid");
			}
			const unsigned count = valid ? st->modeCount : 0U;
			const BaldurDpTiming m = count ? st->modes[0] : BaldurDpTiming{};
			IOLockUnlock(st->lock);
			if (valid)
				baldur_boot_log("BALDUR-DP: EDID valid extensions=%u DTDs=%u first=%ux%u@%u pclk=%ukHz gen=%u\n",
				                (unsigned)edid[126], count, m.width, m.height, m.refresh_hz,
				                m.pclk_khz, probe.generation);
			if (st->testPattern && probe.current()) {
				step = "TPG";
				linkLost = probe.runPattern(ev, edid, profile);
			}
		}
		probe.restore();
		if (held) baldur_usb_aux_release();
		if (!probe.current())
			baldur_boot_log("BALDUR-DP: gen=%u superseded at %s, probe released\n", probe.generation, step);
		else if (linkLost) {
			/* Restart only after controller, PLL and AUX cleanup. A full
			 * plug gets at most three combinations. A D/F dock must never
			 * borrow the USB lanes, even if its receiver advertises four. */
			IOLockLock(st->lock);
			if (probe.current()) {
				const bool full = ev.mux_mode == 2U && (probe.caps[2] & 31U) >= 4U &&
				                  probe.caps[1] >= 0x14U;
				const bool next = full ? profile < 2U : !retry;
				if (next) {
					if (full) ++st->profile;
					st->dirty = st->retry = true;
				}
				reportSink(st, next ? "retraining" : "link-lost");
				baldur_boot_log("BALDUR-DP: training gen=%u profile=%u retry=%u\n",
				                probe.generation, profile, (unsigned)next);
			}
			IOLockUnlock(st->lock);
		} else if (!ok) {
			baldur_boot_log("BALDUR-DP: AUX probe stopped at %s\n", step);
			/* Some HDMI bridges assert HPD before DDC is ready. Retry once
			 * after releasing the PHY. A newer event cancels the retry. */
			IOLockLock(st->lock);
			if (probe.current()) {
				if (st->shared && triedSink && !retry) {
					st->dirty = st->retry = true;
					reportSink(st, "edid-retry");
				} else {
					st->edidLen = st->modeCount = 0U;
					reportSink(st, step);
				}
			}
			IOLockUnlock(st->lock);
		}
	}
}

} /* namespace */

extern "C" void
baldur_dp_notify_altmode(const BaldurDpAltEvent *ev)
{
	auto *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!st || !ev) return;
	IOLockLock(st->lock);
	const bool changed = ev->connected != st->alt.connected || ev->reverse != st->alt.reverse ||
	                     ev->mux_mode != st->alt.mux_mode || ev->pin_assign != st->alt.pin_assign;
	/* HPD_IRQ is a short service pulse, not a removal. The active worker
	 * owns AUX and samples DPCD status. Never reset the PHY on its behalf.
	 * In EDID-only mode a bridge can notify a downstream display change
	 * without an HPD low. Refresh the EDID, keeping the same route ID. */
	if (!changed && ev->connected && ev->hpd_irq) {
		++st->serviceIrqs;
		if (!st->testPattern) {
			st->retry = false;
			st->dirty = true;
			IOLockWakeup(st->lock, &st->dirty, false);
		}
	} else if (changed) {
		st->profile = 0;
		st->canSwitch = st->switchRequested = false;
		st->serviceIrqs = ev->hpd_irq ? 1U : 0U;
		st->alt = *ev;
		st->edidLen = st->modeCount = 0U;
		__atomic_add_fetch(&st->generation, 1U, __ATOMIC_RELEASE);
		st->retry = false;
		reportSink(st, ev->connected ? "probing" : (ev->pin_assign ? "hpd-low" : "disconnected"));
		st->dirty = true;
		IOLockWakeup(st->lock, &st->dirty, false);
	}
	IOLockUnlock(st->lock);
}

/* One explicit replay of the isolated pattern. Never queue behind
 * a live stream or upgrade the normal USB/AUX mode to transmitter. */
extern "C" bool baldur_dp_repeat_pattern(unsigned action)
{
	auto *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!st || !st->testPattern || st->shared) return false;
	IOLockLock(st->lock);
	const bool idle = action == 1U && !st->running;
	const bool change = action == 2U && st->running && st->canSwitch && !st->switchRequested;
	const bool ok = st->alt.connected && !st->dirty && (idle || change);
	if (ok && change) {
		st->switchRequested = true;
	} else if (ok) {
		st->profile = st->serviceIrqs = 0U;
		st->retry = false;
		st->dirty = true;
		IOLockWakeup(st->lock, &st->dirty, false);
	}
	IOLockUnlock(st->lock);
	return ok;
}

extern "C" void
baldur_dp_start(bool shared_usb2)
{
	if (__atomic_exchange_n(&gDpStarted, 1U, __ATOMIC_ACQ_REL)) return;
	auto *st = static_cast<DpState *>(IOMallocZeroData(sizeof(DpState)));
	if (!st) {
		baldur_boot_log("BALDUR-DP: AUX worker allocation failed\n");
		return;
	}
	uint32_t tpg = 0U;
	st->shared = shared_usb2;
	st->testPattern = !st->shared && PE_parse_boot_argn("tb-tpg", &tpg, sizeof(tpg)) && tpg == 1U;
	st->lock = IOLockAlloc();
	thread_t th = nullptr;
	if (st->lock && kernel_thread_start(dpWorkerThread, st, &th) == KERN_SUCCESS) {
		reportSink(st, "disconnected");
		__atomic_store_n(&gDp, st, __ATOMIC_RELEASE);
		thread_deallocate(th);
		baldur_boot_log("BALDUR-DP: AUX worker ready dp=2 tb-tpg=%u shared=%u, waiting for port0 HPD\n",
		                (unsigned)st->testPattern, (unsigned)st->shared);
		return;
	}
	if (st->lock) IOLockFree(st->lock);
	IOFreeData(st, sizeof(DpState));
	baldur_boot_log("BALDUR-DP: AUX worker unavailable\n");
}

extern "C" unsigned baldur_dp_get_edid(uint8_t *out, unsigned max_bytes)
{
	auto *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!st || !out) return 0U;
	IOLockLock(st->lock);
	const unsigned n = st->edidLen < max_bytes ? st->edidLen : max_bytes;
	memcpy(out, st->edid, n);
	IOLockUnlock(st->lock);
	return n;
}

extern "C" unsigned baldur_dp_get_modes(BaldurDpTiming *out, unsigned max_modes)
{
	auto *st = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
	if (!st || !out) return 0U;
	IOLockLock(st->lock);
	const unsigned n = st->modeCount < max_modes ? st->modeCount : max_modes;
	memcpy(out, st->modes, n * sizeof(BaldurDpTiming));
	IOLockUnlock(st->lock);
	return n;
}

/* AUX success is not a link or a scanout. Keep the ABI for the external
 * display service without claiming a connected framebuffer or touching the
 * internal display before an independent pipe and SMMU mapping exist. */
extern "C" bool baldur_dp_is_ready(void) { return false; }
extern "C" bool baldur_dp_get_active_mode(BaldurDpTiming *) { return false; }
extern "C" void baldur_dp_set_hotplug_cb(BaldurDpHotplugCb, void *) {}
extern "C" bool baldur_dp_set_mode(const BaldurDpTiming *, bool) { return false; }
extern "C" bool baldur_dp_dpu_start(const BaldurDpTiming *, uint32_t, uint32_t, bool) { return false; }
extern "C" bool baldur_dp_dpu_flip(uint32_t, uint32_t, uint32_t, uint32_t, bool) { return false; }
extern "C" void baldur_dp_dpu_stop(void) {}
