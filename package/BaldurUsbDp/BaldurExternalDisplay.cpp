// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB323FU DP0. The DP worker attaches this service once, after link training.
// NativeLegacyDisplay owns its work loop, modes, swaps and subsequent hotplug
// events. Keep the external provider separate from the boot console provider.

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSMetaClass.h>

#include "../BaldurPlatformIpc/BaldurPlatformIpc.h"
#include "BaldurUsbDp.h"

extern "C" IOService *baldur_gop_external_allocate(void) __attribute__((weak_import));

namespace {
// Register exactly once. The boot path publishes the empty connector,
// the explicit DP request can retry if boot publication failed.
volatile uint32_t gAttachState;
IOService *gExternalProvider = nullptr;
IOService *gExternalDisplay = nullptr;

IOService *makeExternalProvider()
{
	// Match GopDisplayStart.cpp. The family queries AppleARMIODevice
	// properties through this nub. No console memory is installed here.
	OSObject *object = OSMetaClass::allocClassWithName("AppleARMIODevice");
	IOService *provider = OSDynamicCast(IOService, object);
	if (provider && provider->init()) return provider;
	OSSafeReleaseNULL(object);
	provider = new IOService;
	if (provider && provider->init()) return provider;
	OSSafeReleaseNULL(provider);
	return nullptr;
}
} // namespace

static bool attachConnector()
{
	if (gExternalDisplay && gExternalProvider) return true;
	if (!baldur_gop_external_allocate) {
		baldur_boot_log("BALDUR-EXTDISP: external GOP backend unavailable\n");
		return false;
	}

	IOService *resources = IOService::getResourceService();
	IORegistryEntry *armIo = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
	IOService *provider = nullptr;
	IOService *display = nullptr;
	bool attached = false, started = false, inTree = false, bound = false;
	const char *stage = "IOResources/arm-io";
	do {
		if (!resources || !armIo) break;
		stage = "provider init";
		provider = makeExternalProvider();
		if (!provider) break;
		provider->setName("BaldurExternalFramebuffer");
		stage = "provider attach";
		if (!(attached = provider->attach(resources))) break;
		stage = "provider start";
		if (!(started = provider->start(resources))) break;

		// As in Sheng's LegacyDisplayProbe, only the framebuffer registers
		// for matching. The nub names the connector in the device tree.
		stage = "dispext0";
		char type[] = "ext-display-subsystem";
		if (!provider->setProperty("device_type", type, sizeof(type)) ||
		    !provider->setProperty("external", kOSBooleanTrue)) break;
		provider->setName("dispext0", gIODTPlane);
		if (!(inTree = provider->attachToParent(armIo, gIODTPlane))) break;

		stage = "display init";
		display = baldur_gop_external_allocate();
		if (!display || !display->init()) break;
		stage = "display properties";
		display->setName("IOMobileFramebuffer");
		if (!display->setProperty("IOClass", "IOMobileFramebuffer") ||
		    !display->setProperty("IOProviderClass", provider->getMetaClass()->getClassName()) ||
		    !display->setProperty("IOMatchCategory", "IOMobileFramebuffer") ||
		    !display->setProperty("external", kOSBooleanTrue)) break;

		stage = "display probe";
		SInt32 score = 0;
		if (display->probe(provider, &score) != display) break;
		stage = "display attach";
		if (!(bound = display->attach(provider))) break;
		stage = "display start";
		if (!display->start(provider)) break;

		gExternalProvider = provider;
		gExternalDisplay = display;
		armIo->release();
		display->registerService();
		baldur_boot_log("BALDUR-EXTDISP: registered /arm-io/dispext0 provider=%s offline\n",
		                provider->getMetaClass()->getClassName());
		return true;
	} while (false);

	baldur_boot_log("BALDUR-EXTDISP: failed at %s\n", stage);
	if (bound) display->detach(provider);
	OSSafeReleaseNULL(display);
	if (inTree) provider->detachFromParent(armIo, gIODTPlane);
	if (started) provider->stop(resources);
	if (attached) provider->detach(resources);
	OSSafeReleaseNULL(provider);
	OSSafeReleaseNULL(armIo);
	return false;
}

extern "C" bool baldur_external_attach(void)
{
	uint32_t expected = 0;
	if (!__atomic_compare_exchange_n(&gAttachState, &expected, 1U, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
		return expected == 2U;
	const bool registered = attachConnector();
	__atomic_store_n(&gAttachState, registered ? 2U : 0U, __ATOMIC_RELEASE);
	return registered;
}
