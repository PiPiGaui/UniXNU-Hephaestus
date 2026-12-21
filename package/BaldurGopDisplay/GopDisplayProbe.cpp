// SPDX-License-Identifier: BSD-2-Clause-Patent
// BALDUR macOS 27 GopFramebuffer offline probe entry points (pl21).
//
// The xnu-12377 offline series (os:patches/xnu/offline-component-load-probes.patch
// and offline-legacy-start.patch) calls native_legacy_display_probe() from
// bsd_init / the IOMobileFramebuffer client diagnostic and
// native_legacy_display_late_probe() at the end of bsd_autoconf whenever
// CONFIG_XNU_NATIVE_LEGACY_DISPLAY is enabled. The macOS override starts the
// same path from BaldurMacos27Services; on the default iPadOS 27 profile this
// unit is the only caller, so the archive must define both symbols.
//
// Both entries only schedule the single idempotent
// native_baldur_gop_display_start() on a kernel thread after boot settles, as
// the macOS services thread does. bsd_init/bsd_autoconf therefore never block
// waiting for IOSurfaceRoot, and GopDisplayStart itself gates everything on
// baldur-gop=1 (default off leaves the console and the rest of boot alone).
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <libkern/libkern.h>

extern "C" void native_baldur_gop_display_start(void);

static volatile uint32_t gBaldurGopProbeScheduled;

static void baldur_gop_probe_thread(void *)
{
    /* Same settle delay as BaldurMacos27Services: bsd_init finishes root
     * mount and IOKit matching before IOSurfaceRoot is probed. */
    IOSleep(3000);
    printf("BALDUR GopDisplay: offline probe start\n");
    native_baldur_gop_display_start();
    IOExitThread();
}

static void baldur_gop_schedule_start(void)
{
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&gBaldurGopProbeScheduled, &expected, 1u, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return;
    }
    IOThread thread = IOCreateThread(baldur_gop_probe_thread, nullptr);
    if (!thread) {
        __atomic_store_n(&gBaldurGopProbeScheduled, 0u, __ATOMIC_RELEASE);
        printf("BALDUR GopDisplay: probe thread creation failed\n");
    }
}

extern "C" void native_legacy_display_probe(void)
{
    baldur_gop_schedule_start();
}

extern "C" void native_legacy_display_late_probe(void)
{
    baldur_gop_schedule_start();
}
