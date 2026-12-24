#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compare AppKit move intervals and optional rotation service handoffs.

Run panel-window or external-window with --steps. For the internal display,
supply --rotation from BALDUR_ROTATE_TRACE=1 on the same boot and during
the same test. Use --iomfb separately for a ktrace trace -f S0x3180
--ndjson capture with the R75 internal screen only. None of these streams
measure the time a pixel reached the panel.
"""

import argparse
import json
from bisect import bisect_left, bisect_right
from pathlib import Path
from statistics import mean
import sys


def fields(line):
    return dict(part.split("=", 1) for part in line.split() if "=" in part)


def samples(lines, prefix, keys, optional=""):
    result = []
    for line in lines:
        if not line.startswith(prefix):
            continue
        data = fields(line)
        row = {k: int(data[k]) for k in keys.split()}
        if optional and any(k in data for k in optional.split()):
            row.update({k: int(data[k]) for k in optional.split()})
        result.append(row)
    return result


def one(lines, prefix):
    matches = [fields(line) for line in lines if line.startswith(prefix)]
    if len(matches) != 1:
        raise ValueError(f"expected one {prefix.strip()} record")
    return matches[0]


def distribution(name, values, cadence=False, show_mean=False):
    ordered = sorted(values)
    n = len(ordered)
    if not n:
        return
    stats = " ".join(f"p{p}_ms={ordered[(p*n-1)//100]/1e6:.3f}" for p in (50, 95, 99))
    extra = ""
    if cadence:
        tail = (n + 99) // 100
        extra = f" rate={1e9/mean(ordered):.2f} low1={1e9/mean(ordered[-tail:]):.2f}"
    if show_mean:
        extra += f" mean_ms={mean(ordered)/1e6:.3f}"
    print(f"{name} n={n} {stats} max_ms={ordered[-1]/1e6:.3f}"
          f" ge48={n-bisect_left(ordered, 48_000_000)}{extra}")


def load_rotation(path):
    # Keep a single trace from a single service lifetime.
    with path.open(encoding="utf-8") as f:
        rows = samples(f, "rotate: trace ", "seq dp ok audit poll start notify done")
    times = [r["done"] for r in rows]
    if len(rows) < 2 or any(a >= b for a, b in zip(times, times[1:])):
        raise ValueError("missing or unordered rotation trace")
    return rows, times


def report(path, rotation):
    lines = path.read_text(encoding="utf-8").splitlines()
    x = samples(lines, "window-step ", "start move flush done due pump send calls",
                "peak type subtype")
    whole = one(lines, "window-loop ")
    display = one(lines, "display-delta phase=window-loop ")
    if (len(x) < 2 or len(x) != int(whole["n"]) + 1 or
            one(lines, "window focus_same=")["focus_same"] != "1" or
            one(lines, "window calls=")["valid"] != "1" or display["valid"] != "1"):
        raise ValueError("missing steps, invalid counters or foreground changed")
    typed = "peak" in x[0]
    if any(("peak" in step) != typed or not 0 <= step.get("peak", 0) <= step["send"]
           for step in x):
        raise ValueError("invalid dispatch samples")
    gaps, slow = [], []
    for a, b in zip(x, x[1:]):
        t, u = a["start"], b["start"]
        residual = u - a["done"] - a["pump"] - a["send"]
        if not (0 < t <= a["move"] <= a["flush"] <= a["done"] <= u and
                t < u and t < a["due"] and a["calls"] > 0 and
                min(a["pump"], a["send"]) >= 0 and residual >= -2):
            raise ValueError("invalid step timing")
        gaps.append(u-t)
        if u-t >= 48_000_000:
            slow.append((t, u, a))
    if len(slow) != int(whole["over48ms"]):
        raise ValueError("long interval count differs from probe")
    if rotation:
        if one(lines, "window id=")["builtin"] != "1":
            raise ValueError("rotation trace is for the internal screen only")
        rows, times = rotation
        left = bisect_left(times, x[0]["start"])
        right = bisect_right(times, x[-1]["done"])
        if left == 0 or right >= len(rows) or right-left < 2:
            raise ValueError("trace must span the move test, including both ends")
        for i in range(left, right+1):
            a, b = rows[i-1], rows[i]
            if (a["seq"] + 1 != b["seq"] or
                    not a["done"] <= b["poll"] <= b["start"] <= b["notify"] <= b["done"] or
                    b["dp"] or b["audit"] or b["ok"] != 1):
                raise ValueError("check trace for gaps, mirrored output, audits or fallback")
        segment = rows[left:right]
    print(f"{path.name} panel_swaps={display['panel_swaps']} dp_latches={display['dp_latches']}")
    distribution("app", gaps, True)
    if slow:
        def avg(key):
            return mean(a[key] for _, _, a in slow) / 1e6
        print(f"app-ge48 mean_move_ms={avg('flush')-avg('move'):.3f}"
              f" mean_flush_ms={avg('done')-avg('flush'):.3f}"
              f" mean_pump_ms={avg('pump'):.3f} mean_send_ms={avg('send'):.3f}"
              f" mean_requested_ms={mean(max(0,a['due']-a['done']) for _,_,a in slow)/1e6:.3f}")
        if typed:
            # AppKit-defined WindowMoved is type 13, subtype 4 in NSEvent.h.
            moved = [a for _, _, a in slow if (a["type"], a["subtype"]) == (13, 4)]
            print(f"app-ge48 window_moved_peak={len(moved)} other_or_none={len(slow)-len(moved)}")
    if rotation:
        pairs = list(zip(segment, segment[1:]))
        # 'done' is the return of COMPLETE_SWAP. The trace field named
        # 'returned' refers to Metal commit and is deliberately unused.
        distribution("handoff", [b["done"]-a["done"] for a, b in pairs], True)
        distribution("to-next-offer", [b["start"]-a["done"] for a, b in pairs])
        distribution("host", [r["done"]-r["start"] for r in segment])
        distribution("complete-call", [r["done"]-r["notify"] for r in segment])
        counts = [bisect_right(times, u) - bisect_right(times, t) for t, u, _ in slow]
        print(f"handoffs-per-app-ge48 zero={counts.count(0)} one={counts.count(1)}"
              f" multiple={sum(n >= 2 for n in counts)}")


# TB323FU, R75 kernel, single internal display. ktrace --ndjson uses a
# trace-relative clock. Do not join it to the uptime in AppKit steps.
def iomfb_report(path):
    submit = (0x1e1, 0x50, 0x10, 0x308, 0x1e2)
    retire = (0x1e9, 0x310, 0x1ea)
    stages = submit + retire
    required = set(stages) - {0x310}
    swaps = {}
    previous = -1
    with path.open(encoding="utf-8") as f:
        for line in f:
            if not line.strip():
                continue
            e = json.loads(line)
            k = int(e["debugid"]) - 0x31800000
            if not 0 <= k < 0x10000:
                raise ValueError("expected only S0x3180 events, check filter or trace loss")
            if k not in stages:
                continue
            t = int(e["timestampns"])
            sid, layer = (int(v) for v in e["args"][:2])
            if t < 0 or t < previous or not 0 < sid <= 0xffffffff:
                raise ValueError("invalid IOMFB time or swap ID")
            previous = t
            if ((k in (0x10, 0x1e9, 0x1ea) and layer != 1) or
                    (k == 0x310 and layer != 0)):
                raise ValueError("expected only internal layer zero")
            swap = swaps.setdefault(sid, {})
            if k in swap:
                raise ValueError("duplicate stage, check for multiple displays or ID reuse")
            swap[k] = (t, int(e["pid"]), int(e["threadid"]))
    ids = list(swaps)
    if any(b != a + 1 for a, b in zip(ids, ids[1:])):
        raise ValueError("swap ID gap or wrap, use a single short trace")
    complete = []
    for sid, row in swaps.items():
        if not required.issubset(row):
            if sid in (ids[0], ids[-1]):
                continue
            raise ValueError("incomplete interior swap")
        if any(len({row[k][1:] for k in group if k in row}) != 1
               for group in (submit, retire)):
            raise ValueError("stage thread changed within submit or retirement")
        times = {k: row[k][0] for k in stages if k in row}
        if list(times.values()) != sorted(times.values()):
            raise ValueError("unexpected IOMFB stage order")
        complete.append(times)
    if len(complete) < 2:
        raise ValueError("insufficient complete IOMFB swaps")
    print(f"{path.name} swaps={len(complete)} partial_edges={len(ids)-len(complete)}"
          f" without_310={sum(0x310 not in r for r in complete)}")
    for name, left, right in (
        ("queue-call", 0x1e1, 0x1e2),
        ("verify-map-bound", 0x50, 0x10),
        ("post-map", 0x10, 0x308),
        ("fence-to-return", 0x308, 0x1e2),
        ("return-to-retire", 0x1e2, 0x1e9),
        ("retirement", 0x1e9, 0x1ea),
        ("unmap-tail-bound", 0x310, 0x1ea),
    ):
        distribution(name, [r[right]-r[left] for r in complete if left in r], show_mean=True)
    pairs = list(zip(complete, complete[1:]))
    distribution("retire-interval", [b[0x1ea]-a[0x1ea] for a, b in pairs], True)
    gaps = [b[0x1e1]-a[0x1ea] for a, b in pairs]
    print(f"overlap={sum(v < 0 for v in gaps)}")
    distribution("retire-to-next-nonoverlap", [v for v in gaps if v >= 0], show_mean=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("windows", nargs="*", type=Path)
    parser.add_argument("--iomfb", nargs="+", type=Path,
                        help="analyze separate S0x3180 NDJSON captures on the R75 internal path")
    parser.add_argument("--rotation", type=Path)
    args = parser.parse_args()
    if args.iomfb and (args.windows or args.rotation):
        parser.error("IOMFB traces use a separate clock. Report them separately.")
    if not args.iomfb and not args.windows:
        parser.error("provide window logs or --iomfb captures")
    try:
        for path in args.iomfb or []:
            iomfb_report(path)
        trace = load_rotation(args.rotation) if args.rotation else None
        for path in args.windows:
            report(path, trace)
    except (KeyError, ValueError, TypeError, OSError) as exc:
        print(f"frame report: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
