#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host ASan+UBSan verification for R159 Bluetooth BLE HID fixes (BT-B1..B9):
  1. wuji_bt_proto.c: atomic H4 ACL/SCO/ISO header batching (1 emit per header,
     never 5x1-byte emits) even when split byte-by-byte across chunks.
  2. wuji_bt_proto.c: default 3.2 Mbaud -> 115200 -> 115200 retry schedule +
     explicit baud override fallback.
  3. wuji_bt_proto.c: IBS 0xFE suppression gating + BLE 5.x LE event mask
     widening + LE scan coex clamp.
  4. Zero-loss TX backpressure spill simulation (strict FIFO ordering under
     tight qbt_transmit_capacity backpressure).
  5. Static invariant checks for wuji_bt.cpp, BaldurDpu13.cpp, and
     build-baldur-qca-bluetooth.py (64 KiB BSS tty rings, 16 KiB ACL reserve,
     0x00/0xFF glitch absorption, BLE 5.4 subevent 0x29, display wake hook).
"""
from __future__ import annotations

import argparse
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

BT_TEST_SRC = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "wuji_bt_proto.h"

/* Minimal stub matching BaldurWirelessGlue.cpp for host-only link */
uint32_t wuji_tlmm_build_func_cfg(uint32_t old_cfg, uint32_t func, uint32_t pull, uint32_t drv_str) {
    uint32_t egpio = (old_cfg & WUJI_TLMM_EGPIO_PRESENT) ? (WUJI_TLMM_EGPIO_PRESENT | WUJI_TLMM_EGPIO_ENABLE) : 0U;
    return (pull & 3U) | ((func & 0xFU) << 2) | ((drv_str & 7U) << 6) | egpio;
}

struct emit_log {
    uint8_t  out[4096];
    size_t   out_len;
    size_t   call_lens[128];
    unsigned calls;
    /* Simulated tight ring + spill buffer */
    uint8_t  spill[2048];
    uint32_t spill_head;
    uint32_t spill_len;
    size_t   ring_cap;
    unsigned spill_events;
};

static int record_emit(void *ctx, const uint8_t *data, size_t len) {
    struct emit_log *l = (struct emit_log *)ctx;
    assert(l->calls < 128U);
    l->call_lens[l->calls++] = len;
    assert(l->out_len + len <= sizeof(l->out));
    memcpy(l->out + l->out_len, data, len);
    l->out_len += len;
    return 0;
}

static void spill_flush(struct emit_log *l) {
    while (l->spill_len > 0U && l->ring_cap > 0U) {
        size_t take = (l->spill_len < l->ring_cap) ? l->spill_len : l->ring_cap;
        assert(l->out_len + take <= sizeof(l->out));
        memcpy(l->out + l->out_len, l->spill + l->spill_head, take);
        l->out_len += take;
        l->ring_cap -= take;
        l->spill_head += (uint32_t)take;
        l->spill_len -= (uint32_t)take;
        if (l->spill_len == 0U) l->spill_head = 0U;
    }
}

static int spill_emit(void *ctx, const uint8_t *data, size_t len) {
    struct emit_log *l = (struct emit_log *)ctx;
    if (l->spill_len == 0U && len <= l->ring_cap) {
        assert(l->out_len + len <= sizeof(l->out));
        memcpy(l->out + l->out_len, data, len);
        l->out_len += len;
        l->ring_cap -= len;
        return 0;
    }
    if (l->spill_head > 0U &&
        (size_t)l->spill_head + (size_t)l->spill_len + len > sizeof(l->spill)) {
        if (l->spill_len > 0U) {
            memmove(l->spill, l->spill + l->spill_head, l->spill_len);
        }
        l->spill_head = 0U;
    }
    assert((size_t)l->spill_head + (size_t)l->spill_len + len <= sizeof(l->spill));
    memcpy(l->spill + l->spill_head + l->spill_len, data, len);
    l->spill_len += (uint32_t)len;
    l->spill_events++;
    spill_flush(l);
    return 0;
}

static void test_retry_plan(void) {
    uint32_t baud = 0, backoff = 0;
    /* Default R159 schedule: 3.2M -> 115200 -> 115200 -> fault latch */
    assert(wuji_bt_auto_retry_plan(0, 0, &baud, &backoff));
    assert(baud == 3200000U && backoff == 0U);
    assert(wuji_bt_auto_retry_plan(1, 0, &baud, &backoff));
    assert(baud == 115200U && backoff == 2000U);
    assert(wuji_bt_auto_retry_plan(2, 0, &baud, &backoff));
    assert(baud == 115200U && backoff == 5000U);
    assert(!wuji_bt_auto_retry_plan(3, 0, &baud, &backoff));
    assert(baud == 0U);

    /* Explicit 115200 override stays 115200 on all attempts */
    assert(wuji_bt_auto_retry_plan(0, 115200U, &baud, &backoff));
    assert(baud == 115200U);
    assert(wuji_bt_auto_retry_plan(1, 115200U, &baud, &backoff));
    assert(baud == 115200U);

    /* Explicit 4M steps down monotonically 4M -> 3M -> 115200 */
    assert(wuji_bt_auto_retry_plan(0, 4000000U, &baud, &backoff));
    assert(baud == 4000000U);
    assert(wuji_bt_auto_retry_plan(1, 4000000U, &baud, &backoff));
    assert(baud == 3000000U);
    assert(wuji_bt_auto_retry_plan(2, 4000000U, &baud, &backoff));
    assert(baud == 115200U);
}

static void test_atomic_acl_header_batching(void) {
    struct wuji_bt_tx_filter f;
    struct emit_log log;
    wuji_bt_tx_filter_init(&f);
    memset(&log, 0, sizeof(log));

    /* H4 ACL packet: type=0x02, handle=0x0040, len=6, payload=AA BB CC DD EE FF */
    const uint8_t acl[11] = {
        0x02, 0x40, 0x00, 0x06, 0x00,
        0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF
    };
    /* Feed byte-by-byte through the first 5 header bytes, then 6 body bytes in 1 chunk */
    for (size_t i = 0; i < 5U; ++i) {
        assert(wuji_bt_tx_filter_feed(&f, &acl[i], 1U, false, record_emit, NULL, &log) == 0);
        if (i < 4U) {
            assert(log.calls == 0U);
            assert(f.cmd_len == i + 1U);
        }
    }
    assert(log.calls == 1U);
    assert(log.call_lens[0] == 5U);
    assert(f.cmd_len == 0U);
    assert(wuji_bt_tx_filter_feed(&f, acl + 5U, 6U, false, record_emit, NULL, &log) == 0);
    assert(log.calls == 2U);
    assert(log.call_lens[1] == 6U);
    assert(log.out_len == sizeof(acl));
    assert(memcmp(log.out, acl, sizeof(acl)) == 0);
    assert(f.type == 0U && f.body == 0U);

    /* SCO (0x03) has 4-byte header (1 type + 3 hdr) */
    memset(&log, 0, sizeof(log));
    const uint8_t sco[6] = { 0x03, 0x01, 0x00, 0x02, 0x11, 0x22 };
    assert(wuji_bt_tx_filter_feed(&f, sco, sizeof(sco), false, record_emit, NULL, &log) == 0);
    assert(log.calls == 2U);
    assert(log.call_lens[0] == 4U);
    assert(log.call_lens[1] == 2U);
    assert(memcmp(log.out, sco, sizeof(sco)) == 0);

    /* Zero-length ISO (0x05) packet returns cleanly to idle after single 5-byte emit */
    memset(&log, 0, sizeof(log));
    const uint8_t iso0[5] = { 0x05, 0x02, 0x00, 0x00, 0x00 };
    assert(wuji_bt_tx_filter_feed(&f, iso0, sizeof(iso0), false, record_emit, NULL, &log) == 0);
    assert(log.calls == 1U && log.call_lens[0] == 5U && f.type == 0U);
}

static void test_zero_loss_tx_spill(void) {
    struct wuji_bt_tx_filter f;
    struct emit_log log;
    wuji_bt_tx_filter_init(&f);
    memset(&log, 0, sizeof(log));
    log.ring_cap = 3U; /* Tiny capacity forces header + body through spill buffer */

    uint8_t stream[5 + 32 + 4];
    stream[0] = 0x02; stream[1] = 0x41; stream[2] = 0x00; stream[3] = 32; stream[4] = 0;
    for (unsigned i = 0; i < 32U; ++i) stream[5U + i] = (uint8_t)(0xA0U + i);
    /* Followed immediately by HCI_Reset (0x0C03) */
    stream[37] = 0x01; stream[38] = 0x03; stream[39] = 0x0C; stream[40] = 0x00;

    assert(wuji_bt_tx_filter_feed(&f, stream, sizeof(stream), false, spill_emit, NULL, &log) == 0);
    assert(log.spill_events >= 2U);
    assert(log.spill_len > 0U);

    /* Drain 7 bytes at a time until spill is completely empty */
    while (log.spill_len > 0U) {
        log.ring_cap += 7U;
        spill_flush(&log);
    }
    assert(log.out_len == sizeof(stream));
    assert(memcmp(log.out, stream, sizeof(stream)) == 0);
}

static void test_ibs_and_le_mask(void) {
    const uint8_t sleep_ind = WUJI_BT_IBS_SLEEP_IND;
    const uint8_t wake_ind  = WUJI_BT_IBS_WAKE_IND;
    assert(wuji_bt_should_suppress_ibs_sleep(true, true, &sleep_ind, 1U));
    assert(!wuji_bt_should_suppress_ibs_sleep(false, true, &sleep_ind, 1U));
    assert(!wuji_bt_should_suppress_ibs_sleep(true, false, &sleep_ind, 1U));
    assert(!wuji_bt_should_suppress_ibs_sleep(true, true, &wake_ind, 1U));

    uint8_t cmd[11] = { 0x01, 0x20, 0x08, 0x1F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
    uint64_t orig = 0, next = 0;
    assert(wuji_bt_hci_widen_le_event_mask(cmd, sizeof(cmd), &orig, &next));
    assert(orig == 0x1FULL);
    assert((next & WUJI_BT_LE_EVENT_MASK_BLE5) == WUJI_BT_LE_EVENT_MASK_BLE5);

    /* R164 (R09): Per-handle link accounting (LE/SCO/Disconnect/Reset) & wire IBS payload guard */
    struct wuji_bt_links s = {0};
    uint8_t le[36] = { 0x3E, 34, 0x29, 0, 0x40 };
    uint8_t sco[19] = { 0x2C, 17, 0, 0x41 };
    uint8_t dc[] = { 5, 4, 0, 0x41, 0, 19 };
    uint8_t rst[] = { 14, 4, 1, 3, 12, 1 };
    uint8_t nocp[] = { 19, 5, 1, 0x40, 0, 1, 0 };
#define EVENT(e, c) do { wuji_bt_note_event(&s, (e), sizeof(e)); assert(s.count == (c)); } while (0)
    EVENT(le, 1U); EVENT(le, 1U); EVENT(sco, 2U); EVENT(dc, 1U); EVENT(dc, 1U); EVENT(nocp, 1U);
    dc[2] = 1; dc[3] = 0x40; EVENT(dc, 1U);
    dc[2] = 0; EVENT(dc, 0U);
    EVENT(le, 1U);
    EVENT(rst, 1U); rst[5] = 0; EVENT(rst, 0U);
    uint8_t v1[33] = { 62, 31, 10, 0, 0xFF, 14 };
    uint8_t legacy[21] = { 62, 19, 1, 0, 1 };
    EVENT(v1, 1U); EVENT(legacy, 2U); EVENT(rst, 0U);
    wuji_bt_note_event(&s, le, 5U); assert(s.count == 0U);
    le[4] = 0; le[5] = 15; EVENT(le, 0U);
#undef EVENT
    struct wuji_bt_tx_filter w = {0};
    uint8_t acl[26] = { 2, 64, 0, 21, 0, 17, 0, 6, 0, 4 };
    acl[25] = 0xFE;
    wuji_bt_wire_sent(&w, acl, sizeof(acl) - 1U);
    assert(w.type == 2U && w.body == 1U);
    assert(!wuji_bt_wire_hold(&w, true, 1, 60, 15));
    wuji_bt_wire_sent(&w, acl + 25, 1U);
    assert(w.type == 0U && w.body == 0U);
    assert(wuji_bt_wire_hold(&w, false, 16, 60, 15) && wuji_bt_wire_hold(&w, false, 61, 60, 75));
    assert(!wuji_bt_wire_hold(&w, false, 75, 60, 75));
    struct emit_log log = {0};
    uint8_t host[] = { 1, 0x35, 12, 5, 1, 64, 0, 1, 0 };
    assert(wuji_bt_tx_filter_feed(&w, acl, sizeof(acl), false, record_emit, NULL, &log) == 0);
    assert(wuji_bt_tx_filter_feed(&w, host, sizeof(host), false, record_emit, NULL, &log) == 0);
    assert(log.out_len == sizeof(acl) + sizeof(host) &&
           memcmp(log.out, acl, sizeof(acl)) == 0 &&
           memcmp(log.out + sizeof(acl), host, sizeof(host)) == 0);
}

int main(void) {
    test_retry_plan();
    test_atomic_acl_header_batching();
    test_zero_loss_tx_spill();
    test_ibs_and_le_mask();
    puts("check-baldur-bt: all Bluetooth protocol & spill tests PASS");
    return 0;
}
"""


def check_static_invariants() -> None:
    bt_cpp = (ROOT / "package/BaldurWireless/wuji_bt.cpp").read_text(encoding="utf-8")
    for needle in (
        "txSpill[2048]",
        "flushTxSpill(",
        "wuji_bt_note_event(&st->links",
        "wuji_bt_display_power_notify",
        "st->btCoexClamp",
        "tb-bt-baud",
        "(st->service && screenOn)",
    ):
        if needle not in bt_cpp:
            raise SystemExit(f"FAIL: missing {needle!r} in wuji_bt.cpp")
    if "st->coldHoldUntil = 0ULL;\n\t\t}" in bt_cpp:
        raise SystemExit("FAIL: traceScanCb still prematurely clears coldHoldUntil")

    dpu_cpp = (ROOT / "package/BaldurDpuDisplay/BaldurDpu13.cpp").read_text(encoding="utf-8")
    if "wuji_bt_display_power_notify(off)" not in dpu_cpp:
        raise SystemExit("FAIL: BaldurDpu13.cpp missing wuji_bt_display_power_notify(off) call")

    qbt_py = (ROOT / "scripts/build-baldur-qca-bluetooth.py").read_text(encoding="utf-8")
    for needle in (
        "baldur-brahma-glitch",
        "BT_TTY_FIFO 65536u",
        "BT_TTY_RX_RESERVE 16384u",
        "bt_tty_rx[BT_TTY_FIFO]",
    ):
        if needle not in qbt_py:
            raise SystemExit(f"FAIL: missing {needle!r} in build-baldur-qca-bluetooth.py")
    print("check-baldur-bt: static source invariants PASS")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default="clang")
    parser.add_argument("--no-sanitizers", action="store_true")
    args = parser.parse_args()

    check_static_invariants()

    with tempfile.TemporaryDirectory(prefix="baldur-bt-check-") as td:
        td_path = Path(td)
        test_c = td_path / "bt_test.c"
        test_bin = td_path / "bt_test"
        test_c.write_text(BT_TEST_SRC, encoding="utf-8")

        cmd = [
            args.cc, "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            "-I", str(ROOT / "package/BaldurWireless"),
            str(test_c),
            str(ROOT / "package/BaldurWireless/wuji_bt_proto.c"),
            "-o", str(test_bin),
        ]
        if not args.no_sanitizers:
            cmd.insert(2, "-fsanitize=address,undefined")
            cmd.insert(3, "-fno-omit-frame-pointer")
        subprocess.run(cmd, check=True)
        subprocess.run([str(test_bin)], check=True)


if __name__ == "__main__":
    main()
