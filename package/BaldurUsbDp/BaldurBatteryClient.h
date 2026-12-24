// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included by BaldurBattery.cpp. RX and tick run on the same SoCCP worker.
#pragma once
#include "BaldurBatteryProtocol.h"

extern "C" int baldur_soccp_send(const void *, uint32_t);
extern "C" void baldur_battery_soccp_receive(const uint8_t *, uint32_t);
extern "C" void baldur_battery_soccp_tick(int);

namespace {
static BaldurBatteryProtocol gCharger{};
}

extern "C" void
baldur_battery_soccp_receive(const uint8_t *data, uint32_t length)
{
    gCharger.receive(data, length);
}

extern "C" void
baldur_battery_soccp_tick(int up)
{
    // Never wait for a reply here. The same GLINK pump also delivers HPD.
    static unsigned ticks, samples;
    if (gCharger.tick(up, baldur_soccp_send)) {
        const int rc = baldur_battery_publish(gCharger.percent, gCharger.charging,
            gCharger.external, gCharger.millivolts, gCharger.milliamps);
        ++samples;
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
