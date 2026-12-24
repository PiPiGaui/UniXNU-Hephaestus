/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * macOS 27.3 (26C5035r) External DisplayPort IOMobileFramebufferLegacy Service.
 *
 * Publishes a second genuine IOMobileFramebufferLegacy service under `/arm-io/dispext0`
 * (`isMainDisplay() == false`) via runtime live-vtable adoption (zero fixed-VA .S stubs).
 * Backed by `BaldurDp.cpp` (SM8850P mdss_dp0 + DPU v13.0 CTL_1/INTF_0), DPU SMMU slots 4..7,
 * and hardware INTF_0 VSync IRQ (`baldur_ext_vblank_register`).
 */
#include <stdint.h>
#include <string.h>

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <ptrauth.h>

#include "../BaldurPlatformIpc/BaldurPlatformIpc.h"
#include "../BaldurDpuDisplay/BaldurDpuDisplay.h"
#include "BaldurUsbDp.h"
#include "BaldurUsbSlots.h"

extern "C" {
/* Live-slid IOMobileFramebufferLegacy helpers exported by BaldurGopDisplay/GopDisplaySupport.cpp */
IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *) __attribute__((weak_import));
uint64_t native_legacy_surface_width(OSObject *) __attribute__((weak_import));
uint64_t native_legacy_surface_height(OSObject *) __attribute__((weak_import));
uint64_t native_legacy_surface_stride(OSObject *) __attribute__((weak_import));
void     native_legacy_vsync_notify(void *display, uint64_t ts, uint64_t cont, uint64_t interval) __attribute__((weak_import));
void     native_legacy_hotplug_notify(void *display, uint64_t state) __attribute__((weak_import));
bool     native_legacy_set_refresh_properties(void *display) __attribute__((weak_import));
uint32_t native_ufs_dpu_map(unsigned slot, const uint64_t *pages, unsigned count) __attribute__((weak_import));
}

namespace {

constexpr unsigned kExtSlotBase = 4U; /* DPU SMMU slots 4..7 reserved for External DP */
constexpr unsigned kExtScratchSlot = 7U;
constexpr unsigned kExtMaxPages = 8192U; /* 32 MiB */

struct ExtDisplayState {
	IOService *dispObj = nullptr;
	IOService *nub = nullptr;
	bool       connected = false;
	unsigned   nextSlot = 0U;
	uint64_t  *pageList = nullptr;
	IOBufferMemoryDescriptor *blackBuf = nullptr;
	uint32_t   blackIova = 0U;
	struct BaldurDpTiming curMode = {};
	volatile uint32_t vsyncs = 0U;
	volatile uint32_t flips = 0U;
};

ExtDisplayState *volatile gExt = nullptr;
volatile uint32_t gExtStarted = 0U;

const OSMetaClass *gFbMeta = nullptr;
uintptr_t gFbOrigVt = 0, gFbSlide = 0;
uint64_t *gFbCustomVt = nullptr;

void extInstallSlot(uint64_t *tbl, unsigned slot, void *fn)
{
	void *stripped = ptrauth_strip(fn, ptrauth_key_function_pointer);
	uint64_t disc = ptrauth_blend_discriminator(&tbl[slot], baldur_extfb_slot_diversity[slot]);
	tbl[slot] = (uint64_t)(uintptr_t)ptrauth_sign_unauthenticated(
	    stripped, ptrauth_key_function_pointer, disc);
}

bool extIsMainDisplay(void *) { return false; }

bool extStart(IOService *self, IOService *provider)
{
	const volatile uint64_t *entries = reinterpret_cast<const volatile uint64_t *>(gFbOrigVt);
	uintptr_t mod = ptrauth_blend_discriminator((void *)&entries[190U], baldur_extfb_slot_diversity[190U]);
	typedef bool (*StartFn)(IOService *, IOService *);
	StartFn origStart = reinterpret_cast<StartFn>(ptrauth_auth_and_resign(
	    (void *)(uintptr_t)entries[190U], ptrauth_key_function_pointer, mod,
	    ptrauth_key_function_pointer, 0));
	if (!origStart(self, provider)) return false;
	self->setProperty("external", kOSBooleanTrue);
	self->setProperty("IOFramebufferOpenGLIndex", 1ULL, 32);
	if (native_legacy_set_refresh_properties) {
		(void)native_legacy_set_refresh_properties(self);
	}
	self->registerService();
	return true;
}

void onExtVblank(uint64_t absTime, uint64_t contTime, void *ctx)
{
	ExtDisplayState *st = static_cast<ExtDisplayState *>(ctx);
	if (!st || !st->dispObj || !st->connected) return;
	__atomic_fetch_add(&st->vsyncs, 1U, __ATOMIC_RELAXED);
	uint32_t hz = st->curMode.refresh_hz ? st->curMode.refresh_hz : 60U;
	uint64_t interval = 1000000000ULL / hz;
	if (native_legacy_vsync_notify) {
		native_legacy_vsync_notify(st->dispObj, absTime, contTime, interval);
	}
}

void onDpHotplug(bool connected, void *ctx)
{
	ExtDisplayState *st = static_cast<ExtDisplayState *>(ctx);
	if (!st || !st->dispObj) return;
	st->connected = connected;
	if (connected) {
		if (baldur_dp_get_active_mode(&st->curMode)) {
			uint32_t stride = st->curMode.width * 4U;
			(void)baldur_dp_dpu_start(&st->curMode, st->blackIova, stride, true);
			uint8_t edid[256];
			unsigned elen = baldur_dp_get_edid(edid, sizeof(edid));
			if (elen >= 128U) {
				if (OSData *ed = OSData::withBytes(edid, elen)) {
					st->dispObj->setProperty("EDID", ed);
					ed->release();
				}
			}
		}
		if (native_legacy_hotplug_notify) {
			native_legacy_hotplug_notify(st->dispObj, 1ULL);
		}
		baldur_boot_log("BALDUR-EXTDISP: hotplug CONNECTED %ux%u@%uHz\n",
		                st->curMode.width, st->curMode.height, st->curMode.refresh_hz);
	} else {
		baldur_dp_dpu_stop();
		if (native_legacy_hotplug_notify) {
			native_legacy_hotplug_notify(st->dispObj, 0ULL);
		}
		baldur_boot_log("BALDUR-EXTDISP: hotplug DISCONNECTED\n");
	}
}

void extDisplayThread(void *, wait_result_t)
{
	/* Wait for primary GopDisplay / IOMobileFramebufferLegacy prelinked class to be ready */
	IOSleep(4000);
	const OSSymbol *sym = OSSymbol::withCString("IOMobileFramebufferLegacy");
	const OSMetaClass *meta = sym ? OSMetaClass::getMetaClassWithName(sym) : nullptr;
	if (sym) sym->release();
	if (!meta || meta->getClassSize() != BALDUR_EXTFB_INSTANCE_SIZE) {
		baldur_boot_log("BALDUR-EXTDISP: IOMobileFramebufferLegacy unavailable\n");
		thread_terminate(current_thread());
	}
	uintptr_t slide = reinterpret_cast<uintptr_t>(meta) - (uintptr_t)BALDUR_EXTFB_METACLASS_VA;
	uintptr_t origVt = (uintptr_t)BALDUR_EXTFB_VTABLE_VA + slide;
	uint64_t *tbl = static_cast<uint64_t *>(IOMallocZeroData(sizeof(uint64_t) * BALDUR_EXTFB_SLOT_COUNT));
	if (!tbl) thread_terminate(current_thread());

	const uint64_t *src = reinterpret_cast<const uint64_t *>(origVt);
	for (uint32_t i = 0; i < BALDUR_EXTFB_SLOT_COUNT; ++i) {
		void *stripped = ptrauth_strip((void *)(uintptr_t)src[i], ptrauth_key_function_pointer);
		uint64_t disc = ptrauth_blend_discriminator(&tbl[i], baldur_extfb_slot_diversity[i]);
		tbl[i] = (uint64_t)(uintptr_t)ptrauth_sign_unauthenticated(
		    stripped, ptrauth_key_function_pointer, disc);
	}
	gFbMeta = meta;
	gFbOrigVt = origVt;
	gFbSlide = slide;
	gFbCustomVt = tbl;
	extInstallSlot(tbl, 190U, (void *)&extStart);
	extInstallSlot(tbl, 353U, (void *)&extIsMainDisplay);

	ExtDisplayState *st = static_cast<ExtDisplayState *>(IOMallocZeroData(sizeof(ExtDisplayState)));
	void *rawObj = IOMallocZeroData(BALDUR_EXTFB_INSTANCE_SIZE);
	if (!st || !rawObj) thread_terminate(current_thread());

	/* Allocate 1-page solid-black scratch buffer mapped into DPU SMMU slot 7 */
	st->blackBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, 4096U, 0xFFFFFFFFULL);
	if (st->blackBuf && native_ufs_dpu_map) {
		memset(st->blackBuf->getBytesNoCopy(), 0, 4096U);
		uint64_t pa = st->blackBuf->getPhysicalSegment(0, nullptr);
		st->blackIova = native_ufs_dpu_map(kExtScratchSlot, &pa, 1U);
	}

	typedef void (*C2Fn)(void *, const OSMetaClass *);
	uintptr_t c2Addr = (uintptr_t)BALDUR_EXTFB_C2_VA + slide;
	C2Fn c2 = reinterpret_cast<C2Fn>(ptrauth_sign_unauthenticated(
	    (void *)c2Addr, ptrauth_key_function_pointer, 0));
	c2(rawObj, meta);
	uint64_t vdisc = ptrauth_blend_discriminator(rawObj, 0xCDA1U);
	*reinterpret_cast<uintptr_t *>(rawObj) = (uintptr_t)ptrauth_sign_unauthenticated(
	    tbl, ptrauth_key_cxx_vtable_pointer, vdisc);
	IOService *disp = reinterpret_cast<IOService *>(rawObj);
	st->dispObj = disp;

	IOService *nub = new IOService;
	if (nub && nub->init()) {
		nub->setName("dispext0");
		if (IORegistryEntry *armIo = IORegistryEntry::fromPath("/arm-io", gIODTPlane)) {
			nub->attachToParent(armIo, gIODTPlane);
			armIo->release();
		}
		if (IOService *res = IOService::getResourceService()) {
			if (nub->attach(res) && nub->start(res)) {
				st->nub = nub;
				if (disp->init() && disp->attach(nub) && disp->start(nub)) {
					__atomic_store_n(&gExt, st, __ATOMIC_RELEASE);
					baldur_ext_vblank_register(onExtVblank, st);
					baldur_dp_set_hotplug_cb(onDpHotplug, st);
					baldur_boot_log("BALDUR-EXTDISP: /arm-io/dispext0 IOMobileFramebufferLegacy published\n");
				}
			}
		}
	}
	thread_terminate(current_thread());
}

} /* namespace */

extern "C" void
baldur_external_display_start(void)
{
	if (__atomic_exchange_n(&gExtStarted, 1U, __ATOMIC_ACQ_REL)) return;
	uint32_t dpLvl = 0U;
	if (!PE_parse_boot_argn("dp", &dpLvl, sizeof(dpLvl)) || dpLvl < 3U) return;
	thread_t th = nullptr;
	if (kernel_thread_start(extDisplayThread, nullptr, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
}
