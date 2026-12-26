// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included by BaldurBattery.cpp. RX and tick run on the same SoCCP worker.
#pragma once
#include "BaldurBatteryProtocol.h"

extern "C" int baldur_soccp_send(const void *, uint32_t);
extern "C" void baldur_battery_soccp_receive(const uint8_t *, uint32_t);
extern "C" void baldur_battery_soccp_tick(int, unsigned);
extern "C" volatile uint32_t baldur_screen_state;

namespace {
static BaldurBatteryProtocol gCharger{};
}

extern "C" void
baldur_battery_soccp_receive(const uint8_t *data, uint32_t length)
{
    gCharger.receive(data, length);
}

extern "C" void
baldur_battery_soccp_tick(int up, unsigned pdSinks)
{
    // Never wait for a reply here. The same GLINK pump also delivers HPD.
    static unsigned ticks, samples;
    static uint32_t lastScreenOff = 0U;
    if (!up && source) source->removeProperty("BaldurPower");
    if (!up) __atomic_store_n(&gBaldurPdBypass, 0, __ATOMIC_RELEASE);
    bool enable = __atomic_load_n(&baldurPdAuto, __ATOMIC_ACQUIRE) == 1;
    const uint32_t screenOff = __atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1U;
    /* DEF-PD-04: while screen-off below 80% SoC, allow normal fast charge overnight. */
    if (screenOff && gCharger.percent >= 0 && gCharger.percent < 80) {
        enable = false;
    }
    /* Fast-restore on screen wake (1->0) if currently holding 100 mA and drawing current. */
    if (lastScreenOff && !screenOff && gCharger.saved) {
        int fastRestore = 1;
        (void)PE_parse_boot_argn("baldur-pd-fast-restore", &fastRestore, sizeof(fastRestore));
        if (fastRestore) {
            gCharger.restoring = true;
            gCharger.pauseTicks = 0;
        }
    }
    lastScreenOff = screenOff;
    if (gCharger.tick(up, baldur_soccp_send, enable, pdSinks)) {
        const bool bypassOn = gCharger.state &&
            (strcmp(gCharger.state, "holding") == 0 || strcmp(gCharger.state, "limited") == 0);
        __atomic_store_n(&gBaldurPdBypass, bypassOn ? 1 : 0, __ATOMIC_RELEASE);
        const int rc = baldur_battery_publish(gCharger.percent, gCharger.charging,
            gCharger.external, gCharger.millivolts, gCharger.milliamps);
        ++samples;
        if (source) {
            using P = BaldurBatteryProtocol;
            const auto &b = gCharger;
            uint64_t ns;
            absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
            char line[512];
            snprintf(line, sizeof(line),
                "sample=%u auto=%d state=%s pd_sinks=%u online=%d usb6=%d adapter=%d "
                "input_uv=%d input_ua=%d temp_raw=%d percent=%d charging=%d mv=%d ma=%d "
                "fcc_ua=%d max_ua=%d saved_ua=%u writes=%u held=%u timeouts=%u mask=%x stamp_us=%llu set_rc=%d",
                samples, enable, b.state, pdSinks, b.external, b.value(P::UsbType), b.value(P::Adapter),
                b.value(P::UsbVoltage), b.value(P::UsbCurrent), b.value(P::Temperature),
                b.percent, b.charging, b.millivolts, b.milliamps, b.value(P::Limit),
                b.value(P::Maximum), b.saved, b.writes, b.held, b.timeouts, b.valid, ns / 1000ull, b.setResult);
            source->setProperty("BaldurPower", line);
        }
        if (rc || samples <= 2 || samples % 12 == 0) {
            printf("BALDUR-BATT: sample=%u capacity=%d charging=%d external=%d mv=%d ma=%d publish=%d\n",
                samples, gCharger.percent, gCharger.charging, gCharger.external,
                gCharger.millivolts, gCharger.milliamps, rc);
        }
    }
    if (++ticks == 1500) {
        ticks = 0;
        printf("BALDUR-BATT: link=%d samples=%u tx=%u rx=%u timeouts=%u op=%x prop=%u status=%d\n",
            up, samples, gCharger.requests, gCharger.replies, gCharger.timeouts,
            gCharger.lastOp, gCharger.lastProperty, gCharger.lastStatus);
    }
}
