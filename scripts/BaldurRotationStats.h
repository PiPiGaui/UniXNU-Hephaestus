// SPDX-License-Identifier: MIT
#pragma once
#include <notify.h>
#include <stdint.h>
#include <time.h>

// One public diagnostic value from the sole rotation presenter.
// No wakeups, pixel data or frame handles. Only the HUD consumes this state.
// Low 32 bits: mean/P95 in us, then last-frame interactive QoS and a
// continuous decisecond timestamp. Never use this for frame ownership.
class BaldurRotationStats {
    int token = -1;
    const bool producer;
    static uint64_t tick() {
        return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 100000000ULL;
    }
public:
    explicit BaldurRotationStats(bool publish) : producer(publish) {
        if (notify_register_check("org.unixnu.baldur.rotation.host120.v1", &token)
            != NOTIFY_STATUS_OK) token = -1;
        if (producer && token >= 0) notify_set_state(token, 0);
    }
    ~BaldurRotationStats() {
        if (token < 0) return;
        if (producer) notify_set_state(token, 0);
        notify_cancel(token);
    }
    BaldurRotationStats(const BaldurRotationStats &) = delete;
    BaldurRotationStats &operator=(const BaldurRotationStats &) = delete;

    void update(uint64_t mean, uint64_t p95, bool interactive, bool valid) const {
        if (token < 0 || !producer) return;
        const uint64_t v = (tick() << 33) | (uint64_t(interactive) << 32) |
                           ((p95 & 65535) << 16) | (mean & 65535);
        notify_set_state(token, valid && mean <= 65535 && p95 <= 65535 ? v : 0);
    }
    bool read(unsigned &mean, unsigned &p95, bool &interactive) const {
        uint64_t v = 0;
        if (token < 0 || producer || notify_get_state(token, &v) != NOTIFY_STATUS_OK || !v)
            return false;
        if (((tick() - (v >> 33)) & 0x7fffffffULL) >= 30) return false;
        mean = unsigned(v & 65535);
        p95 = unsigned((v >> 16) & 65535);
        interactive = ((v >> 32) & 1) != 0;
        return true;
    }
};
