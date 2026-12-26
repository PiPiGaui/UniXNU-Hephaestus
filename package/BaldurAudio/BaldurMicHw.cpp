/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * WCD9395 + SoundWire swr2 + LPASS VA/TX Macro Dual Analog Microphone Driver.
 *
 * ZERO static C++ constructors (__mod_init_func absent), Gunyah EL2 safe
 * (single-instruction MMIO loads/stores + dsb sy).
 */
#include "BaldurMicHw.h"

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <stdint.h>

#include "../BaldurHardware.h"
#include "../BaldurPlatformIpc/BaldurPlatformIpc.h"

namespace {

constexpr uint64_t kTxMacroPhys = 0x06AE0000ULL;
constexpr uint64_t kVaMacroPhys = 0x07660000ULL;
constexpr uint64_t kSwr2Phys    = 0x07630000ULL;
constexpr uint64_t kLpiTlmmPhys = 0x07760000ULL;

/* LPASS TX / VA Macro registers */
constexpr uint32_t kTxmMclkCtl     = 0x000U;
constexpr uint32_t kTxmFsCntCtl    = 0x004U;
constexpr uint32_t kTxmSwrCtl      = 0x008U;
constexpr uint32_t kTxmTopCfg0     = 0x080U;
constexpr uint32_t kTxmFreqMclk    = 0x090U;
constexpr uint32_t kTxmSwrAmic0Ctl = 0x0D0U;
constexpr uint32_t kTxmSwrAmic1Ctl = 0x0D4U;

constexpr uint32_t txmAdcMuxCfg0(uint32_t dec) { return 0x100U + 0x08U * dec; }
constexpr uint32_t txmAdcMuxCfg1(uint32_t dec) { return 0x104U + 0x08U * dec; }
constexpr uint32_t txmPathCtl(uint32_t dec)    { return 0x400U + 0x80U * dec; }
constexpr uint32_t txmPathCfg0(uint32_t dec)   { return 0x404U + 0x80U * dec; }
constexpr uint32_t txmVolCtl(uint32_t dec)     { return 0x40CU + 0x80U * dec; }
constexpr uint32_t txmPathSec2(uint32_t dec)   { return 0x418U + 0x80U * dec; }
constexpr uint32_t txmPathSec7(uint32_t dec)   { return 0x42CU + 0x80U * dec; }
constexpr uint32_t txmTuningBase(uint32_t dec) { return 0x800U + 0x80U * dec; }

/* SoundWire v2.2.0 master (swr2) registers */
constexpr uint32_t kSwrHwVersion      = 0x0000U;
constexpr uint32_t kSwrCompCfg        = 0x0004U;
constexpr uint32_t kSwrLinkMgrEe      = 0x0018U;
constexpr uint32_t kSwrCmdFifoCfg     = 0x0314U;
constexpr uint32_t kSwrEnumCfg        = 0x0500U;
constexpr uint32_t kSwrFrameCtrl0     = 0x101CU;
constexpr uint32_t kSwrDpBlkCtrl1Num0 = 0x102CU;
constexpr uint32_t kSwrMcpCfg         = 0x1048U;
constexpr uint32_t kSwrMcpStatus      = 0x104CU;
constexpr uint32_t kSwrMcpSlvStatus   = 0x1090U;
constexpr uint32_t kSwrIntStatus      = 0x5000U;
constexpr uint32_t kSwrIntClear       = 0x5008U;
constexpr uint32_t kSwrCmdFifoWrCmd   = 0x5020U;
constexpr uint32_t kSwrCmdFifoRdCmd   = 0x5024U;
constexpr uint32_t kSwrCmdFifoRdFifo  = 0x5040U;
constexpr uint32_t kSwrCmdFifoStatus  = 0x5050U;
constexpr uint32_t kSwrClkCtrl        = 0x5060U;
constexpr uint32_t kSwrLinkStatus     = 0x5064U;
constexpr uint32_t kSwrIntSpecCmdDone = 1U << 10;

/* TB323FU verified SoundWire mapping (baldur-audio.dtsi):
 *   WCD TX DP1 -> swr2 master port 3 (lane 1, SI=3 for 4.8 MHz ADC_LP, offset1=0)
 *   ADC1 (AMIC1) = ch1 (BIT0) -> SWR_MIC4 (mux sel 5) -> DEC0
 *   ADC3 (AMIC4) = ch3 (BIT2) -> SWR_MIC6 (mux sel 7) -> DEC1 */
constexpr uint32_t kMicMasterPort = 3U;
constexpr uint32_t kMicSlavePort  = 1U;
constexpr uint32_t kMicLane       = 1U;
constexpr uint32_t kMicSi         = 3U; /* 9.6 MHz / (3+1) = 2.4 MHz PDM for ADC_LP */
constexpr uint32_t kMicFrameCtrl  = 0x0FU; /* 50 rows x 16 cols */
constexpr uint32_t kWcdMfg        = 0x0217U;
constexpr uint32_t kWcdPart       = 0x010EU;
constexpr uint32_t kWcdTxUnique   = 3U;

/* TB323FU audio.conf defaults: ADC1/ADC3 = 15 (+22.5 dB analog), TX_DEC = +10 dB digital */
constexpr uint8_t  kMicAdcVol = 15U;
constexpr uint8_t  kMicDecVol = 10U;

/* TB323FU decimator filter block tuning (patch 0035, baldur-audio.dtsi:246-248):
 * lowers idle capture noise floor from -47 dBFS flat white noise to -65 dBFS. */
struct TuningPair {
	uint32_t off;
	uint32_t val;
};
static const TuningPair kDecTuning[10] = {
	{ 0x00U, 0x41U }, { 0x10U, 0x4CU }, { 0x14U, 0x1DU }, { 0x18U, 0x7CU },
	{ 0x1CU, 0x3CU }, { 0x20U, 0x67U }, { 0x24U, 0x16U }, { 0x28U, 0x03U },
	{ 0x34U, 0x59U }, { 0x38U, 0x06U },
};

constexpr uint32_t swrDevId1(uint32_t m) { return 0x0530U + 8U * m; }
constexpr uint32_t swrDevId2(uint32_t m) { return 0x0534U + 8U * m; }
constexpr uint32_t swrFrameCtrl(uint32_t b) { return 0x101CU + 0x40U * b; }
constexpr uint32_t swrDpPortCtrl(uint32_t n, uint32_t b) { return 0x1124U + 0x100U * (n - 1U) + 0x40U * b; }
constexpr uint32_t swrDpPortCtrl2(uint32_t n, uint32_t b) { return 0x1128U + 0x100U * (n - 1U) + 0x40U * b; }
constexpr uint32_t swrDpHctrl(uint32_t n, uint32_t b) { return 0x1134U + 0x100U * (n - 1U) + 0x40U * b; }
constexpr uint16_t sdwDp1(uint16_t r) { return static_cast<uint16_t>(0x100U * kMicSlavePort + r); }
constexpr uint16_t sdwScpFrameCtrl(uint32_t b) { return static_cast<uint16_t>(0x60U + 0x10U * b); }
constexpr uint16_t sdwScpHostClkDiv2(uint32_t b) { return static_cast<uint16_t>(0xE0U + 0x10U * b); }

struct RegWin {
	IOMemoryMap *map;
	uintptr_t    va;
};

static bool
mapWin(uint64_t pa, uint64_t sz, RegWin &w)
{
	if (w.va) return true;
	IODeviceMemory *m = IODeviceMemory::withRange(pa, sz);
	if (!m) return false;
	w.map = m->map(kIOMapAnywhere | kIOMapInhibitCache);
	m->release();
	w.va = w.map ? static_cast<uintptr_t>(w.map->getVirtualAddress()) : 0U;
	return w.va != 0U;
}

static inline uint32_t
mmioRd(uintptr_t a)
{
	uint32_t v;
	__asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
	return v;
}

static inline void
mmioWr(uintptr_t a, uint32_t v)
{
	__asm__ volatile("str %w0, [%1]" :: "r"(v), "r"(a) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

static inline uint32_t regRd(const RegWin &w, uint32_t off) { return mmioRd(w.va + off); }
static inline void     regWr(const RegWin &w, uint32_t off, uint32_t v) { mmioWr(w.va + off, v); }
static inline void
regUpd(const RegWin &w, uint32_t off, uint32_t mask, uint32_t val)
{
	const uint32_t cur = regRd(w, off);
	const uint32_t nxt = (cur & ~mask) | (val & mask);
	if (nxt != cur) regWr(w, off, nxt);
}

static uint64_t
nowUs(void)
{
	uint64_t ns = 0ULL;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000ULL;
}

/* Pure POD zero-initialized state (no static C++ constructors). */
struct MicHwState {
	RegWin   txm;
	RegWin   va;
	RegWin   swr;
	RegWin   lpi;
	uint32_t channels;  /* 1 = AMIC1 mono, 2 = AMIC1+AMIC4 dual */
	uint32_t chMask;    /* 0x01 or 0x05 on WCD TX DP1 */
	uint32_t txDev;
	uint32_t rcmdId;
	uint32_t wcmdId;
	uint32_t curBank;
	uint32_t hpfFound[2];
	bool     prepared;
	bool     decStarted;
};

static MicHwState gMic = {};

static int32_t
swrRead(uint16_t reg)
{
	gMic.rcmdId = (gMic.rcmdId >= 14U) ? 1U : (gMic.rcmdId + 1U);
	const uint32_t cmd = static_cast<uint32_t>(reg) | (gMic.rcmdId << 16) |
	                     (gMic.txDev << 20) | (1U << 24);
	IODelay(100);
	regWr(gMic.swr, kSwrCmdFifoRdCmd, cmd);
	IODelay(250);
	uint32_t st = 0U;
	for (int i = 0; i < 20; ++i) {
		st = regRd(gMic.swr, kSwrCmdFifoStatus);
		if ((st >> 16) & 0x1FU) break;
		IODelay(500);
	}
	if (!((st >> 16) & 0x1FU)) return -1;
	const uint32_t data = regRd(gMic.swr, kSwrCmdFifoRdFifo);
	if (((data >> 8) & 0xFU) != (gMic.rcmdId & 0xFU)) return -1;
	return static_cast<int32_t>(data & 0xFFU);
}

static void
swrWrite(uint16_t reg, uint8_t val)
{
	gMic.wcmdId = (gMic.wcmdId >= 14U) ? 1U : (gMic.wcmdId + 1U);
	const uint32_t cmd = static_cast<uint32_t>(reg) | (gMic.wcmdId << 16) |
	                     (gMic.txDev << 20) | (static_cast<uint32_t>(val) << 24);
	regWr(gMic.swr, kSwrCmdFifoWrCmd, cmd);
	IODelay(100);
}

static bool
swrWriteCheck(uint16_t reg, uint8_t val, uint8_t checkMask)
{
	swrWrite(reg, val);
	const int32_t rd = swrRead(reg);
	return rd >= 0 && ((static_cast<uint32_t>(rd) & checkMask) == (static_cast<uint32_t>(val) & checkMask));
}

static bool
cdcField(uint16_t reg, uint8_t mask, uint8_t field)
{
	const int32_t was = swrRead(reg);
	if (was < 0) return false;
	const unsigned shift = static_cast<unsigned>(__builtin_ctz(mask));
	const uint8_t val = static_cast<uint8_t>(
	    (static_cast<uint32_t>(was) & ~mask) | ((static_cast<uint32_t>(field) << shift) & mask));
	if (val != static_cast<uint8_t>(was)) swrWrite(reg, val);
	const int32_t now = swrRead(reg);
	return now >= 0 && ((static_cast<uint32_t>(now) & mask) == (val & mask));
}

static bool
swrBankSwitch(void)
{
	const uint32_t next = gMic.curBank ^ 1U;
	const uint32_t v = regRd(gMic.swr, swrFrameCtrl(next));
	regWr(gMic.swr, swrFrameCtrl(next), (v & ~0xFFU) | kMicFrameCtrl);
	/* Broadcast SCP_FrameCtrl_B(next) to device 15 with command id 15 */
	regWr(gMic.swr, kSwrCmdFifoWrCmd,
	      static_cast<uint32_t>(sdwScpFrameCtrl(next)) | (0xFU << 16) | (15U << 20) | (kMicFrameCtrl << 24));
	for (int i = 0; i < 30 && ((regRd(gMic.swr, kSwrCmdFifoStatus) >> 8) & 0x1FU); ++i) {
		IODelay(500);
	}
	const uint64_t t0 = nowUs();
	uint32_t st = 0U, bank = gMic.curBank;
	while (nowUs() - t0 < 100000ULL) {
		st   = regRd(gMic.swr, kSwrIntStatus);
		bank = regRd(gMic.swr, kSwrMcpStatus) & 1U;
		if ((st & kSwrIntSpecCmdDone) || bank == next) break;
		IODelay(200);
	}
	IODelay(200);
	st   = regRd(gMic.swr, kSwrIntStatus);
	bank = regRd(gMic.swr, kSwrMcpStatus) & 1U;
	if (st & kSwrIntSpecCmdDone) regWr(gMic.swr, kSwrIntClear, kSwrIntSpecCmdDone);
	gMic.curBank = bank;
	return bank == next;
}

static bool
swrProgramBank(uint32_t b)
{
	bool ok = true;
	ok = ok && cdcField(sdwDp1(0x02U), 0x0FU, 0U);
	ok = ok && swrWriteCheck(sdwDp1(0x03U), 0x00U, 0x3FU);
	ok = ok && swrWriteCheck(sdwDp1(b ? 0x32U : 0x22U), static_cast<uint8_t>(kMicSi), 0xFFU);
	ok = ok && swrWriteCheck(sdwDp1(b ? 0x34U : 0x24U), 0x00U, 0xFFU); /* offset1 = 0 */
	ok = ok && swrWriteCheck(sdwDp1(b ? 0x38U : 0x28U), static_cast<uint8_t>(kMicLane), 0x07U);
	regWr(gMic.swr, swrDpPortCtrl(kMicMasterPort, b), kMicSi);
	regWr(gMic.swr, swrDpPortCtrl2(kMicMasterPort, b), kMicLane);
	regWr(gMic.swr, swrDpHctrl(kMicMasterPort, b), 0xF0U);
	regWr(gMic.swr, kSwrDpBlkCtrl1Num0, 0xFFFFFFFFU);
	ok = ok && swrWriteCheck(sdwScpHostClkDiv2(b), 0x01U, 0xFFU);
	return ok;
}

static bool
swrEnablePorts(uint32_t b, bool en)
{
	const uint8_t mask = en ? static_cast<uint8_t>(gMic.chMask) : 0U;
	bool ok = swrWriteCheck(sdwDp1(b ? 0x30U : 0x20U), mask, 0xFFU);
	uint32_t v = regRd(gMic.swr, swrDpPortCtrl(kMicMasterPort, b));
	v = en ? (v | (gMic.chMask << 24)) : (v & ~(0xFFU << 24));
	regWr(gMic.swr, swrDpPortCtrl(kMicMasterPort, b), v);
	return ok;
}

static bool
powerOnWcd9395(void)
{
	/* Ensure all 4 audio rails (L12B 1.8V, L15B 1.8V, L1G 1.2V, B1B bob1) are voted. */
	uint32_t mask = 0U;
	(void)baldur_rpmh_vote_audio_rails(&mask);
	if ((mask & 0x0EU) != 0x0EU) {
		baldur_boot_log("baldur-mic: audio rails incomplete mask=0x%x (want bits 1..3)\r\n", mask);
		return false;
	}
	if (baldur_tlmm_read_in(BALDUR_AUDIO_WCD_RST_GPIO) == 1) {
		baldur_boot_log("baldur-mic: WCD9395 rails=0x%x gpio%u already high\r\n",
		                mask, (unsigned)BALDUR_AUDIO_WCD_RST_GPIO);
		return true;
	}
	/* Active-low reset pulse: LOW 30 us -> HIGH 30 us -> 2 ms settle */
	(void)baldur_tlmm_config_gpio(BALDUR_AUDIO_WCD_RST_GPIO, true, false, 0U, 7U);
	IODelay(30);
	(void)baldur_tlmm_set_out(BALDUR_AUDIO_WCD_RST_GPIO, true);
	IODelay(30);
	IOSleep(2);
	const int hi = baldur_tlmm_read_in(BALDUR_AUDIO_WCD_RST_GPIO);
	baldur_boot_log("baldur-mic: WCD9395 powered rails=0x%x gpio%u=%d\r\n",
	                mask, (unsigned)BALDUR_AUDIO_WCD_RST_GPIO, hi);
	return hi == 1;
}

static bool
bringUpWcd9395Codec(bool dual)
{
	struct Step { uint16_t reg; uint8_t mask; uint8_t field; uint8_t delayMs; };
	/* Common WCD9395 bias + 1.8 V MICBIAS1..4 + AMIC1 (ADC1, ADC_LP=5) */
	static const Step kUpCommon[] = {
		{ 0x3001U, 0x80U, 1U, 0U },
		{ 0x3001U, 0x40U, 1U, 10U },
		{ 0x3001U, 0x40U, 0U, 0U },
		{ 0x3029U, 0xFFU, 0xA5U, 0U }, /* bandgap trim for v1.1+ (best effort) */
		{ 0x3140U, 0x3FU, 0x15U, 0U },
		{ 0x3141U, 0x3FU, 0x15U, 0U },
		{ 0x345BU, 0x02U, 1U, 0U },
		{ 0x31E1U, 0xF0U, 1U, 0U },
		{ 0x31E1U, 0x0FU, 4U, 0U },
		{ 0x31DFU, 0x1FU, 8U, 0U },
		{ 0x306BU, 0xE0U, 7U, 0U },
		{ 0x306EU, 0xE0U, 7U, 0U },
		{ 0x3071U, 0xE0U, 7U, 0U },
		{ 0x3074U, 0xE0U, 7U, 0U },
		{ 0x308FU, 0x01U, 0U, 0U },
		{ 0x30E2U, 0x80U, 0U, 0U },
		{ 0x30E2U, 0x40U, 0U, 0U },
		{ 0x30CEU, 0x10U, 1U, 0U },
		{ 0x30CEU, 0x02U, 1U, 0U },
		{ 0x3581U, 0xFFU, 0x05U, 0U },
		/* TB323FU baldur-audio.dtsi: ALL MICBIAS1..4 = 1.8 V (0x10 = (1800-1000)/50) */
		{ 0x3022U, 0x3FU, 0x10U, 0U },
		{ 0x3023U, 0x3FU, 0x10U, 0U },
		{ 0x3025U, 0x3FU, 0x10U, 0U },
		{ 0x3026U, 0x3FU, 0x10U, 0U },
		/* Clocks & MICBIAS LDO driver bias */
		{ 0x3409U, 0x80U, 1U, 0U },
		{ 0x3409U, 0x40U, 1U, 0U },
		{ 0x3409U, 0x20U, 1U, 0U },
		{ 0x3409U, 0x10U, 1U, 0U },
		{ 0x3408U, 0x10U, 1U, 0U },
		{ 0x3417U, 0x01U, 1U, 0U },
		{ 0x306CU, 0x07U, 1U, 0U },
		{ 0x306FU, 0x07U, 1U, 0U },
		{ 0x3072U, 0x07U, 1U, 0U },
		{ 0x3075U, 0x07U, 1U, 0U },
		/* Enable MICBIAS1 (1.8 V -> 0x50) */
		{ 0x3022U, 0xC0U, 1U, 1U },
		/* ADC1: CH1_AMIC1 (0x3127[2:0]=1) -> TX0 MODE = ADC_LP (0x3410[3:0]=5) */
		{ 0x3127U, 0x07U, 1U, 0U },
		{ 0x3408U, 0x08U, 1U, 0U },
		{ 0x3408U, 0x10U, 1U, 0U },
		{ 0x3457U, 0x02U, 1U, 0U }, /* FS_RATE_4P8 = 1 */
		{ 0x3457U, 0x01U, 0U, 0U }, /* NO_NOTCH = 0 */
		{ 0x300FU, 0x40U, 1U, 0U }, /* HPF1_INIT = 1 */
		{ 0x3410U, 0x0FU, 5U, 0U }, /* TX0 MODE = ADC_LP (5) */
		{ 0x3409U, 0x10U, 1U, 0U }, /* TX0 clk enable */
		{ 0x300FU, 0x40U, 0U, 0U }, /* HPF1_INIT = 0 */
	};

	/* Second analog mic on TB323FU: MICBIAS4 (1.8 V) + AMIC4 -> ADC3 (TX2 MODE = ADC_LP) */
	static const Step kUpMic4[] = {
		{ 0x3026U, 0xC0U, 1U, 1U }, /* Enable MICBIAS4 (1.8 V -> 0x50) */
		{ 0x3128U, 0x07U, 3U, 0U }, /* CH3_AMIC4 (index 3) */
		{ 0x3011U, 0x40U, 1U, 0U }, /* HPF3_INIT = 1 */
		{ 0x3411U, 0x0FU, 5U, 0U }, /* TX2 MODE = ADC_LP (5) */
		{ 0x3409U, 0x40U, 1U, 0U }, /* TX2 clk enable */
		{ 0x3011U, 0x40U, 0U, 0U }, /* HPF3_INIT = 0 */
	};

	const int32_t id1 = swrRead(0x3402U);
	for (unsigned i = 0U; i < sizeof(kUpCommon) / sizeof(kUpCommon[0]); ++i) {
		if (kUpCommon[i].reg == 0x3029U) {
			if (id1 > 0) (void)cdcField(kUpCommon[i].reg, kUpCommon[i].mask, kUpCommon[i].field);
			continue;
		}
		if (!cdcField(kUpCommon[i].reg, kUpCommon[i].mask, kUpCommon[i].field)) {
			baldur_boot_log("baldur-mic: WCD9395 step %u reg 0x%x failed\r\n", i, kUpCommon[i].reg);
			return false;
		}
		if (kUpCommon[i].delayMs) IOSleep(kUpCommon[i].delayMs);
	}
	if (dual) {
		for (unsigned i = 0U; i < sizeof(kUpMic4) / sizeof(kUpMic4[0]); ++i) {
			if (!cdcField(kUpMic4[i].reg, kUpMic4[i].mask, kUpMic4[i].field)) {
				baldur_boot_log("baldur-mic: WCD9395 AMIC4 step %u reg 0x%x failed\r\n",
				                i, kUpMic4[i].reg);
				return false;
			}
			if (kUpMic4[i].delayMs) IOSleep(kUpMic4[i].delayMs);
		}
	}
	return true;
}

} /* namespace */

extern "C" int
baldur_mic_hw_prepare(uint32_t channels)
{
	if (gMic.prepared) return 0;

	gMic.channels    = (channels == 1U) ? 1U : 2U;
	gMic.chMask      = (gMic.channels == 2U) ? 0x05U : 0x01U; /* BIT(0)=ADC1, BIT(2)=ADC3 */
	gMic.hpfFound[0] = 2U;
	gMic.hpfFound[1] = 2U;

	if (!powerOnWcd9395()) return -1;
	if (!mapWin(kTxMacroPhys, 0x4000ULL, gMic.txm) ||
	    !mapWin(kVaMacroPhys, 0x4000ULL, gMic.va) ||
	    !mapWin(kSwr2Phys, 0x10000ULL, gMic.swr) ||
	    !mapWin(kLpiTlmmPhys, 0x10000ULL, gMic.lpi)) {
		baldur_boot_log("baldur-mic: MMIO map failed\r\n");
		return -2;
	}

	/* 1. VA macro fsgen + SoundWire mic clock divider init */
	regUpd(gMic.va, kTxmMclkCtl, 0x1U, 0x1U);
	const uint32_t vaFs = regRd(gMic.va, kTxmFsCntCtl);
	regWr(gMic.va, kTxmFsCntCtl, (vaFs & ~3U) | 3U);
	regUpd(gMic.va, kTxmFsCntCtl, 0x3U, 0x1U);
	regUpd(gMic.va, kTxmTopCfg0, 0x2U, 0x2U);
	regUpd(gMic.va, kTxmSwrCtl, 0x1U, 0x1U);

	/* 2. TX macro clocks & SoundWire clock gate */
	regUpd(gMic.txm, kTxmSwrCtl, 0x2U, 0x2U);
	regUpd(gMic.txm, kTxmSwrCtl, 0x1U, 0x1U);
	regUpd(gMic.txm, kTxmSwrCtl, 0x2U, 0x0U);
	regWr(gMic.txm, kTxmFreqMclk, regRd(gMic.txm, kTxmFreqMclk) | 1U);
	regUpd(gMic.txm, kTxmMclkCtl, 0x1U, 0x1U);
	regUpd(gMic.txm, kTxmFsCntCtl, 0x1U, 0x1U);
	regUpd(gMic.txm, kTxmSwrCtl, 0x1U, 0x1U);

	const uint32_t swrVer = regRd(gMic.swr, kSwrHwVersion);
	if ((swrVer >> 24) != 2U) {
		baldur_boot_log("baldur-mic: swr2 unexpected hw_ver=0x%x\r\n", swrVer);
		return -3;
	}

	/* 3. Configure LPI TLMM pins 0,1,2,14 -> swr_tx_clk/data + bring up swr2 */
	const uint32_t compCfg = regRd(gMic.swr, kSwrCompCfg);
	const uint32_t linkSt  = regRd(gMic.swr, kSwrLinkStatus);
	const uint32_t clkCtl  = regRd(gMic.swr, kSwrClkCtrl);
	const bool running = ((compCfg & 1U) || (linkSt & 1U) || (clkCtl & 1U));
	if (!running) {
		static const uint32_t kPins[4] = { 0U, 1U, 2U, 14U };
		static const uint32_t kPull[4] = { 0U, 2U, 2U, 2U };
		for (unsigned i = 0U; i < 4U; ++i) {
			const uint32_t off = 0x1000U * kPins[i];
			const uint32_t cur = regRd(gMic.lpi, off);
			const uint32_t fn  = (cur >> 2) & 0xFU;
			if (fn == 0U || fn == 1U) {
				const uint32_t v = (cur & ~(0x3FFU | (3U << 11))) | kPull[i] | (1U << 2) | (1U << 11);
				regWr(gMic.lpi, off, v);
			}
		}
		regWr(gMic.swr, kSwrFrameCtrl0, kMicFrameCtrl);
		regWr(gMic.swr, kSwrEnumCfg, 1U);
		regUpd(gMic.swr, kSwrMcpCfg, 0x1FU << 17, 0x1FU << 17);
		regWr(gMic.swr, kSwrLinkMgrEe, 1U);
		regWr(gMic.swr, kSwrClkCtrl, 1U);
		regWr(gMic.swr, kSwrCmdFifoCfg, 7U | (1U << 31));
		regWr(gMic.swr, kSwrCompCfg, 1U);
		regWr(gMic.swr, kSwrCompCfg, 2U);
		regWr(gMic.swr, kSwrIntClear, 0xFFFFFFFFU);
		regWr(gMic.swr, kSwrCompCfg, 3U);
		for (unsigned i = 0U; i <= 100U && !(regRd(gMic.swr, kSwrLinkStatus) & 1U); ++i) {
			IODelay(500);
		}
	}

	/* 4. Enumerate WCD9395 TX SoundWire slave (mfg 0x0217, part 0x010e, unique 3) */
	const uint64_t t0 = nowUs();
	gMic.txDev = 0U;
	while (nowUs() - t0 < 500000ULL) {
		const uint32_t slv = regRd(gMic.swr, kSwrMcpSlvStatus);
		for (uint32_t m = 1U; m <= 11U; ++m) {
			if (((slv >> (2U * m)) & 3U) == 0U) continue;
			const uint32_t id1 = regRd(gMic.swr, swrDevId1(m));
			const uint32_t id2 = regRd(gMic.swr, swrDevId2(m));
			const uint64_t addr =
			    static_cast<uint64_t>((id2 >> 8) & 0xFFU) |
			    (static_cast<uint64_t>(id2 & 0xFFU) << 8) |
			    (static_cast<uint64_t>((id1 >> 24) & 0xFFU) << 16) |
			    (static_cast<uint64_t>((id1 >> 16) & 0xFFU) << 24) |
			    (static_cast<uint64_t>((id1 >> 8) & 0xFFU) << 32) |
			    (static_cast<uint64_t>(id1 & 0xFFU) << 40);
			const uint32_t uniq = static_cast<uint32_t>((addr >> 40) & 0xFU);
			const uint32_t mfg  = static_cast<uint32_t>((addr >> 24) & 0xFFFFU);
			const uint32_t part = static_cast<uint32_t>((addr >> 8) & 0xFFFFU);
			if (mfg == kWcdMfg && part == kWcdPart && uniq == kWcdTxUnique) {
				gMic.txDev = m;
				break;
			}
		}
		if (gMic.txDev) break;
		IOSleep(5);
	}
	if (!gMic.txDev) {
		baldur_boot_log("baldur-mic: WCD9395 TX not enumerated on swr2 (slv=0x%x link=0x%x)\r\n",
		                regRd(gMic.swr, kSwrMcpSlvStatus), regRd(gMic.swr, kSwrLinkStatus));
		return -4;
	}
	const int32_t chipId0 = swrRead(0x3401U);
	const int32_t chipId1 = swrRead(0x3402U);
	baldur_boot_log("baldur-mic: WCD9395 TX found dev=%u chipId=(0x%x,0x%x) swr2=0x%x ch=%u\r\n",
	                gMic.txDev, chipId0, chipId1, swrVer, gMic.channels);
	if (chipId0 < 0 || chipId1 < 0) return -5;

	/* 5. Bring up WCD9395 1.8 V MICBIAS + ADC1 (+ ADC3 when dual) in ADC_LP mode */
	if (!bringUpWcd9395Codec(gMic.channels == 2U)) return -6;

	/* 6. VA & TX macro defaults + ADC gain + DEC0 (SWR_MIC4) [& DEC1 (SWR_MIC6)] */
	for (uint32_t i = 0U; i < 3U; ++i) {
		regUpd(gMic.va, 0xD0U + 4U * i, 0xEEU, 0xCCU);
	}
	regWr(gMic.txm, kTxmSwrAmic0Ctl, 0U);
	regWr(gMic.txm, kTxmSwrAmic1Ctl, 0U);

	if (!cdcField(0x300EU, 0x1FU, kMicAdcVol)) return -7;
	if (gMic.channels == 2U && !cdcField(0x3010U, 0x1FU, kMicAdcVol)) return -7;

	static const uint32_t kSmicSel[2] = { 5U /* SWR_MIC4 */, 7U /* SWR_MIC6 */ };
	for (uint32_t d = 0U; d < gMic.channels; ++d) {
		regUpd(gMic.txm, txmPathSec7(d),   0x3FU, 0x0AU);
		regUpd(gMic.txm, txmAdcMuxCfg1(d), 0x03U, 1U);           /* TX DECn MUX = SWR_MIC */
		regUpd(gMic.txm, txmPathCfg0(d),   0x80U, 0U);           /* ADC_DMIC_SEL = 0 (AMIC) */
		regUpd(gMic.txm, txmAdcMuxCfg0(d), 0x0FU, kSmicSel[d]);  /* SWR_MIC4 / SWR_MIC6 */
		regUpd(gMic.txm, txmVolCtl(d),     0xFFU, kMicDecVol);   /* +10 dB digital gain */
		regUpd(gMic.txm, txmPathCtl(d),    0x0FU, 4U);           /* 48 kHz PCM */
	}

	/* 7. SoundWire prepare + enable stream (2 bank switches) on master port 3 lane 1 */
	gMic.curBank = regRd(gMic.swr, kSwrMcpStatus) & 1U;
	if (!swrProgramBank(gMic.curBank ^ 1U) || !swrBankSwitch()) {
		baldur_boot_log("baldur-mic: SoundWire prepare bank switch failed\r\n");
		return -8;
	}
	if (!swrProgramBank(gMic.curBank ^ 1U) || !swrEnablePorts(gMic.curBank ^ 1U, true) || !swrBankSwitch()) {
		baldur_boot_log("baldur-mic: SoundWire enable bank switch failed\r\n");
		return -9;
	}

	gMic.prepared = true;
	baldur_boot_log("baldur-mic: WCD9395 + swr2 READY (dev=%u port=%u lane=%u si=%u mask=0x%x bank=%u ch=%u)\r\n",
	                gMic.txDev, kMicMasterPort, kMicLane, kMicSi, gMic.chMask, gMic.curBank, gMic.channels);
	return 0;
}

extern "C" int
baldur_mic_hw_start_dec(void)
{
	if (!gMic.prepared) return -1;
	if (gMic.decStarted) {
		baldur_mic_hw_set_mute(0);
		return 0;
	}

	bool needHpfDelay = false;
	for (uint32_t d = 0U; d < gMic.channels; ++d) {
		/* Apply TB323FU decimator filter block tuning (0x800 + 0x80*d) BEFORE enabling dec */
		const uint32_t tuneBase = txmTuningBase(d);
		for (unsigned i = 0U; i < sizeof(kDecTuning) / sizeof(kDecTuning[0]); ++i) {
			regWr(gMic.txm, tuneBase + kDecTuning[i].off, kDecTuning[i].val);
		}
		regUpd(gMic.txm, txmPathCfg0(d), 0x06U, 0U);    /* ADC_MODE = 0 */
		regUpd(gMic.txm, txmPathCtl(d),  0x10U, 0x10U); /* PGA_MUTE = 1 */
		regUpd(gMic.txm, txmPathCtl(d),  0x20U, 0x20U); /* CLK_EN = 1 */
		gMic.hpfFound[d] = (regRd(gMic.txm, txmPathCfg0(d)) >> 5) & 3U;
		if (gMic.hpfFound[d] != 2U) {
			regUpd(gMic.txm, txmPathCfg0(d), 0x60U, 2U << 5); /* 150 Hz HPF during startup */
			regUpd(gMic.txm, txmPathSec2(d), 0x03U, 0x02U);
			regUpd(gMic.txm, txmPathSec2(d), 0x03U, 0x01U);
			needHpfDelay = true;
		}
	}
	if (needHpfDelay) {
		IOSleep(6);
	}
	for (uint32_t d = 0U; d < gMic.channels; ++d) {
		regWr(gMic.txm, txmVolCtl(d), regRd(gMic.txm, txmVolCtl(d)));
	}
	/* TB323FU ADC_LP uses 4.8 MHz SWR TX clock rate (0x3405 = 0x11 across both banks) */
	if (!cdcField(0x3405U, gMic.curBank ? 0xF0U : 0x0FU, 1U) ||
	    !cdcField(0x3405U, gMic.curBank ? 0x0FU : 0xF0U, 1U)) {
		baldur_boot_log("baldur-mic: SWR TX 4.8 MHz clock config failed (keeping PGA muted)\r\n");
		return -10;
	}

	for (uint32_t d = 0U; d < gMic.channels; ++d) {
		regUpd(gMic.txm, txmPathCtl(d), 0x10U, 0U); /* PGA_MUTE = 0 (live!) */
	}
	gMic.decStarted = true;
	baldur_boot_log("baldur-mic: TX DEC live (ch=%u hpf=%u/%u clk4p8=0x%x)\r\n",
	                gMic.channels, gMic.hpfFound[0], gMic.hpfFound[1],
	                (unsigned)swrRead(0x3405U));
	return 0;
}

extern "C" void
baldur_mic_hw_hpf_settle(void)
{
	if (!gMic.decStarted) return;
	for (uint32_t d = 0U; d < gMic.channels; ++d) {
		if (gMic.hpfFound[d] == 2U) continue;
		regUpd(gMic.txm, txmPathCfg0(d), 0x60U, gMic.hpfFound[d] << 5);
		regUpd(gMic.txm, txmPathSec2(d), 0x03U, 0x02U);
		regUpd(gMic.txm, txmPathSec2(d), 0x03U, 0x01U);
		gMic.hpfFound[d] = 2U;
	}
}

extern "C" void
baldur_mic_hw_set_mute(int muted)
{
	if (!gMic.decStarted) return;
	const uint32_t bit = muted ? 0x10U : 0U;
	for (uint32_t d = 0U; d < gMic.channels; ++d) {
		regUpd(gMic.txm, txmPathCtl(d), 0x10U, bit);
	}
}

extern "C" uint32_t
baldur_mic_hw_dev(void)
{
	return gMic.prepared ? gMic.txDev : 0U;
}
