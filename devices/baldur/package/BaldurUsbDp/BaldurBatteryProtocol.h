/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Lenovo TB323FU, Kaanapali SOCCP PMIC_RTR_SOCCP_APPS.
 * SM8350-style qcom_battmgr integer GETs, as used by IcelandBatteryProbe.
 * No notification subscription, charging controls, or OEM requests.
 */
#ifndef BALDUR_BATTERY_PROTOCOL_H
#define BALDUR_BATTERY_PROTOCOL_H

#include <stdint.h>

/* Zero-initialize once. Call receive() and tick() on the GLINK worker only.
 * The five published fields change together when tick() returns true. */
struct BaldurBatteryProtocol {
    int percent, charging, external, millivolts, milliamps;
    uint32_t requests, replies, successes, timeouts, lastOp, lastProperty;
    int lastStatus;  // firmware result, transport -1/-2, timeout -3, invalid capacity -4

    enum : uint32_t {
        Owner = 32778, RequestResponse = 1, BatteryGet = 0x30, UsbGet = 0x32,
        Capacity = 0, Status, Online, Voltage, Current, Count,
        ReplyTicks = 50, RetryTicks = 100, PollTicks = 250
    };
    uint32_t field, waitTicks, pauseTicks, valid, raw[Count];

    static inline uint32_t load32(const uint8_t *p) {
        return uint32_t(p[0]) | (uint32_t(p[1]) << 8) |
               (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
    }

    void receive(const void *data, uint32_t len) {
        if (!waitTicks || !data || len < 24u) return;
        const uint8_t *p = static_cast<const uint8_t *>(data);
        if (load32(p) != Owner || load32(p + 4) != RequestResponse ||
            load32(p + 8) != lastOp || load32(p + 12) != lastProperty) return;
        ++replies;
        lastStatus = int32_t(load32(p + 20));
        if (!lastStatus) {
            raw[field] = load32(p + 16);
            if (field == Capacity && raw[field] > 10000u) lastStatus = -4;
            else valid |= 1u << field;
        }
        waitTicks = 0;
        ++field;
    }

    /* 20 ms per tick, one outstanding request. A failed optional field
     * stays unknown for this sample, never inherited from an older one. */
    bool tick(int up, int (*send)(const void *, uint32_t)) {
        if (!up) {
            field = valid = waitTicks = pauseTicks = 0;
            return false;
        }
        if (pauseTicks && --pauseTicks) return false;
        if (waitTicks) {
            if (--waitTicks) return false;
            ++timeouts;
            lastStatus = -3;
            ++field;
        }
        if (field && !(valid & (1u << Capacity))) {
            field = valid = 0;
            pauseTicks = RetryTicks;
            return false;
        }
        if (field == Count) {
            percent = int(raw[Capacity] / 100u);
            // POWER_SUPPLY_STATUS: 1 charging, 2 discharging, 3 idle, 4 full.
            charging = (valid & (1u << Status)) && raw[Status] >= 1u && raw[Status] <= 4u
                       ? int(raw[Status] == 1u) : -1;
            external = (valid & (1u << Online)) && raw[Online] <= 2u
                       ? int(raw[Online] != 0u) : -1;
            millivolts = (valid & (1u << Voltage)) && int32_t(raw[Voltage]) > 0
                         ? int(raw[Voltage] / 1000u) : 0;
            // TB323FU Linux patch 0107: Kaanapali reports discharge-positive uA.
            milliamps = (valid & (1u << Current)) && int32_t(raw[Current]) != INT32_MIN
                        ? -(int32_t(raw[Current]) / 1000) : INT32_MIN;
            ++successes;
            field = valid = 0;
            pauseTicks = PollTicks;
            return true;
        }

        // Little-endian ARM64. GET payload is { battery_id, property_id, value }.
        static const uint8_t properties[Count] = {4, 0, 0, 7, 9};
        lastOp = field == Online ? UsbGet : BatteryGet;
        lastProperty = properties[field];
        const uint32_t packet[6] = {Owner, RequestResponse, lastOp, 0, lastProperty, 0};
        waitTicks = ReplyTicks;
        const int rc = send(packet, sizeof(packet));
        if (rc) {
            waitTicks = 0;
            lastStatus = rc;
            if (rc != -1) field = valid = 0;
        } else {
            ++requests;
        }
        return false;
    }
};

#endif
