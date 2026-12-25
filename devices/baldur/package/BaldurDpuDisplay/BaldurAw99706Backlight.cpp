// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P)
// Awinic AW99706A I2C12 (QUP2 SE4 @ 0x76) Backlight Driver + macOS CoreBrightness
// AppleARMBacklight impersonation.
//
// Hardware truth (baldur-backlight.dtsi + aw99706.c + patch 0028):
//   - I2C12 @ 0x00890000 (QUP2 SE4, eGPIOs 208/209), slave address 0x76
//   - CFG0 (0x00) = 0x65 (DC dim mode 1)
//   - CFG1 (0x01) = 0x39 (750 kHz, 3 A switch limit)
//   - CFG2 (0x02) = 0x2E (28 mA HBM LED current, 2.2 V UVLO)
//   - CFG4 (0x04) = MSB[3:0] = (brightness >> 8) & 0x0F
//   - CFG5 (0x05) = LSB[7:0] = brightness & 0xFF
//   - init-regs replay on enable: 0x0D=0x00, 0x0C=0x48, 0x06=0x99, 0x07=0x05, 0x0D=0xF8
//   - Never touches bias chip @0x3E (OCP2140/AW3750) so NT36536 TDDI SRAM survives sleep.
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "BaldurDpuDisplay.h"
#include "BaldurDpuProto.h"
#include "BaldurHardware.h"
#include "BaldurPlatformIpc.h"

// The existing board control service is available to the local macOS session.
// Thermal settings are independent of panel power and of the DPU test action.
extern "C" int32_t baldur_a840_temp_dc(void) __attribute__((weak_import));
extern "C" uint32_t baldur_a840_temp_source(void) __attribute__((weak_import));
extern "C" bool baldur_dp_repeat_pattern(unsigned action) __attribute__((weak_import));
extern "C" bool baldur_dp_set_external_flush(unsigned mode) __attribute__((weak_import));
extern "C" bool baldur_dp_set_external_pacing(unsigned mode) __attribute__((weak_import));
extern "C" uint32_t baldur_a840_thermal_tier(void) __attribute__((weak_import));
extern "C" uint32_t baldur_a840_cap_mhz(void) __attribute__((weak_import));
extern "C" volatile uint32_t native_keyboard_lid_closed __attribute__((weak_import));

static bool thermalNumber(OSDictionary *dict, const char *name, uint32_t value)
{
	OSNumber *number = OSNumber::withNumber(value, 32);
	if (!number) return false;
	bool ok = dict->setObject(name, number);
	number->release();
	return ok;
}

static IOReturn thermalControl(IOService *service, uint64_t request)
{
	// 0x10000 reads a snapshot, 0 restores defaults, other values are CPU | GPU << 8.
	if (request > 0x10000U) return kIOReturnBadArgument;
	if (request != 0x10000U && baldur_thermal_configure(request & 255U, request >> 8))
		return kIOReturnBadArgument;
	OSDictionary *dict = OSDictionary::withCapacity(8);
	if (!dict) return kIOReturnNoMemory;
	const uint32_t settings = baldur_thermal_settings();
	const bool ok = thermalNumber(dict, "CPU", settings & 255U) &&
	    thermalNumber(dict, "GPU", settings >> 8) &&
	    thermalNumber(dict, "CPUDeciC", (uint32_t)baldur_cpu_temp_dc()) &&
	    thermalNumber(dict, "GPUDeciC", &baldur_a840_temp_dc ? (uint32_t)baldur_a840_temp_dc() : (uint32_t)-1000) &&
	    thermalNumber(dict, "GPUTempSource", &baldur_a840_temp_source ? baldur_a840_temp_source() : 0) &&
	    thermalNumber(dict, "CPUTier", baldur_cpu_thermal_tier()) &&
	    thermalNumber(dict, "GPUTier", &baldur_a840_thermal_tier ? baldur_a840_thermal_tier() : 0) &&
	    thermalNumber(dict, "GPUCapMHz", &baldur_a840_cap_mhz ? baldur_a840_cap_mhz() : 0) &&
	    service->setProperty("HephaestusThermalStatus", dict);
	dict->release();
	return ok ? kIOReturnSuccess : kIOReturnNoMemory;
}

// SetProperties queues one bounded panel test. Only the gated display path
// owns the DMA slots. Never issue a CTL flush on the brightness thread.
static uint64_t gBaldurOverlayTest;
extern "C" unsigned baldur_overlay_take_test(void)
{
	if (!__atomic_load_n(&gBaldurOverlayTest, __ATOMIC_RELAXED)) return 0U;
	const uint64_t v = __atomic_exchange_n(&gBaldurOverlayTest, 0ULL, __ATOMIC_ACQ_REL);
	return mach_absolute_time() < (v & ~7ULL) ? unsigned(v & 7U) : 0U;
}

namespace {

constexpr uint32_t kMaxLevel       = BALDUR_AW99706_MAX_BRIGHTNESS; /* 4095 */
constexpr uint32_t kInitLevel      = BALDUR_AW99706_DEFAULT_BRIGHT; /* 2047 */
constexpr uint32_t kMinLitLevel    = 0x18U;
constexpr uint32_t kWakeMinLevel   = 0x60U;
constexpr uint32_t kMinNits        = BALDUR_BL_NITS_MIN; /* 2 */
constexpr uint32_t kMidNits        = BALDUR_BL_NITS_MID; /* 180 */
constexpr uint32_t kMaxNits        = BALDUR_BL_NITS_MAX; /* 600 */
constexpr uint64_t kWakeZeroGuardMs = 650ULL;
constexpr uint64_t kSwapWakeDebMs   = 650ULL;

volatile int32_t  gStage = 0; /* 0=off, 1=i2c-ok, 3=published, 4=impersonated, <0=fail */
volatile uint32_t gReqCount = 0;
volatile uint32_t gWriteOk = 0;
volatile uint32_t gWriteFail = 0;
volatile uint32_t gApplyRunning = 0;
volatile uint32_t gLastLevel = kInitLevel;
volatile uint32_t gSavedLevel = kInitLevel;
volatile uint64_t gPendingReq = 0; /* bit 63=valid, bit 62=sync_props, bit 61=reinit, bits 11..0=level */
volatile uint32_t gPanelSleeping = 0;
volatile uint32_t gHwEnabled = 1;
volatile uint64_t gLastWakeMs = 0;
volatile uint64_t gZeroAtMs = 0;
volatile uint64_t gLastDirectNitsMs = 0;

uint64_t blNowMs(void)
{
	uint64_t ns = 0ULL;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000ULL;
}

bool aw99706ReplayBoardInit(void)
{
	static const struct { uint8_t reg; uint8_t val; } kInitSeq[] = {
		{ BALDUR_AW99706_REG_CFG0,  0x65U }, /* DC dim mode 1 */
		{ BALDUR_AW99706_REG_CFG1,  0x39U }, /* 750 kHz, 3 A limit */
		{ BALDUR_AW99706_REG_CFG2,  0x2EU }, /* 28 mA HBM, UVLO 2.2 V */
		{ BALDUR_AW99706_REG_CFG13, 0x00U }, /* off before LED string config */
		{ BALDUR_AW99706_REG_CFG12, 0x48U }, /* boost / strings */
		{ BALDUR_AW99706_REG_CFG6,  0x99U }, /* ramp 2 */
		{ BALDUR_AW99706_REG_CFG7,  0x05U },
		{ BALDUR_AW99706_REG_CFG13, 0xF8U }, /* enable LED strings */
	};
	for (unsigned i = 0U; i < sizeof(kInitSeq) / sizeof(kInitSeq[0]); ++i) {
		if (baldur_i2c_reg_write8(BALDUR_I2C_BUS_12_BACKLIGHT, BALDUR_AW99706_I2C_ADDR,
		                          kInitSeq[i].reg, kInitSeq[i].val) != 0) {
			return false;
		}
	}
	return true;
}

bool aw99706ProgramHardware(uint16_t level, bool forceReinit)
{
	if (level > kMaxLevel) {
		level = (uint16_t)kMaxLevel;
	}
	if (baldur_i2c_ensure_bus(BALDUR_I2C_BUS_12_BACKLIGHT, 400U) != 0) {
		return false;
	}

	const bool wantOn = (level > 0U);
	const bool wasOn  = (__atomic_load_n(&gHwEnabled, __ATOMIC_ACQUIRE) != 0U);

	if (wantOn && (forceReinit || !wasOn)) {
		if (!aw99706ReplayBoardInit()) {
			return false;
		}
	}

	/* AW99706A big-endian 12-bit brightness: CFG4 (0x04) = MSB[3:0], CFG5 (0x05) = LSB[7:0]. */
	if (baldur_i2c_reg_write8(BALDUR_I2C_BUS_12_BACKLIGHT, BALDUR_AW99706_I2C_ADDR,
	                          BALDUR_AW99706_REG_BRT_MSB, (uint8_t)((level >> 8) & 0x0FU)) != 0 ||
	    baldur_i2c_reg_write8(BALDUR_I2C_BUS_12_BACKLIGHT, BALDUR_AW99706_I2C_ADDR,
	                          BALDUR_AW99706_REG_BRT_LSB, (uint8_t)(level & 0xFFU)) != 0) {
		return false;
	}

	if (!wantOn && wasOn) {
		/* Turn off LED boost strings cleanly (CFG13=0x00) while keeping HWEN/bias untouched. */
		(void)baldur_i2c_reg_write8(BALDUR_I2C_BUS_12_BACKLIGHT, BALDUR_AW99706_I2C_ADDR,
		                            BALDUR_AW99706_REG_CFG13, 0x00U);
	}
	__atomic_store_n(&gHwEnabled, wantOn ? 1U : 0U, __ATOMIC_RELEASE);
	return true;
}

} /* namespace */

class BaldurBacklight : public IOService {
	OSDeclareDefaultStructors(BaldurBacklight)
	IOWorkLoop *loop = nullptr;
	IOTimerEventSource *wakeGuardTimer = nullptr;
	thread_call_t applyCall = nullptr;
	bool settingExtFlush = false;
	uint32_t curLevel = kInitLevel;

	static inline const OSMetaClass *gAppleClass = nullptr;
	static inline bool gImpersonating = false;

	bool impersonate()
	{
		const OSSymbol *name = OSSymbol::withCString("AppleARMBacklight");
		gAppleClass = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
		OSSafeReleaseNULL(name);
		if (!gAppleClass) {
			return false;
		}
		__atomic_store_n(&gImpersonating, true, __ATOMIC_RELEASE);
		return true;
	}

	void publishParameters(uint32_t value, bool writeNitsProp = true)
	{
		if (value > kMaxLevel) {
			value = kMaxLevel;
		}
		if (writeNitsProp) {
			const uint64_t nitsFixed =
			    ((uint64_t)value * ((uint64_t)kMaxNits << 16) + (kMaxLevel / 2U)) / kMaxLevel;
			setProperty("brightness-nits", nitsFixed, 32);
		}
		OSDictionary *brightness = OSDictionary::withCapacity(3);
		OSDictionary *milliNits  = OSDictionary::withCapacity(3);
		OSDictionary *parameters = OSDictionary::withCapacity(2);
		OSNumber *minN     = OSNumber::withNumber(0ULL, 32);
		OSNumber *maxN     = OSNumber::withNumber(kMaxLevel, 32);
		OSNumber *curN     = OSNumber::withNumber(value, 32);
		OSNumber *minMilli = OSNumber::withNumber((uint64_t)kMinNits * 1000ULL, 32);
		OSNumber *maxMilli = OSNumber::withNumber((uint64_t)kMaxNits * 1000ULL, 32);
		OSNumber *curMilli = OSNumber::withNumber(((uint64_t)value * kMaxNits * 1000ULL) / kMaxLevel, 32);
		if (brightness && milliNits && parameters && minN && maxN && curN && minMilli && maxMilli && curMilli) {
			brightness->setObject("min", minN);
			brightness->setObject("max", maxN);
			brightness->setObject("value", curN);
			milliNits->setObject("min", minMilli);
			milliNits->setObject("max", maxMilli);
			milliNits->setObject("value", curMilli);
			parameters->setObject("brightness", brightness);
			parameters->setObject("BrightnessMilliNits", milliNits);
			setProperty("IODisplayParameters", parameters);
		}
		OSSafeReleaseNULL(minN);
		OSSafeReleaseNULL(maxN);
		OSSafeReleaseNULL(curN);
		OSSafeReleaseNULL(minMilli);
		OSSafeReleaseNULL(maxMilli);
		OSSafeReleaseNULL(curMilli);
		OSSafeReleaseNULL(brightness);
		OSSafeReleaseNULL(milliNits);
		OSSafeReleaseNULL(parameters);
	}

	void publishCalibration()
	{
		const int32_t table[5] = {
			(int32_t)(kMinNits << 16),
			(int32_t)(45U << 16),
			(int32_t)(kMidNits << 16),
			(int32_t)(380U << 16),
			(int32_t)(kMaxNits << 16),
		};
		if (OSData *marketing = OSData::withBytes(table, sizeof(table))) {
			setProperty("backlight-marketing-table", marketing);
			marketing->release();
		}
		const int32_t lmaxFixed = (int32_t)(kMaxNits << 16);
		if (OSData *lmax = OSData::withBytes(&lmaxFixed, sizeof(lmaxFixed))) {
			setProperty("LmaxProduct", lmax);
			lmax->release();
		}
		setProperty("LminProduct", (uint64_t)kMinNits << 16, 32);
		setProperty("LmidProduct", (uint64_t)kMidNits << 16, 32);
	}

	void scheduleApply(uint32_t goal, bool syncProps, bool reinit)
	{
		if (goal > kMaxLevel) {
			goal = kMaxLevel;
		}
		uint64_t cur = __atomic_load_n(&gPendingReq, __ATOMIC_ACQUIRE);
		for (;;) {
			/* Preserve pending syncProps/reinit flags when coalescing into a non-zero target
			 * so a CoreBrightness update arriving during wake never drops CFG13=0xF8 reinit. */
			const uint64_t sticky = (goal != 0U && (cur >> 63) != 0ULL)
			    ? (cur & ((1ULL << 62) | (1ULL << 61))) : 0ULL;
			const uint64_t packed = (1ULL << 63) | sticky |
			    (syncProps ? (1ULL << 62) : 0ULL) |
			    (reinit    ? (1ULL << 61) : 0ULL) |
			    (uint64_t)(goal & 0x0FFFU);
			if (__atomic_compare_exchange_n(&gPendingReq, &cur, packed, false,
			                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
				break;
			}
		}
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		if (applyCall) {
			thread_call_enter(applyCall);
		}
	}

	static void applyWorker(thread_call_param_t p0, thread_call_param_t)
	{
		BaldurBacklight *self = static_cast<BaldurBacklight *>(p0);
		if (!self) {
			return;
		}
		if (__atomic_exchange_n(&gApplyRunning, 1U, __ATOMIC_ACQ_REL) != 0U) {
			return;
		}

		for (unsigned iter = 0U; iter < 16U; ++iter) {
			const uint64_t req = __atomic_exchange_n(&gPendingReq, 0ULL, __ATOMIC_ACQ_REL);
			if (!(req >> 63)) {
				break;
			}
			const bool syncProps = ((req >> 62) & 1ULL) != 0ULL;
			const bool reinit    = ((req >> 61) & 1ULL) != 0ULL;
			const uint16_t goal  = (uint16_t)(req & 0x0FFFU);

			if (aw99706ProgramHardware(goal, reinit)) {
				__atomic_store_n(&self->curLevel, (uint32_t)goal, __ATOMIC_RELEASE);
				__atomic_store_n(&gLastLevel, (uint32_t)goal, __ATOMIC_RELEASE);
				__atomic_fetch_add(&gWriteOk, 1U, __ATOMIC_RELAXED);
				if (syncProps) {
					self->publishParameters(goal, true);
				}
			} else {
				__atomic_fetch_add(&gWriteFail, 1U, __ATOMIC_RELAXED);
			}
		}

		__atomic_store_n(&gApplyRunning, 0U, __ATOMIC_RELEASE);
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		if ((__atomic_load_n(&gPendingReq, __ATOMIC_ACQUIRE) >> 63) != 0ULL && self->applyCall) {
			thread_call_enter(self->applyCall);
		}
	}

	static void wakeGuardFired(OSObject *owner, IOTimerEventSource *)
	{
		BaldurBacklight *self = static_cast<BaldurBacklight *>(owner);
		if (!self || __atomic_load_n(&gPanelSleeping, __ATOMIC_ACQUIRE) != 0U) {
			return;
		}
		if (__atomic_load_n(&gLastLevel, __ATOMIC_ACQUIRE) == 0U) {
			uint32_t restore = __atomic_load_n(&gSavedLevel, __ATOMIC_ACQUIRE);
			if (restore < kWakeMinLevel) {
				restore = kInitLevel;
			}
			self->scheduleApply(restore, true, true);
		}
	}

	static IOReturn updateWakeGuardAction(OSObject *owner, void *arg0, void *, void *, void *)
	{
		BaldurBacklight *self = static_cast<BaldurBacklight *>(owner);
		if (!self || !self->wakeGuardTimer) {
			return kIOReturnSuccess;
		}
		if (arg0 != nullptr) {
			self->wakeGuardTimer->setTimeoutMS(350);
		} else {
			self->wakeGuardTimer->cancelTimeout();
		}
		return kIOReturnSuccess;
	}

public:
	void handleDisplayPower(bool on)
	{
		if (!on) {
			__atomic_store_n(&gPanelSleeping, 1U, __ATOMIC_RELEASE);
			const uint32_t cur = __atomic_load_n(&gLastLevel, __ATOMIC_ACQUIRE);
			if (cur >= kMinLitLevel) {
				__atomic_store_n(&gSavedLevel, cur, __ATOMIC_RELEASE);
			}
			__atomic_store_n(&gZeroAtMs, blNowMs(), __ATOMIC_RELEASE);
			if (loop && wakeGuardTimer) {
				loop->runAction(&BaldurBacklight::updateWakeGuardAction, this, nullptr);
			}
			scheduleApply(0U, true, false);
		} else {
			__atomic_store_n(&gPanelSleeping, 0U, __ATOMIC_RELEASE);
			__atomic_store_n(&gZeroAtMs, 0ULL, __ATOMIC_RELEASE);
			__atomic_store_n(&gLastDirectNitsMs, 0ULL, __ATOMIC_RELEASE);
			__atomic_store_n(&gLastWakeMs, blNowMs(), __ATOMIC_RELEASE);
			uint32_t restore = __atomic_load_n(&gSavedLevel, __ATOMIC_ACQUIRE);
			if (restore < kWakeMinLevel) {
				restore = kInitLevel;
			}
			scheduleApply(restore, true, true);
			if (loop && wakeGuardTimer) {
				loop->runAction(&BaldurBacklight::updateWakeGuardAction, this, (void *)(uintptr_t)1);
			}
		}
	}

	bool startBacklight()
	{
		loop = IOWorkLoop::workLoop();
		wakeGuardTimer = IOTimerEventSource::timerEventSource(this, &BaldurBacklight::wakeGuardFired);
		applyCall = thread_call_allocate(&BaldurBacklight::applyWorker, this);
		if (!loop || !wakeGuardTimer || !applyCall ||
		    loop->addEventSource(wakeGuardTimer) != kIOReturnSuccess) {
			return false;
		}

		/* Read current bootloader brightness from AW99706 CFG4/CFG5 if present. */
		uint8_t msb = 0U, lsb = 0U;
		if (baldur_i2c_reg_read8(BALDUR_I2C_BUS_12_BACKLIGHT, BALDUR_AW99706_I2C_ADDR,
		                         BALDUR_AW99706_REG_BRT_MSB, &msb) == 0 &&
		    baldur_i2c_reg_read8(BALDUR_I2C_BUS_12_BACKLIGHT, BALDUR_AW99706_I2C_ADDR,
		                         BALDUR_AW99706_REG_BRT_LSB, &lsb) == 0) {
			const uint32_t hwLvl = (((uint32_t)msb & 0x0FU) << 8) | (uint32_t)lsb;
			if (hwLvl >= kMinLitLevel && hwLvl <= kMaxLevel) {
				curLevel = hwLvl;
				__atomic_store_n(&gLastLevel, hwLvl, __ATOMIC_RELEASE);
				__atomic_store_n(&gSavedLevel, hwLvl, __ATOMIC_RELEASE);
			}
		}

		uint32_t control = 1U;
		PE_parse_boot_argn("backlight-control", &control, sizeof(control));
		bool imp = false;
		if (control == 1U && impersonate()) {
			imp = true;
			setProperty("NativeSandboxGrantProcess", "backboardd,WindowServer,corebrightnessd");
			setProperty("backlight-control", kOSBooleanTrue);
			setProperty("SyncDBV", kOSBooleanFalse);
			const uint8_t force = 1U;
			if (OSData *data = OSData::withBytes(&force, sizeof(force))) {
				setProperty("force-brightness-control", data);
				data->release();
			}
		}
		publishCalibration();
		publishParameters(curLevel);
		setProperty("HephaestusThermalVersion", 1ULL, 32);
		setProperty("BaldurExtFlush", 0ULL, 32);
		setProperty("BaldurExtPacing", 0ULL, 32);
		registerService();
		__atomic_store_n(&gStage, imp ? 4 : 3, __ATOMIC_RELEASE);
		baldur_boot_log("baldur-bl: AW99706A@0x76 registered imp=%d init=%u/4095 nits=%u..%u\r\n",
		                imp ? 1 : 0, (unsigned)curLevel, (unsigned)kMinNits, (unsigned)kMaxNits);
		return true;
	}

	IOReturn setProperties(OSObject *properties) override
	{
		OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
		if (!dict) {
			return kIOReturnBadArgument;
		}
		OSObject *pace = dict->getObject("BaldurExtPacing");
		if (OSObject *request = pace ? pace : dict->getObject("BaldurExtFlush")) {
			OSNumber *value = OSDynamicCast(OSNumber, request);
			if (!value || value->unsigned64BitValue() > (pace ? 1U : 4U)) return kIOReturnBadArgument;
			auto apply = pace ? &baldur_dp_set_external_pacing : &baldur_dp_set_external_flush;
			if (!apply) return kIOReturnUnsupported;
			// Serialize the policy and its registry readback, without
			// waiting for the current frame or touching panel power.
			if (__atomic_exchange_n(&settingExtFlush, true, __ATOMIC_ACQUIRE)) return kIOReturnBusy;
			const bool ok = apply(value->unsigned32BitValue());
			if (ok) setProperty(pace ? "BaldurExtPacing" : "BaldurExtFlush", value);
			__atomic_store_n(&settingExtFlush, false, __ATOMIC_RELEASE);
			return ok ? kIOReturnSuccess : kIOReturnNotReady;
		}
		if (OSObject *request = dict->getObject("BaldurDpPattern")) {
			OSNumber *value = OSDynamicCast(OSNumber, request);
			if (!value || value->unsigned64BitValue() < 1U || value->unsigned64BitValue() > 12U)
				return kIOReturnBadArgument;
			if (!&baldur_dp_repeat_pattern) return kIOReturnUnsupported;
			return baldur_dp_repeat_pattern(value->unsigned32BitValue()) ? kIOReturnSuccess : kIOReturnNotReady;
		}
		if (OSObject *request = dict->getObject("HephaestusThermalControl")) {
			OSNumber *value = OSDynamicCast(OSNumber, request);
			return value ? thermalControl(this, value->unsigned64BitValue()) : kIOReturnBadArgument;
		}
		if (dict->getObject("HephaestusThermalStatus") || dict->getObject("HephaestusThermalVersion"))
			return kIOReturnBadArgument;
		if (OSNumber *test = OSDynamicCast(OSNumber, dict->getObject("BaldurOverlayTest"))) {
			const uint64_t action = test->unsigned64BitValue();
			// Independent observation window. Leave the three-bit queue intact.
			if (action == 8) return baldur_dpu_request_vig() ? kIOReturnSuccess : kIOReturnNotReady;
			if (action < 1 || action > 7) return kIOReturnBadArgument;
			// Poll/IRQ select how the primary waits. They never program a
			// second plane, including when DP owns the other display path.
			if (action != 4 && action != 5 && !baldur_dpu_overlay_ready()) return kIOReturnNotReady;
			uint64_t dt;
			nanoseconds_to_absolutetime(1500000000ULL, &dt);
			__atomic_store_n(&gBaldurOverlayTest, ((mach_absolute_time() + dt) & ~7ULL) | action, __ATOMIC_RELEASE);
			return kIOReturnSuccess;
		}
		if (OSCollectionIterator *it = OSCollectionIterator::withCollection(dict)) {
			while (const OSSymbol *sym = OSDynamicCast(OSSymbol, it->getNextObject())) {
				if (OSObject *val = dict->getObject(sym)) {
					setProperty(sym, val);
				}
			}
			it->release();
		}

		uint32_t goal = __atomic_load_n(&curLevel, __ATOMIC_ACQUIRE);
		bool handled = false;
		bool wroteNits = false;
		const uint64_t nowMs0 = blNowMs();

		if (OSNumber *mn = OSDynamicCast(OSNumber, dict->getObject("BrightnessMilliNits"))) {
			const int32_t raw = (int32_t)mn->unsigned32BitValue();
			goal = baldur_bl_millinits_to_level(raw, kMaxNits);
			if (raw > 0 && goal < kMinLitLevel) {
				goal = kMinLitLevel;
			}
			if (raw > 0) {
				__atomic_store_n(&gLastDirectNitsMs, nowMs0, __ATOMIC_RELEASE);
			}
			handled = true;
		} else if (OSNumber *nits = OSDynamicCast(OSNumber, dict->getObject("brightness-nits"))) {
			const int32_t raw = (int32_t)nits->unsigned32BitValue();
			goal = baldur_bl_nits_to_level(raw, kMaxNits);
			if (raw > 0 && goal < kMinLitLevel) {
				goal = kMinLitLevel;
			}
			if (raw > 0) {
				__atomic_store_n(&gLastDirectNitsMs, nowMs0, __ATOMIC_RELEASE);
			}
			wroteNits = true;
			handled = true;
		} else if (OSNumber *brt = OSDynamicCast(OSNumber, dict->getObject("brightness"))) {
			const int32_t raw = (int32_t)brt->unsigned32BitValue();
			goal = (raw <= 0) ? 0U : ((uint32_t)raw > kMaxLevel ? kMaxLevel : (uint32_t)raw);
			if (raw > 0) {
				__atomic_store_n(&gLastDirectNitsMs, nowMs0, __ATOMIC_RELEASE);
			}
			handled = true;
		} else {
			const uint64_t lastDirect = __atomic_load_n(&gLastDirectNitsMs, __ATOMIC_ACQUIRE);
			const bool allowFallback = (lastDirect == 0ULL) ||
			    (nowMs0 >= lastDirect && (nowMs0 - lastDirect) >= 250ULL);
			if (allowFallback) {
				if (OSDictionary *dbDict = OSDynamicCast(OSDictionary, dict->getObject("DisplayBrightness"))) {
					static const char *const kNitsKeys[3] = { "Nits", "NitsPhysical", "NitsSDR" };
					int32_t nv = 0;
					for (unsigned ki = 0U; ki < 3U && nv <= 0; ++ki) {
						if (OSNumber *cand = OSDynamicCast(OSNumber, dbDict->getObject(kNitsKeys[ki]))) {
							int32_t v = (int32_t)cand->unsigned32BitValue();
							if (v > 0) {
								nv = v;
							}
						}
					}
					if (nv > 0) {
						const int32_t nvFixed = (nv <= (int32_t)kMaxNits) ? (nv << 16) : nv;
						goal = baldur_bl_nits_to_level(nvFixed, kMaxNits);
						if (goal < kMinLitLevel) {
							goal = kMinLitLevel;
						}
						handled = true;
					} else if (OSNumber *db = OSDynamicCast(OSNumber, dbDict->getObject("Brightness"))) {
						const int32_t bv = (int32_t)db->unsigned32BitValue();
						if (bv > 0 && bv <= 0x10000) {
							goal = baldur_bl_slider_to_level(bv);
							if (goal < kMinLitLevel) {
								goal = kMinLitLevel;
							}
							handled = true;
						}
					}
				} else if (OSNumber *sp = OSDynamicCast(OSNumber, dict->getObject("DisplayBrightnessSliderPosition"))) {
					const int32_t sv = (int32_t)sp->unsigned32BitValue();
					if (sv > 0 && sv <= 0x10000) {
						goal = baldur_bl_slider_to_level(sv);
						if (goal < kMinLitLevel) {
							goal = kMinLitLevel;
						}
						handled = true;
					}
				}
			}
		}

		if (!handled) {
			return kIOReturnSuccess;
		}
		if (goal == 0U && __atomic_load_n(&gPanelSleeping, __ATOMIC_ACQUIRE) == 0U) {
			const uint64_t wakeMs = __atomic_load_n(&gLastWakeMs, __ATOMIC_ACQUIRE);
			if (wakeMs != 0ULL && nowMs0 >= wakeMs && (nowMs0 - wakeMs) < kWakeZeroGuardMs) {
				return kIOReturnSuccess;
			}
		}

		__atomic_fetch_add(&gReqCount, 1U, __ATOMIC_RELAXED);
		if (goal >= kMinLitLevel) {
			__atomic_store_n(&gSavedLevel, goal, __ATOMIC_RELEASE);
			__atomic_store_n(&gZeroAtMs, 0ULL, __ATOMIC_RELEASE);
			__atomic_store_n(&gPanelSleeping, 0U, __ATOMIC_RELEASE);
		} else if (goal == 0U) {
			const uint32_t cur = __atomic_load_n(&gLastLevel, __ATOMIC_ACQUIRE);
			if (cur >= kMinLitLevel) {
				__atomic_store_n(&gSavedLevel, cur, __ATOMIC_RELEASE);
			}
			__atomic_store_n(&gZeroAtMs, nowMs0, __ATOMIC_RELEASE);
			__atomic_store_n(&gPanelSleeping, 1U, __ATOMIC_RELEASE);
		}
		scheduleApply(goal, false, false);
		publishParameters(goal, !wroteNits);
		return kIOReturnSuccess;
	}
};

/* Custom OSDefineMetaClassAndStructors so getMetaClass() answers AppleARMBacklight once impersonated. */
BaldurBacklight::MetaClass BaldurBacklight::gMetaClass;
const OSMetaClass *const BaldurBacklight::metaClass = &BaldurBacklight::gMetaClass;
const OSMetaClass *const BaldurBacklight::superClass = &IOService::gMetaClass;
BaldurBacklight::BaldurBacklight(const OSMetaClass *meta) : IOService(meta) {}
BaldurBacklight::~BaldurBacklight() {}
const OSMetaClass *
BaldurBacklight::getMetaClass() const
{
	return (__atomic_load_n(&gImpersonating, __ATOMIC_ACQUIRE) && gAppleClass) ? gAppleClass : &gMetaClass;
}
OSMetaClassConstructorInit(BaldurBacklight, IOService, )
OSDefineDefaultStructors(BaldurBacklight, IOService)

static BaldurBacklight *gBacklightInst = nullptr;

extern "C" void
baldur_backlight_start(void)
{
	if (__atomic_load_n(&gBacklightInst, __ATOMIC_ACQUIRE) != nullptr) {
		return;
	}
	uint32_t blEn = 1U;
	PE_parse_boot_argn("backlight", &blEn, sizeof(blEn));
	if (blEn == 0U) {
		return;
	}
	if (baldur_i2c_ensure_bus(BALDUR_I2C_BUS_12_BACKLIGHT, 400U) != 0 ||
	    baldur_i2c_probe(BALDUR_I2C_BUS_12_BACKLIGHT, BALDUR_AW99706_I2C_ADDR) != 0) {
		__atomic_store_n(&gStage, -1, __ATOMIC_RELEASE);
		baldur_boot_log("baldur-bl: AW99706A@0x76 on I2C12 not responding\r\n");
		return;
	}
	__atomic_store_n(&gStage, 1, __ATOMIC_RELEASE);

	BaldurBacklight *bl = OSTypeAlloc(BaldurBacklight);
	IOService *platform = IOService::getPlatform();
	if (!bl || !platform || !bl->init() || !bl->attach(platform) || !bl->startBacklight()) {
		if (bl) {
			if (platform) {
				bl->detach(platform);
			}
			bl->release();
		}
		__atomic_store_n(&gStage, -2, __ATOMIC_RELEASE);
		return;
	}
	__atomic_store_n(&gBacklightInst, bl, __ATOMIC_RELEASE);
	bl->release(); /* platform retains it */
}

extern "C" bool
baldur_backlight_power(bool on)
{
	BaldurBacklight *bl = __atomic_load_n(&gBacklightInst, __ATOMIC_ACQUIRE);
	if (!bl) {
		const uint32_t target = on ? __atomic_load_n(&gSavedLevel, __ATOMIC_ACQUIRE) : 0U;
		return aw99706ProgramHardware((uint16_t)(target ? target : (on ? kInitLevel : 0U)), on);
	}
	bl->handleDisplayPower(on);
	return true;
}

extern "C" void
baldur_backlight_note_frame(void)
{
	/* Never re-enable backlight on a stale frame swap while panel is asleep or lid is closed. */
	if ((__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1U) != 0U) {
		return;
	}
	if (&native_keyboard_lid_closed &&
	    __atomic_load_n(&native_keyboard_lid_closed, __ATOMIC_ACQUIRE) != 0U) {
		return;
	}
	const uint32_t sleeping = __atomic_load_n(&gPanelSleeping, __ATOMIC_RELAXED);
	const uint32_t lastLvl  = __atomic_load_n(&gLastLevel, __ATOMIC_RELAXED);
	if (sleeping == 0U && lastLvl != 0U) {
		return;
	}
	uint64_t zeroMs = __atomic_load_n(&gZeroAtMs, __ATOMIC_ACQUIRE);
	const uint64_t nowMs = blNowMs();
	if (zeroMs == 0ULL || nowMs < zeroMs || (nowMs - zeroMs) < kSwapWakeDebMs) {
		return;
	}
	if (!__atomic_compare_exchange_n(&gZeroAtMs, &zeroMs, 0ULL, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
		return;
	}
	(void)baldur_backlight_power(true);
}

extern "C" bool
baldur_backlight_set_level(uint16_t level_12bit)
{
	if (level_12bit > kMaxLevel) {
		level_12bit = (uint16_t)kMaxLevel;
	}
	if (aw99706ProgramHardware(level_12bit, false)) {
		__atomic_store_n(&gLastLevel, level_12bit, __ATOMIC_RELEASE);
		if (level_12bit >= kMinLitLevel) {
			__atomic_store_n(&gSavedLevel, level_12bit, __ATOMIC_RELEASE);
		}
		return true;
	}
	return false;
}

extern "C" size_t
baldur_backlight_format_diag(char *buf, size_t cap)
{
	if (!buf || cap < 32U) {
		return 0U;
	}
	int n = snprintf(buf, cap,
	    "BL(AW99706@0x76): st=%d lvl=%u sav=%u req=%u ok=%u fail=%u slp=%u",
	    (int)__atomic_load_n(&gStage, __ATOMIC_ACQUIRE),
	    (unsigned)__atomic_load_n(&gLastLevel, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gSavedLevel, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gReqCount, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gWriteOk, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gWriteFail, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&gPanelSleeping, __ATOMIC_RELAXED));
	return (n > 0) ? ((size_t)n < cap ? (size_t)n : cap - 1U) : 0U;
}
