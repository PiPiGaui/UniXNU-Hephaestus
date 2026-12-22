/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Dual Type-C USB 3.2/2.0 Controller Driver:
 *   - SM8850P DWC3 (0x0A600000, QSCRATCH 0x0A6F8800, GIC INTID 165, SMMU SID 0x40)
 *   - Bottom port0 (USB 3.2 10Gbps + DP Alt Mode) & Side port1 (USB 2.0)
 *   - TLMM GPIO 30 HS port mux (LOW = bottom port0, HIGH = side port1)
 *   - Dual FSA4480 on I2C5 (@0x43 bottom, @0x42 side; USB2 stays enabled in DP modes)
 *   - Kaanapali patch 0213 UTMI-as-PIPE clock toggle for 4-lane DP-only modes
 *   - Dual-port PMIC GLINK UCSI (owner 32779) + AltMode (owner 32780)
 *   - Runtime-adopted 26C5035r AppleUSBXDCI (Device) + AppleUSBXHCI (Host)
 *     using live OSMetaClass vtable adoption (zero fixed-VA .S bindings).
 */
#include <stdint.h>
#include <string.h>

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <ptrauth.h>
#include <sys/errno.h>

#include "../BaldurHardware.h"
#include "../BaldurPlatformIpc/BaldurPlatformIpc.h"
#include "../BaldurAudio/wuji_adsp_iface.h"
#include "BaldurQcomUcsi.h"
#include "BaldurQmpV8Tables.h"
#include "BaldurUsbDp.h"
#include "BaldurUsbSlots.h"

extern "C" {
void baldur_usb_cdc_quiesce(void) __attribute__((weak_import));
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *readback, uint64_t *router) __attribute__((weak_import));
IOReturn armcpu_spi_mask(uint32_t intid, bool masked) __attribute__((weak_import));
WujiAdspChannel *wuji_adsp_channel(const char *name, uint32_t intent_size,
                                   uint32_t intent_count, int initiator,
                                   const WujiAdspClient *client, void *ctx) __attribute__((weak_import));
int  wuji_adsp_send(WujiAdspChannel *channel, const void *data, uint32_t length) __attribute__((weak_import));
bool wuji_adsp_channel_is_up(const WujiAdspChannel *channel) __attribute__((weak_import));

volatile uint32_t native_usb_stats[54];
}

/* ---- Interrupt & Memory Nub for AppleUSBXDCI / AppleUSBXHCI ---- */
class BaldurUsbNub : public IOService {
	OSDeclareDefaultStructors(BaldurUsbNub)
	IOInterruptAction action_ = nullptr;
	OSObject *target_ = nullptr;
	void *refcon_ = nullptr;
	bool enabled_ = false;
	static BaldurUsbNub *volatile active_;

	static void spiHandler(void *)
	{
		native_usb_stats[11] = native_usb_stats[11] + 1U;
		BaldurUsbNub *n = __atomic_load_n(&active_, __ATOMIC_ACQUIRE);
		if (n && n->enabled_ && n->action_) {
			n->action_(n->target_, n->refcon_, n, 0);
		}
	}

	void syncMask()
	{
		if (armcpu_spi_mask) {
			(void)armcpu_spi_mask(32U + BALDUR_USB_SPI, !(enabled_ && action_ != nullptr));
		}
	}

public:
	static void route(BaldurUsbNub *n)
	{
		__atomic_store_n(&active_, n, __ATOMIC_RELEASE);
		if (armcpu_spi_attach && n) {
			static volatile uint32_t attached = 0U;
			if (!__atomic_exchange_n(&attached, 1U, __ATOMIC_ACQ_REL)) {
				(void)armcpu_spi_attach(32U + BALDUR_USB_SPI, false, spiHandler, nullptr, nullptr, nullptr);
			}
		}
		if (n) n->syncMask();
		else if (armcpu_spi_mask) (void)armcpu_spi_mask(32U + BALDUR_USB_SPI, true);
	}

	IOReturn getInterruptType(int source, int *type) override
	{
		if (source != 0 || !type) return kIOReturnNoInterrupt;
		*type = kIOInterruptTypeLevel;
		return kIOReturnSuccess;
	}

	IOReturn registerInterrupt(int source, OSObject *target, IOInterruptAction handler, void *refcon) override
	{
		if (source != 0 || !handler) return kIOReturnNoInterrupt;
		target_ = target;
		action_ = handler;
		refcon_ = refcon;
		enabled_ = true;
		syncMask();
		return kIOReturnSuccess;
	}

	IOReturn unregisterInterrupt(int source) override
	{
		if (source != 0) return kIOReturnNoInterrupt;
		enabled_ = false;
		syncMask();
		action_ = nullptr;
		target_ = nullptr;
		refcon_ = nullptr;
		return kIOReturnSuccess;
	}

	IOReturn enableInterrupt(int source) override
	{
		if (source != 0) return kIOReturnNoInterrupt;
		enabled_ = true;
		syncMask();
		return kIOReturnSuccess;
	}

	IOReturn disableInterrupt(int source) override
	{
		if (source != 0) return kIOReturnNoInterrupt;
		enabled_ = false;
		syncMask();
		return kIOReturnSuccess;
	}
};
BaldurUsbNub *volatile BaldurUsbNub::active_ = nullptr;
OSDefineMetaClassAndStructors(BaldurUsbNub, IOService)

namespace {

constexpr uint64_t kCorePa     = BALDUR_USB_DWC3_PA;
constexpr uint64_t kAppleWinPa = BALDUR_USB_DWC3_PA + 0xC000ULL;
constexpr uint64_t kQscratchPa = BALDUR_USB_QSCRATCH_PA;
constexpr uint64_t kGccPa      = BALDUR_GCC_PA;
constexpr uint64_t kTcsrPa     = 0x01FD5000ULL;

/* SM8850P GCC USB30_PRIM registers */
constexpr uint32_t kGccUsbGdsc       = 0x00039004U;
constexpr uint32_t kGccUsbMasterCbcr = 0x00039018U;
constexpr uint32_t kGccUsbSleepCbcr  = 0x00039028U;
constexpr uint32_t kGccUsbUtmiCbcr   = 0x0003902CU;
constexpr uint32_t kGccUsbPipeCbcr   = 0x00039070U;
constexpr uint32_t kGccUsbPipeClkSrc = 0x00039074U;
constexpr uint32_t kGccUsbCfgNocCbcr = 0x00039090U;
constexpr uint32_t kGccUsbAggreCbcr  = 0x00039094U;

/* QSCRATCH offsets */
constexpr uint32_t kQsGenCfg    = 0x08U;
constexpr uint32_t kQsHsPhyCtrl = 0x10U;
constexpr uint32_t kQsSsPhyCtrl = 0x30U;

/* FSA4480 registers (on I2C5 @ 0x43 bottom / 0x42 side) */
constexpr uint8_t kFsaRegDevId     = 0x00U;
constexpr uint8_t kFsaRegSwEnable  = 0x04U;
constexpr uint8_t kFsaRegSwSelect  = 0x05U;
constexpr uint8_t kFsaEnableDev    = 0x80U;
constexpr uint8_t kFsaEnableSbu    = 0x60U;
constexpr uint8_t kFsaEnableUsb    = 0x18U;
constexpr uint8_t kFsaSelSbuRev    = 0x60U;
constexpr uint8_t kFsaSelUsb       = 0x18U;

/* PMIC GLINK AltMode protocol constants (owner 32780) */
constexpr uint32_t kAltOwner       = 32780U;
constexpr uint32_t kAltOpSc8180Ind = 0x13U;
constexpr uint32_t kAltOpWriteReq  = 0x15U;
constexpr uint32_t kAltOpNotifyInd = 0x16U;
constexpr uint32_t kAltCmdPanEn    = 0x10U;
constexpr uint32_t kAltCmdPanAck   = 0x11U;

struct RegWin {
	IOMemoryMap      *map = nullptr;
	volatile uint32_t *va = nullptr;
};

RegWin gGcc, gScratch, gGlobals, gQmpPhy, gSmmu;
IOLock *gPhyMuxLock = nullptr;
IOLock *gRoleLock   = nullptr;
volatile uint32_t gUsbStarted = 0U;
volatile uint8_t  gActivePortMux = 0U; /* 0=bottom, 1=side */
volatile uint32_t gDpModeActive  = 0U;
volatile uint32_t gDpFourLane    = 0U;
volatile uint32_t gDpReverse     = 0U;
bool gHostOnly = false;
bool gSuperSpeed = false;

enum UsbRole : int { kRoleNone = 0, kRoleDevice = 1, kRoleHost = 2 };
int gRoleWanted  = kRoleNone;
int gRoleApplied = kRoleNone;
int gCoreRole    = kRoleDevice;

BaldurUsbNub *gDeviceNub = nullptr;
BaldurUsbNub *gHostNub   = nullptr;
IOService    *gDeviceObj = nullptr;
IOService    *gHostObj   = nullptr;

/* Runtime-adopted AppleUSBXDCI & AppleUSBXHCI vtables */
const OSMetaClass *gXdciMeta = nullptr;
uintptr_t gXdciOrigVt = 0, gXdciSlide = 0;
uint64_t *gXdciCustomVt = nullptr;

const OSMetaClass *gXhciMeta = nullptr;
uintptr_t gXhciOrigVt = 0, gXhciSlide = 0;
uint64_t *gXhciCustomVt = nullptr;

/* PMIC GLINK UCSI + AltMode runtime */
WujiAdspChannel *gPmicCh = nullptr;
QcomUcsi gUcsi = {};
uint8_t gAltPanAcked = 0U;

inline void barrier() { __asm__ volatile("dsb sy" ::: "memory"); }

bool mapWin(RegWin &w, uint64_t pa, uint64_t bytes)
{
	if (w.va) return true;
	IODeviceMemory *d = IODeviceMemory::withRange(pa, bytes);
	w.map = d ? d->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
	if (d) d->release();
	w.va = w.map ? reinterpret_cast<volatile uint32_t *>(w.map->getVirtualAddress()) : nullptr;
	return w.va != nullptr;
}

bool waitBits(volatile uint32_t *reg, uint32_t mask, uint32_t want, unsigned ms)
{
	for (unsigned i = 0; i < ms * 10U; ++i) {
		if ((*reg & mask) == want) return true;
		IODelay(100);
	}
	return (*reg & mask) == want;
}

void setStage(int s) { native_usb_stats[0] = (uint32_t)s; }

/* ---- Runtime Live-Vtable Adoption Helpers ---- */
template <typename Fn>
Fn origSlot(uintptr_t origVt, const uint16_t *divs, unsigned slot)
{
	const volatile uint64_t *entries = reinterpret_cast<const volatile uint64_t *>(origVt);
	uintptr_t mod = ptrauth_blend_discriminator((void *)&entries[slot], divs[slot]);
	void *fn = ptrauth_auth_and_resign((void *)(uintptr_t)entries[slot],
	                                   ptrauth_key_function_pointer, mod,
	                                   ptrauth_key_function_pointer, 0);
	return reinterpret_cast<Fn>(fn);
}

void installSlot(uint64_t *table, const uint16_t *divs, unsigned slot, void *fn)
{
	void *stripped = ptrauth_strip(fn, ptrauth_key_function_pointer);
	uint64_t disc = ptrauth_blend_discriminator(&table[slot], divs[slot]);
	table[slot] = (uint64_t)(uintptr_t)ptrauth_sign_unauthenticated(
	    stripped, ptrauth_key_function_pointer, disc);
}

bool resolveClass(const char *clsName, const char *kextId, uint32_t wantSize,
                  uint64_t fixMetaVa, uint64_t fixVtVa, uint32_t slotCount,
                  const OSMetaClass **metaOut, uintptr_t *vtOut, uintptr_t *slideOut)
{
	const OSSymbol *sym = OSSymbol::withCString(clsName);
	const OSMetaClass *meta = sym ? OSMetaClass::getMetaClassWithName(sym) : nullptr;
	if (!meta && kextId) {
		OSReturn lr = OSKextLoadKextWithIdentifier(kextId);
		native_usb_stats[21] = (uint32_t)lr;
		meta = sym ? OSMetaClass::getMetaClassWithName(sym) : nullptr;
	}
	if (sym) sym->release();
	if (!meta || meta->getClassSize() != wantSize) return false;
	uintptr_t slide = reinterpret_cast<uintptr_t>(meta) - (uintptr_t)fixMetaVa;
	uintptr_t vt = (uintptr_t)fixVtVa + slide;
	if (!vt || (vt & 7U) != 0U) return false;
	const volatile uint64_t *w = reinterpret_cast<const volatile uint64_t *>(vt);
	for (unsigned i = 0; i < slotCount; ++i) {
		uintptr_t addr = (uintptr_t)ptrauth_strip((void *)(uintptr_t)w[i], ptrauth_key_function_pointer);
		if ((addr >> 48) != 0xFFFFU || (addr & 3U) != 0U) return false;
	}
	*metaOut = meta;
	*vtOut = vt;
	*slideOut = slide;
	return true;
}

uint64_t *cloneVtable(uintptr_t origVt, const uint16_t *divs, uint32_t count)
{
	uint64_t *tbl = static_cast<uint64_t *>(IOMallocZeroData(sizeof(uint64_t) * count));
	if (!tbl) return nullptr;
	const uint64_t *src = reinterpret_cast<const uint64_t *>(origVt);
	for (uint32_t i = 0; i < count; ++i) {
		void *stripped = ptrauth_strip((void *)(uintptr_t)src[i], ptrauth_key_function_pointer);
		uint64_t disc = ptrauth_blend_discriminator(&tbl[i], divs[i]);
		tbl[i] = (uint64_t)(uintptr_t)ptrauth_sign_unauthenticated(
		    stripped, ptrauth_key_function_pointer, disc);
	}
	return tbl;
}

/* ---- Hardware Bring-Up ---- */
void vbusOverride(bool on)
{
	if (!gScratch.va) return;
	volatile uint32_t *hs = gScratch.va + kQsHsPhyCtrl / 4U;
	uint32_t v = *hs;
	if (on) v |= (1U << 11) | (1U << 12) | (1U << 20);
	else    v &= ~((1U << 11) | (1U << 12) | (1U << 20));
	*hs = v;
	barrier();
	native_usb_stats[10] = *hs;
}

bool enableSm8850Clocks()
{
	uint32_t railMask = 0U;
	(void)baldur_rpmh_vote_usb_rails(&railMask);
	native_usb_stats[9] = railMask;

	if (!mapWin(gGcc, kGccPa, 0x60000ULL)) return false;
	volatile uint32_t *gdsc = gGcc.va + kGccUsbGdsc / 4U;
	*gdsc = (*gdsc & ~1U) | (1U << 11); /* clear SW_COLLAPSE, set RETAIN_FF */
	barrier();
	(void)waitBits(gdsc, 0x80000000U, 0x80000000U, 50U);
	native_usb_stats[5] = *gdsc;

	static const uint32_t kCbcrs[] = {
		kGccUsbMasterCbcr, kGccUsbSleepCbcr, kGccUsbUtmiCbcr,
		kGccUsbPipeCbcr, kGccUsbCfgNocCbcr, kGccUsbAggreCbcr,
	};
	for (unsigned i = 0; i < sizeof(kCbcrs) / sizeof(kCbcrs[0]); ++i) {
		volatile uint32_t *r = gGcc.va + kCbcrs[i] / 4U;
		*r = *r | 1U;
		barrier();
		(void)waitBits(r, 0x80000000U, 0U, 20U);
	}
	RegWin tcsr = {};
	if (mapWin(tcsr, kTcsrPa, 0x1000ULL)) {
		tcsr.va[0x5CU / 4U] = tcsr.va[0x5CU / 4U] | 1U;
		barrier();
		tcsr.map->release();
	}
	return true;
}

bool setupUsbSmmuIdentity()
{
	if (!mapWin(gSmmu, BALDUR_APPS_SMMU_PA, BALDUR_APPS_SMMU_SIZE)) return false;
	if (baldur_apps_smmu_lock() != 0) return false;
	uint32_t id0 = gSmmu.va[0x20U / 4U];
	uint32_t id1 = gSmmu.va[0x24U / 4U];
	uint32_t numSmr = id0 & 0xFFU;
	uint32_t numCb  = id1 & 0xFFU;
	uint32_t pageSz = (id1 & (1U << 31)) ? 0x10000U : 0x1000U;
	uint32_t foundSlot = 0xFFFFU;
	for (uint32_t s = 0; s < numSmr; ++s) {
		uint32_t smr = gSmmu.va[(0x800U + s * 4U) / 4U];
		if ((smr & (1U << 31)) != 0U && (smr & 0x7FFFU) == BALDUR_USB_SMMU_SID) {
			foundSlot = s;
			break;
		}
	}
	if (foundSlot == 0xFFFFU) {
		for (uint32_t s = 1U; s < numSmr; ++s) {
			uint32_t smr = gSmmu.va[(0x800U + s * 4U) / 4U];
			if ((smr & (1U << 31)) == 0U) {
				foundSlot = s;
				break;
			}
		}
	}
	if (foundSlot != 0xFFFFU && numCb > 2U) {
		/* Allocate clean high bypass slot (S2CR type=1 bypass with SHCFG=3 inner-shareable) */
		uint32_t smrVal = (1U << 31) | (BALDUR_USB_SMMU_SID & 0x7FFFU);
		uint32_t s2crVal = (1U << 16) | (3U << 22); /* TYPE=BYPASS, SHCFG=OSH/ISH */
		gSmmu.va[(0x800U + foundSlot * 4U) / 4U] = smrVal;
		gSmmu.va[(0xC00U + foundSlot * 4U) / 4U] = s2crVal;
		barrier();
		native_usb_stats[7] = foundSlot | ((numCb - 1U) << 16);
	}
	(void)pageSz;
	baldur_apps_smmu_unlock();
	return foundSlot != 0xFFFFU;
}

/* ---- Runtime-Adopted AppleUSBXDCI (Device Mode) Overrides ---- */
inline uint32_t xdciRd(void *self, uint32_t off)
{
	volatile uint32_t *base = *reinterpret_cast<volatile uint32_t **>(static_cast<uint8_t *>(self) + 0x450U);
	return base ? base[off / 4U] : 0U;
}
inline void xdciWr(void *self, uint32_t off, uint32_t val)
{
	volatile uint32_t *base = *reinterpret_cast<volatile uint32_t **>(static_cast<uint8_t *>(self) + 0x450U);
	if (base) { base[off / 4U] = val; barrier(); }
}

bool xdciStart(IOService *self, IOService *provider)
{
	uint8_t *raw = reinterpret_cast<uint8_t *>(self);
	IOMemoryMap *m = provider->mapDeviceMemoryWithIndex(0, kIOMapInhibitCache);
	if (!m) return false;
	*reinterpret_cast<IOMemoryMap **>(raw + 0x448U) = m;
	*reinterpret_cast<uint64_t *>(raw + 0x450U) = m->getVirtualAddress();
	typedef bool (*StartFn)(IOService *, IOService *);
	return origSlot<StartFn>(gXdciOrigVt, baldur_xdci_slot_diversity, 190U)(self, provider);
}

bool xdciKeepConfigs(void *) { return false; }
bool xdciTransportActive(void *) { return true; }

IOReturn xdciPowerOn(void *self)
{
	native_usb_stats[12] = native_usb_stats[12] + 1U;
	vbusOverride(true);
	native_usb_stats[15] = xdciRd(self, 0x70CU);
	return kIOReturnSuccess;
}

IOReturn xdciPowerOff(void *)
{
	native_usb_stats[13] = native_usb_stats[13] + 1U;
	vbusOverride(false);
	return kIOReturnSuccess;
}

void xdciParameters(void *self)
{
	uint32_t *f = reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(self) + 0x2628U);
	f[0] = 1U; f[1] = 0U; f[2] = 4U; f[3] = 4U;
}

IOReturn xdciControllerReset(void *self)
{
	typedef IOReturn (*RstFn)(void *);
	IOReturn r = origSlot<RstFn>(gXdciOrigVt, baldur_xdci_slot_diversity, 379U)(self);
	native_usb_stats[14] = (uint32_t)r;
	if (r != kIOReturnSuccess) return r;
	uint32_t *f = reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(self) + 0x2628U);
	uint32_t gctl = xdciRd(self, 0x110U);
	f[1] = gctl >> 19;
	xdciWr(self, 0x110U, (gctl & ~(3U << 12)) | (2U << 12) | 1U);
	uint32_t hw0 = xdciRd(self, 0x140U);
	uint32_t hw6 = xdciRd(self, 0x158U);
	uint32_t hw7 = xdciRd(self, 0x15CU);
	uint32_t mdw = ((hw0 >> 8) & 0xFFU) | (((hw6 >> 8) & 3U) << 8);
	uint32_t ram2 = hw7 >> 16;
	uint32_t nump = (ram2 * mdw / 8U > 40U) ? ((ram2 * mdw / 8U - 40U) / 1024U) : 1U;
	f[2] = (nump > 16U) ? 16U : (nump ? nump : 1U);
	xdciWr(self, 0x200U, xdciRd(self, 0x200U) & ~((1U << 6) | (1U << 8)));
	xdciWr(self, 0x2C0U, xdciRd(self, 0x2C0U) & ~(1U << 17));
	xdciWr(self, 0x700U, xdciRd(self, 0x700U) & ~7U); /* HS/SS per PHY */
	return r;
}

uint32_t xdciPeriodicUsage(void *self)
{
	return *reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(self) + 0x58CU) != 0U;
}
void xdciPeriodicSet(void *, uint32_t) {}

IOService *allocAdoptedXdci()
{
	if (!gXdciMeta) {
		if (!resolveClass("AppleUSBXDCI", "com.apple.driver.AppleUSBXDCI",
		                  BALDUR_XDCI_INSTANCE_SIZE, BALDUR_XDCI_METACLASS_VA,
		                  BALDUR_XDCI_VTABLE_VA, BALDUR_XDCI_SLOT_COUNT,
		                  &gXdciMeta, &gXdciOrigVt, &gXdciSlide)) {
			return nullptr;
		}
		gXdciCustomVt = cloneVtable(gXdciOrigVt, baldur_xdci_slot_diversity, BALDUR_XDCI_SLOT_COUNT);
		if (!gXdciCustomVt) return nullptr;
		installSlot(gXdciCustomVt, baldur_xdci_slot_diversity, 190U, (void *)&xdciStart);
		installSlot(gXdciCustomVt, baldur_xdci_slot_diversity, 283U, (void *)&xdciKeepConfigs);
		installSlot(gXdciCustomVt, baldur_xdci_slot_diversity, 371U, (void *)&xdciTransportActive);
		installSlot(gXdciCustomVt, baldur_xdci_slot_diversity, 372U, (void *)&xdciPowerOn);
		installSlot(gXdciCustomVt, baldur_xdci_slot_diversity, 373U, (void *)&xdciPowerOff);
		installSlot(gXdciCustomVt, baldur_xdci_slot_diversity, 374U, (void *)&xdciParameters);
		installSlot(gXdciCustomVt, baldur_xdci_slot_diversity, 379U, (void *)&xdciControllerReset);
		installSlot(gXdciCustomVt, baldur_xdci_slot_diversity, 381U, (void *)&xdciPeriodicUsage);
		installSlot(gXdciCustomVt, baldur_xdci_slot_diversity, 382U, (void *)&xdciPeriodicSet);
	}
	void *mem = IOMallocZeroData(BALDUR_XDCI_INSTANCE_SIZE);
	if (!mem) return nullptr;
	typedef void (*C2Fn)(void *, const OSMetaClass *);
	uintptr_t c2Addr = (uintptr_t)BALDUR_XDCI_C2_VA + gXdciSlide;
	C2Fn c2 = reinterpret_cast<C2Fn>(ptrauth_sign_unauthenticated(
	    (void *)c2Addr, ptrauth_key_function_pointer, 0));
	c2(mem, gXdciMeta);
	uint64_t vdisc = ptrauth_blend_discriminator(mem, 0xCDA1U);
	*reinterpret_cast<uintptr_t *>(mem) = (uintptr_t)ptrauth_sign_unauthenticated(
	    gXdciCustomVt, ptrauth_key_cxx_vtable_pointer, vdisc);
	return reinterpret_cast<IOService *>(mem);
}

/* ---- Runtime-Adopted AppleUSBXHCI (Host Mode) Overrides ---- */
uint32_t xhciDesiredPower(void *) { return 3U; }

uint32_t xhciRead32(void *, void *base, uint32_t off)
{
	return *reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base) + off);
}

uint64_t xhciRead64(void *, void *base, uint32_t off)
{
	volatile uint32_t *at = reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base) + off);
	uint64_t lo = at[0];
	return lo | ((uint64_t)at[1] << 32);
}

void xhciWrite32(void *, void *base, uint32_t off, uint32_t val)
{
	volatile uint32_t *at = reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base) + off);
	const uint32_t rel = (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(base)) + off) & 0x3FFFU;
	uint32_t finalVal = val;
	if (rel == 0x420U || rel == 0x430U) {
		const uint32_t oldVal = *at;
		const bool activeConn = (oldVal & 3U) == 3U;
		const bool reqU3 = ((val & (1U << 9)) != 0U) && ((val & (1U << 16)) != 0U) && (((val >> 5) & 0xFU) == 3U);
		if (activeConn && reqU3) {
			finalVal = val & ~(1U << 16); /* U3 suspend guard on active root ports */
		}
	}
	*at = finalVal;
	barrier();
}

void xhciWrite64(void *, void *base, uint32_t off, uint64_t val)
{
	volatile uint32_t *at = reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base) + off);
	at[1] = static_cast<uint32_t>(val >> 32);
	barrier();
	at[0] = static_cast<uint32_t>(val);
	barrier();
}

IOService *allocAdoptedXhci()
{
	if (!gXhciMeta) {
		if (!resolveClass("AppleUSBXHCI", "com.apple.driver.usb.AppleUSBXHCI",
		                  BALDUR_XHCI_INSTANCE_SIZE, BALDUR_XHCI_METACLASS_VA,
		                  BALDUR_XHCI_VTABLE_VA, BALDUR_XHCI_SLOT_COUNT,
		                  &gXhciMeta, &gXhciOrigVt, &gXhciSlide)) {
			return nullptr;
		}
		gXhciCustomVt = cloneVtable(gXhciOrigVt, baldur_xhci_slot_diversity, BALDUR_XHCI_SLOT_COUNT);
		if (!gXhciCustomVt) return nullptr;
		installSlot(gXhciCustomVt, baldur_xhci_slot_diversity, 292U, (void *)&xhciDesiredPower);
		installSlot(gXhciCustomVt, baldur_xhci_slot_diversity, 418U, (void *)&xhciRead32);
		installSlot(gXhciCustomVt, baldur_xhci_slot_diversity, 419U, (void *)&xhciRead64);
		installSlot(gXhciCustomVt, baldur_xhci_slot_diversity, 420U, (void *)&xhciWrite32);
		installSlot(gXhciCustomVt, baldur_xhci_slot_diversity, 421U, (void *)&xhciWrite64);
	}
	void *mem = IOMallocZeroData(BALDUR_XHCI_INSTANCE_SIZE);
	if (!mem) return nullptr;
	typedef void (*C2Fn)(void *, const OSMetaClass *);
	uintptr_t c2Addr = (uintptr_t)BALDUR_XHCI_C2_VA + gXhciSlide;
	C2Fn c2 = reinterpret_cast<C2Fn>(ptrauth_sign_unauthenticated(
	    (void *)c2Addr, ptrauth_key_function_pointer, 0));
	c2(mem, gXhciMeta);
	uint64_t vdisc = ptrauth_blend_discriminator(mem, 0xCDA1U);
	*reinterpret_cast<uintptr_t *>(mem) = (uintptr_t)ptrauth_sign_unauthenticated(
	    gXhciCustomVt, ptrauth_key_cxx_vtable_pointer, vdisc);
	return reinterpret_cast<IOService *>(mem);
}

void attachNubPower(BaldurUsbNub *nub)
{
	static IOPMPowerState kStates[2] = {
		{ 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
		{ 1, kIOPMDeviceUsable, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	};
	IOService *plat = IOService::getPlatform();
	if (!nub || !plat) return;
	nub->PMinit();
	plat->joinPMtree(nub);
	if (nub->registerPowerDriver(nub, kStates, 2) == kIOReturnSuccess) {
		nub->makeUsable();
		nub->changePowerStateTo(1);
		nub->changePowerStateToPriv(1);
	}
}

void walkHostTreePower(IOService *parent, unsigned depth)
{
	if (!parent || depth > 12U) return;
	OSIterator *it = parent->getChildIterator(gIOServicePlane);
	if (!it) return;
	while (OSObject *o = it->getNextObject()) {
		IOService *svc = OSDynamicCast(IOService, o);
		if (!svc || svc->isInactive() || svc->metaCast("IOUserClient")) continue;
		if (svc->getProperty("IOPowerManagement") != nullptr) {
			unsigned long target = svc->metaCast("AppleUSBHostPort") ? 3UL :
			                       svc->metaCast("IOUSBHostDevice") ? 2UL :
			                       svc->maxCapabilityForDomainState(kIOPMPowerOn);
			if (target > 0UL && svc->getPowerState() < target) {
				svc->makeUsable();
				(void)svc->changePowerStateTo(target);
				(void)svc->changePowerStateToPriv(target);
			}
		}
		walkHostTreePower(svc, depth + 1U);
	}
	it->release();
}

void applyCoreRole(int role)
{
	if (!gGlobals.va || role == gCoreRole) return;
	const bool toHost = (role == kRoleHost);
	volatile uint32_t *gctl = gGlobals.va + 0x110U / 4U;
	gGlobals.va[0x200U / 4U] &= ~((1U << 6) | (1U << 8));
	gGlobals.va[0x2C0U / 4U] &= ~((1U << 17) | (1U << 27));
	if (toHost) {
		*gctl |= 1U; /* DSBLCLKGTNG */
		gGlobals.va[0x11CU / 4U] |= (1U << 8) | (1U << 16) | (1U << 17);
	}
	*gctl = (*gctl & ~(3U << 12)) | ((toHost ? 1U : 2U) << 12);
	barrier();
	IOSleep(20);
	gCoreRole = role;
}

void leaveRole(int role)
{
	if (role == kRoleDevice && gDeviceObj) {
		(void)gDeviceObj->changePowerStateTo(0);
		IOSleep(50);
	} else if (role == kRoleHost && gHostNub) {
		gHostNub->terminate(kIOServiceSynchronous);
		gHostNub->PMstop();
		gHostNub->release();
		gHostNub = nullptr;
		gHostObj = nullptr;
		BaldurUsbNub::route(nullptr);
	}
}

void enterHostRole()
{
	applyCoreRole(kRoleHost);
	BaldurUsbNub *nub = OSTypeAlloc(BaldurUsbNub);
	IODeviceMemory *range = IODeviceMemory::withRange(kCorePa, 0x8000ULL);
	const OSObject *rObj = range;
	OSArray *ranges = range ? OSArray::withObjects(&rObj, 1) : nullptr;
	OSData *zero = OSData::withBytes("\0\0\0\0", 4);
	if (nub && nub->init() && ranges && zero) {
		nub->setDeviceMemory(ranges);
		nub->setName("usb-host0");
		nub->setProperty("bus-number", zero);
		nub->setProperty("kUSBWakeExtraCurrentLimit", 1000ULL, 32);
		if (nub->attach(IOService::getPlatform())) {
			attachNubPower(nub);
			nub->registerService();
			BaldurUsbNub::route(nub);
			IOService *host = allocAdoptedXhci();
			if (host && host->init() && host->attach(nub)) {
				if (host->start(nub)) {
					gHostNub = nub;
					gHostObj = host;
					host->makeUsable();
					(void)host->changePowerStateTo(3);
					(void)host->changePowerStateToPriv(3);
					IOSleep(80);
					walkHostTreePower(host, 0);
					native_usb_stats[46] = 1U;
					baldur_boot_log("BALDUR-USB: AppleUSBXHCI Host Mode active (port=%u)\n",
					                (unsigned)gActivePortMux);
				} else {
					host->detach(nub);
				}
			}
		}
	}
	OSSafeReleaseNULL(ranges);
	OSSafeReleaseNULL(range);
	OSSafeReleaseNULL(zero);
}

void enterDeviceRole()
{
	applyCoreRole(kRoleDevice);
	if (!gDeviceObj) {
		BaldurUsbNub *nub = OSTypeAlloc(BaldurUsbNub);
		IODeviceMemory *range = IODeviceMemory::withRange(kAppleWinPa, 0x1000ULL);
		const OSObject *rObj = range;
		OSArray *ranges = range ? OSArray::withObjects(&rObj, 1) : nullptr;
		OSData *zero = OSData::withBytes("\0\0\0\0", 1);
		if (nub && nub->init() && ranges && zero) {
			nub->setDeviceMemory(ranges);
			nub->setName("usb-drd0");
			nub->setProperty("bus-number", zero);
			nub->setProperty("u1-init-disable", true);
			nub->setProperty("u2-init-disable", true);
			if (nub->attach(IOService::getPlatform())) {
				nub->registerService();
				BaldurUsbNub::route(nub);
				IOService *dev = allocAdoptedXdci();
				if (dev && dev->init() && dev->attach(nub) && dev->start(nub)) {
					gDeviceNub = nub;
					gDeviceObj = dev;
					native_usb_stats[19] = 1U;
					baldur_boot_log("BALDUR-USB: AppleUSBXDCI Device Mode active\n");
				}
			}
		}
		OSSafeReleaseNULL(ranges);
		OSSafeReleaseNULL(range);
		OSSafeReleaseNULL(zero);
	}
	if (gDeviceObj) {
		(void)gDeviceObj->changePowerStateTo(4);
	}
}

void wantRole(int r)
{
	if (!gRoleLock) return;
	IOLockLock(gRoleLock);
	gRoleWanted = r;
	IOLockWakeup(gRoleLock, &gRoleWanted, false);
	IOLockUnlock(gRoleLock);
}

/* ---- PMIC GLINK Dual-Port UCSI + AltMode Dispatcher ---- */
void sendAltmodePanEn()
{
	if (!gPmicCh || !wuji_adsp_send) return;
	uint8_t msg[24];
	memset(msg, 0, sizeof(msg));
	ucsi_put32(msg + 0, kAltOwner);
	ucsi_put32(msg + 4, 1U); /* REQ_RESP */
	ucsi_put32(msg + 8, kAltOpWriteReq);
	ucsi_put32(msg + 12, kAltCmdPanEn);
	(void)wuji_adsp_send(gPmicCh, msg, sizeof(msg));
}

void pmicOnState(void *, int up)
{
	if (!up) return;
	uint8_t out[QCOM_UCSI_MAX_MESSAGE];
	uint32_t n = qcom_ucsi_start(&gUcsi, out, sizeof(out));
	if (n && gPmicCh && wuji_adsp_send) (void)wuji_adsp_send(gPmicCh, out, n);
	sendAltmodePanEn();
}

void pmicOnRx(void *, const uint8_t *data, uint32_t len)
{
	if (!data || len < 12U) return;
	uint32_t owner = ucsi_get32(data + 0);
	uint32_t op    = ucsi_get32(data + 8);
	if (owner == QCOM_UCSI_OWNER) {
		uint8_t out[QCOM_UCSI_MAX_MESSAGE];
		uint32_t n = qcom_ucsi_receive(&gUcsi, data, len, out, sizeof(out));
		if (n && gPmicCh && wuji_adsp_send) (void)wuji_adsp_send(gPmicCh, out, n);
		native_usb_stats[40] = (uint32_t)gUcsi.state | (gUcsi.version << 16);
		native_usb_stats[41] = gUcsi.status;
		if (gUcsi.status_valid && gUcsi.state != kUcsiFailed) {
			/* Dual-port HS mux routing: active_conn == 2 is TB323FU side port (GPIO 30 HIGH),
			 * active_conn == 1 is bottom port (GPIO 30 LOW). */
			if (gUcsi.connected && gUcsi.active_conn == 2U) {
				baldur_usb_set_port_mux(1U);
				(void)baldur_fsa4480_set_mode(1U, 0U, false);
			} else if (gUcsi.connected && gUcsi.active_conn == 1U) {
				baldur_usb_set_port_mux(0U);
			}
			int r = kRoleNone;
			if (gUcsi.connected && gUcsi.usb) {
				if (gUcsi.partner == kUcsiPartnerDfp) r = kRoleDevice;
				else if (gUcsi.partner == kUcsiPartnerUfp || gUcsi.partner == kUcsiPartnerCableUfp) r = kRoleHost;
			}
			wantRole(gHostOnly ? kRoleHost : r);
		}
	} else if (owner == kAltOwner) {
		if (op == kAltOpWriteReq) {
			gAltPanAcked = 1U;
		} else if ((op == kAltOpSc8180Ind || op == kAltOpNotifyInd) && len >= 20U) {
			uint32_t port = ucsi_get32(data + 12) & 0xFFU;
			uint32_t note = ucsi_get32(data + 16);
			if (port == 0U) {
				struct BaldurDpAltEvent ev = {};
				uint8_t pin = (uint8_t)(note & 0x3FU);
				ev.reverse    = ((note >> 8) & 1U) != 0U;
				ev.hpd_high   = ((note >> 6) & 1U) != 0U;
				ev.hpd_irq    = ((note >> 7) & 1U) != 0U;
				ev.pin_assign = pin;
				ev.connected  = (pin >= 1U && pin <= 6U) && ev.hpd_high;
				ev.mux_mode   = (pin == 3U || pin == 5U) ? 2U : ((pin == 4U || pin == 6U) ? 3U : (ev.connected ? 2U : 0U));
				baldur_dp_notify_altmode(&ev);
			}
			/* Send mandatory PAN_ACK */
			uint8_t ack[24];
			memset(ack, 0, sizeof(ack));
			ucsi_put32(ack + 0, kAltOwner);
			ucsi_put32(ack + 4, 1U);
			ucsi_put32(ack + 8, kAltOpWriteReq);
			ucsi_put32(ack + 12, kAltCmdPanAck);
			ucsi_put32(ack + 16, port);
			if (gPmicCh && wuji_adsp_send) (void)wuji_adsp_send(gPmicCh, ack, sizeof(ack));
		}
	}
}

void usbWorkerThread(void *, wait_result_t)
{
	IOSleep(2500);
	/* Keep early CDC-ACM running exclusively only if explicitly forced (=2);
	 * otherwise cleanly quiesce early CDC before claiming DWC3 for USB 3.2/DP. */
	uint32_t cdcArg = 1U;
	(void)PE_parse_boot_argn("baldur-usb-cdc", &cdcArg, sizeof(cdcArg));
	if (cdcArg == 2U) {
		baldur_boot_log("BALDUR-USB: deferring DWC3 to baldur-usb-cdc=2\n");
		thread_terminate(current_thread());
	}
	if (baldur_usb_cdc_quiesce) {
		baldur_usb_cdc_quiesce();
	}
	setStage(1);
	if (!mapWin(gScratch, kQscratchPa & ~0xFFFULL, 0x1000ULL) ||
	    !mapWin(gGlobals, kAppleWinPa, 0x1000ULL)) {
		setStage(-1);
		thread_terminate(current_thread());
	}
	gScratch.va += (kQscratchPa & 0xFFFU) / 4U;

	setStage(2);
	if (!enableSm8850Clocks()) { setStage(-2); thread_terminate(current_thread()); }
	setStage(5);
	if (!setupUsbSmmuIdentity()) { setStage(-5); thread_terminate(current_thread()); }

	/* Initialize dual Type-C port mux (GPIO 30) & both FSA4480 USB2 switches */
	uint32_t defPort = 0U;
	(void)PE_parse_boot_argn("usb-port", &defPort, sizeof(defPort));
	baldur_usb_set_port_mux(defPort ? 1U : 0U);
	(void)baldur_fsa4480_set_mode(0U, 0U, false);
	(void)baldur_fsa4480_set_mode(1U, 0U, false);

	/* Verify DWC3 core ID */
	uint32_t id = gGlobals.va[0x120U / 4U];
	native_usb_stats[1] = id;
	gSuperSpeed = mapWin(gQmpPhy, BALDUR_USB_DP_QMPPHY_PA, BALDUR_USB_DP_QMPPHY_SIZE);
	baldur_dwc3_set_utmi_pipe(!gSuperSpeed);
	setStage(9);

	baldur_boot_log("BALDUR-USB: DWC3 ready id=0x%08x smmu=0x%08x ss=%d port=%u\n",
	                id, native_usb_stats[7], gSuperSpeed ? 1 : 0, (unsigned)gActivePortMux);

	/* Attach PMIC GLINK channel (tries SoCCP/ADSP channel via ADSP GLINK router) */
	if (wuji_adsp_channel) {
		static const WujiAdspClient kCli = { pmicOnState, pmicOnRx };
		gPmicCh = wuji_adsp_channel("PMIC_RTR_ADSP_APPS", 1024U, 8U, 0, &kCli, nullptr);
	}

	uint32_t hostOnlyArg = 0U;
	(void)PE_parse_boot_argn("usb-host-only", &hostOnlyArg, sizeof(hostOnlyArg));
	gHostOnly = (hostOnlyArg != 0U);

	/* Default to Host Mode on macOS desktop unless UCSI reports a DFP host connected */
	wantRole(gHostOnly ? kRoleHost : kRoleHost);

	for (;;) {
		IOLockLock(gRoleLock);
		int target = gRoleWanted;
		if (target == gRoleApplied) {
			uint64_t dl = 0;
			clock_interval_to_deadline(500U, NSEC_PER_MSEC, &dl);
			IOLockSleepDeadline(gRoleLock, &gRoleWanted, dl, THREAD_UNINT);
			target = gRoleWanted;
		}
		IOLockUnlock(gRoleLock);

		if (target != gRoleApplied) {
			if (gRoleApplied != kRoleNone) leaveRole(gRoleApplied);
			if (target == kRoleHost) enterHostRole();
			else if (target == kRoleDevice) enterDeviceRole();
			gRoleApplied = target;
			native_usb_stats[44] = (uint32_t)gRoleApplied | ((uint32_t)target << 8) | ((uint32_t)gCoreRole << 16);
			native_usb_stats[45] = native_usb_stats[45] + 1U;
		} else if (gRoleApplied == kRoleHost && gHostObj) {
			walkHostTreePower(gHostObj, 0);
		}
		if (gPmicCh && wuji_adsp_channel_is_up && wuji_adsp_channel_is_up(gPmicCh)) {
			uint8_t out[QCOM_UCSI_MAX_MESSAGE];
			uint32_t n = qcom_ucsi_tick(&gUcsi, out, sizeof(out));
			if (n && wuji_adsp_send) (void)wuji_adsp_send(gPmicCh, out, n);
		}
	}
}

} /* namespace */

extern "C" void
baldur_usb_set_port_mux(uint8_t port)
{
	const bool side = (port != 0U);
	(void)baldur_tlmm_config_gpio(BALDUR_USB_HS_PORT_SEL_GPIO, true, side, 0U, 1U);
	__atomic_store_n(&gActivePortMux, side ? 1U : 0U, __ATOMIC_RELEASE);
}

extern "C" uint8_t
baldur_usb_get_port_mux(void)
{
	return __atomic_load_n(&gActivePortMux, __ATOMIC_ACQUIRE);
}

extern "C" int
baldur_fsa4480_set_mode(uint8_t port, uint8_t mode, bool reverse)
{
	const uint8_t addr = (port == 0U) ? BALDUR_FSA4480_ADDR_BOTTOM : BALDUR_FSA4480_ADDR_SIDE;
	if (baldur_i2c_ensure_bus(BALDUR_I2C_BUS_5_USBC, 400U) != 0) return -ENODEV;
	/* Patch 0134: ALWAYS keep FSA4480_ENABLE_USB (0x18) set even in 4-lane DP modes C/E
	 * so USB 2.0 hubs/keyboards inside USB-C monitors stay connected! */
	uint8_t en  = kFsaEnableDev | kFsaEnableUsb;
	uint8_t sel = kFsaSelUsb;
	if (mode != 0U && port == 0U) {
		en |= kFsaEnableSbu;
		if (reverse) sel |= kFsaSelSbuRev;
	}
	int rc = baldur_i2c_reg_write8(BALDUR_I2C_BUS_5_USBC, addr, kFsaRegSwSelect, sel);
	if (rc == 0) rc = baldur_i2c_reg_write8(BALDUR_I2C_BUS_5_USBC, addr, kFsaRegSwEnable, en);
	return rc;
}

extern "C" void
baldur_dwc3_set_utmi_pipe(bool utmi_as_pipe)
{
	if (!gScratch.va) return;
	/* Kaanapali patch 0213: glitch-free UTMI <-> PIPE clock mux transition */
	volatile uint32_t *cfg = gScratch.va + kQsGenCfg / 4U;
	constexpr uint32_t kPipeUtmiClkDis    = (1U << 8);
	constexpr uint32_t kPipe3PhystatusSw  = (1U << 3);
	constexpr uint32_t kPipeUtmiClkSel    = (1U << 0);
	*cfg |= kPipeUtmiClkDis;
	barrier();
	IODelay(200);
	if (utmi_as_pipe) *cfg |= (kPipeUtmiClkSel | kPipe3PhystatusSw);
	else              *cfg &= ~(kPipeUtmiClkSel | kPipe3PhystatusSw);
	barrier();
	IODelay(200);
	*cfg &= ~kPipeUtmiClkDis;
	barrier();
}

extern "C" int
baldur_qmp_set_dp_mode(bool dp_active, bool four_lane, bool reverse)
{
	if (!gPhyMuxLock) return -ENODEV;
	IOLockLock(gPhyMuxLock);
	__atomic_store_n(&gDpModeActive, dp_active ? 1U : 0U, __ATOMIC_RELEASE);
	__atomic_store_n(&gDpFourLane, four_lane ? 1U : 0U, __ATOMIC_RELEASE);
	__atomic_store_n(&gDpReverse, reverse ? 1U : 0U, __ATOMIC_RELEASE);

	/* Kaanapali patch 0213: switch DWC3 off PIPE clock BEFORE powering down USB PCS for 4-lane DP */
	if (dp_active && four_lane) {
		baldur_dwc3_set_utmi_pipe(true);
	}
	if (gQmpPhy.va) {
		/* QMP v8 COM_TYPEC_CTRL (0x010): bit 0 = reverse orientation */
		volatile uint32_t *com = gQmpPhy.va + BALDUR_QMP8_COM_OFF / 4U;
		uint32_t mode = dp_active ? (four_lane ? 2U : 3U) : 1U; /* 1=USB, 2=DP4, 3=USB+DP2 */
		com[BALDUR_QMP_COM_PHY_MODE_CTRL / 4U] = mode;
		com[BALDUR_QMP_COM_TYPEC_CTRL / 4U] = reverse ? 1U : 0U;
		barrier();
	}
	if (!dp_active && gSuperSpeed) {
		baldur_dwc3_set_utmi_pipe(false);
	}
	IOLockUnlock(gPhyMuxLock);
	return 0;
}

extern "C" void
baldur_usb_dp_start(void)
{
	if (__atomic_exchange_n(&gUsbStarted, 1U, __ATOMIC_ACQ_REL)) return;
	gPhyMuxLock = IOLockAlloc();
	gRoleLock   = IOLockAlloc();

	uint32_t usbArg = 0U;
	(void)PE_parse_boot_argn("usb", &usbArg, sizeof(usbArg));
	if (usbArg != 0U) {
		thread_t th = nullptr;
		if (kernel_thread_start(usbWorkerThread, nullptr, &th) == KERN_SUCCESS) {
			thread_deallocate(th);
		}
	}
	baldur_dp_start();
	baldur_external_display_start();
}
