#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compare AppKit move intervals and optional rotation service handoffs.

Run panel-window or external-window with --steps. Add --event-cpu for
thread times, or --latch-timing for external confirmation intervals only.
Use --latch-load for the prior governor decision and panel retirement context.
For the internal display, supply --rotation from BALDUR_ROTATE_TRACE=1
on the same boot and during the same test. Add BALDUR_ROTATE_CARD=1 for R84 default panel-window
edge samples. Use --iomfb separately for a ktrace trace -f S0x3180
--ndjson capture with the R75 internal screen only. --match-iomfb pairs
one R83 window log with a shorter capture inside its measured interval
on the same boot, using continuous ticks in the callback. With --match-iomfb,
--ws-profile accepts a R94 CPU sample from the same boot and test. Use it
alone to summarize R101 packet counts, including the capture subset of the
main and background calls. Only the first-level packets are decoded. No stream can
measure the time a pixel reached the panel.
"""

import argparse
import json
import re
from bisect import bisect_left, bisect_right
from pathlib import Path
from statistics import mean
import sys


def fields(line):
    return dict(part.split("=", 1) for part in line.split() if "=" in part)


def samples(lines, prefix, keys, *optional):
    result = []
    for line in lines:
        if not line.startswith(prefix):
            continue
        data = fields(line)
        row = {k: int(data[k]) for k in keys.split()}
        for group in optional:
            if any(k in data for k in group.split()):
                row.update({k: int(data[k]) for k in group.split()})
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
        return None
    stats = " ".join(f"p{p}_ms={ordered[(p*n-1)//100]/1e6:.3f}" for p in (50, 95, 99))
    extra = ""
    if cadence:
        tail = (n + 99) // 100
        extra = f" rate={1e9/mean(ordered):.2f} low1={1e9/mean(ordered[-tail:]):.2f}"
    if show_mean:
        extra += f" mean_ms={mean(ordered)/1e6:.3f}"
    print(f"{name} n={n} {stats} max_ms={ordered[-1]/1e6:.3f}"
          f" ge48={n-bisect_left(ordered, 48_000_000)}{extra}")
    return {
        "n": n,
        "p50_ms": ordered[(50*n-1)//100] / 1e6,
        "p95_ms": ordered[(95*n-1)//100] / 1e6,
        "p99_ms": ordered[(99*n-1)//100] / 1e6,
        "max_ms": ordered[-1] / 1e6,
        "mean_ms": mean(ordered) / 1e6,
        "ge48": n - bisect_left(ordered, 48_000_000),
    }


BUDGET_120HZ_NS = 8_333_333
BUDGET_60HZ_NS = 16_666_667


def parse_int_auto(text):
    return int(str(text), 0)


def parse_ext_waits(rest):
    row = {}
    section = "gpu"
    for part in rest.split():
        if "=" not in part:
            continue
        k, v = part.split("=", 1)
        if k == "slot_frames":
            section = "slot"
        if k in ("total_us", "max_us"):
            row[f"{section}_{k}"] = v
        elif k == "gpu_us":
            row["gpu_total_us"] = v
        elif k == "gpu_max":
            row["gpu_max_us"] = v
        elif k == "slot_us":
            row["slot_total_us"] = v
        elif k == "slot_max":
            row["slot_max_us"] = v
        else:
            row[k] = v
    return row


def emit_stage_budget(prefix, metric, scope, values_ns, peak_ns=None, extra=""):
    ordered = sorted(values_ns)
    n = len(ordered)
    if not n:
        return None
    p50 = ordered[(50*n-1)//100] / 1e6
    p95 = ordered[(95*n-1)//100] / 1e6
    p99 = ordered[(99*n-1)//100] / 1e6
    hi = (ordered[-1] if peak_ns is None else max(ordered[-1], peak_ns)) / 1e6
    avg = mean(ordered) / 1e6
    m120 = n - bisect_right(ordered, BUDGET_120HZ_NS)
    m60 = n - bisect_right(ordered, BUDGET_60HZ_NS)
    print(f"{prefix} metric={metric} scope={scope} n={n}"
          f" p50_ms={p50:.3f} p95_ms={p95:.3f} p99_ms={p99:.3f}"
          f" max_ms={hi:.3f} mean_ms={avg:.3f}"
          f" miss_8.33ms={m120} miss_16.67ms={m60}{extra}")
    return {"n": n, "p50_ms": p50, "p95_ms": p95, "p99_ms": p99,
            "max_ms": hi, "mean_ms": avg, "miss_8_33ms": m120, "miss_16_67ms": m60}


def robust_summary(values):
    ordered = sorted(float(v) for v in values)
    n = len(ordered)
    if not n:
        raise ValueError("empty metric series")
    def mid(seq):
        m = len(seq)
        return 0.5 * (seq[(m - 1) // 2] + seq[m // 2])
    med = mid(ordered)
    if n == 1:
        q1 = q3 = med
    else:
        half = n // 2
        q1 = mid(ordered[:half])
        q3 = mid(ordered[n - half:])
    p95 = ordered[(95 * n - 1) // 100]
    return {"n": n, "median": med, "q1": q1, "q3": q3, "iqr": q3 - q1, "p95": p95}


def load_rotation(path):
    # Keep a single trace from a single service lifetime.
    with path.open(encoding="utf-8") as f:
        rows = []
        tracking = False
        for line in f:
            if line.startswith("rotate: trace "):
                rows.extend(samples((line,), "rotate: trace ",
                                    "seq dp ok audit poll start notify done", "ready"))
            elif line.startswith("rotate: card "):
                card = fields(line)
                if (not rows or "sampled" in rows[-1] or int(card["seq"]) != rows[-1]["seq"]):
                    raise ValueError("card sequence mismatch")
                rows[-1].update({k: int(card[k]) for k in ("sampled", "x", "bottom")})
                tracking = True
    if tracking and any("sampled" not in r or "ready" not in r for r in rows):
        raise ValueError("incomplete card trace")
    times = [r["done"] for r in rows]
    if len(rows) < 2 or any(a >= b for a, b in zip(times, times[1:])):
        raise ValueError("missing or unordered rotation trace")
    return rows, times


def window_load(lines, display):
    if not any(line.startswith("window-gpu ") for line in lines):
        return
    data = one(lines, "window-gpu ")
    if data["valid"] != "1":
        return
    start, stop = map(int, data["edge_us"].split("/"))
    dt, busy, clip = (int(data[key]) for key in ("elapsed_us", "busy_us", "gpu_clip_us"))
    skew = dt - int(display["elapsed_us"]) - start + stop
    if not (dt > 0 and 0 <= busy <= dt and 0 <= clip <= dt+1 and
            0 <= start <= 50000 and 0 <= stop <= 50000 and abs(skew) <= 50000):
        raise ValueError("inconsistent GPU and display samples")
    # Global counters. Neither busy per swap nor tier residency is the
    # duration of an individual frame, and these times can overlap.

    def share(us):
        if not 0 <= us <= dt+1:
            raise ValueError("invalid residency counter")
        return f"{100*min(us, dt)/dt:.2f}"

    parts = [f"busy_pct={share(busy)}", f"demand_over_cap_pct={share(clip)}"]
    for domain in ("cpu", "gpu"):
        key = domain + "_limit_us"
        if key in data:
            parts.append(f"{domain}_tier_pct={share(int(data[key]))}")
    swaps = int(display["panel_swaps"])
    if swaps > 0 and not int(display["dp_latches"]) and one(lines, "window id=")["builtin"] == "1":
        parts.append(f"global_busy_ms_per_swap={busy/swaps/1000:.3f}")
    print("window-load", *parts, f"edge_us={start}/{stop}")


def window_dvfs(lines, display):
    if not any(line.startswith("window-dvfs ") for line in lines):
        return
    row = one(lines, "window-dvfs ")
    parts = []
    if row["gpu_elapsed_us"] != "--":
        dt = int(row["gpu_elapsed_us"])
        gpu = one(lines, "window-gpu ")
        if dt <= 0 or gpu["valid"] != "1" or dt != int(gpu["elapsed_us"]):
            raise ValueError("mismatched GPU vote interval")
        if row["gpu_vote_us"] != "--":
            votes = [tuple(map(int, item.split(":"))) for item in row["gpu_vote_us"].split(",")]
            if (votes[0][0] != 0 or any(t < 0 for _, t in votes) or
                    any(x[0] >= y[0] for x, y in zip(votes, votes[1:])) or
                    abs(sum(t for _, t in votes) - dt) > len(votes)):
                raise ValueError("invalid GPU vote distribution")
            # Zero denotes no confirmed vote. Do not average it as a clock.
            known = sum(t for mhz, t in votes if mhz)
            if known:
                parts.append(f"gpu_vote_mean_mhz={sum(mhz*t for mhz, t in votes)/known:.2f}")
            parts.append(f"gpu_vote_coverage_pct={100*min(known, dt)/dt:.2f}")
            parts.append("gpu_vote_pct=" + ",".join(
                f"{mhz}:{100*min(t, dt)/dt:.2f}" for mhz, t in votes if t))
        if row["extra_bw_us"] != "--":
            extra = int(row["extra_bw_us"])
            if not 0 <= extra <= dt + 1:
                raise ValueError("invalid extra bandwidth interval")
            parts.append(f"extra_bw_pct={100*min(extra, dt)/dt:.2f}")
    if row["cpu_elapsed_us"] != "--":
        dt = int(row["cpu_elapsed_us"])
        start, stop = map(int, row["cpu_edge_us"].split("/"))
        if (dt <= 0 or not 0 <= start <= 50000 or not 0 <= stop <= 50000 or
                abs(dt - int(display["elapsed_us"]) - start + stop) > 1):
            raise ValueError("mismatched CPU read interval")
        times, means = (row[k].split("/") for k in ("cpu_read_us", "cpu_mean_mhz"))
        if len(times) != 2 or len(means) != 2:
            raise ValueError("expected two CPU clusters")
        tracking = ("cpu_cmp_us", "cpu_target_mhz", "cpu_below_us")
        pairs = [row.get(k, "--/--").split("/") for k in tracking]
        if any(len(pair) != 2 for pair in pairs):
            raise ValueError("expected two CPU vote intervals")
        for d, (cluster, time, mhz) in enumerate(zip(("6c", "2p"), times, means)):
            compared, target, below = (pair[d] for pair in pairs)
            have_compare = (compared, target, below) != ("--", "--", "--")
            if time == mhz == "--":
                if have_compare:
                    raise ValueError("CPU vote interval without a readback")
                continue
            us = int(time)
            if not 0 <= us <= dt + 1 or (not us and mhz != "--"):
                raise ValueError("invalid CPU read coverage")
            if us:
                avg = float(mhz)
                if not 0 < avg < float("inf"):
                    raise ValueError("invalid CPU read average")
                parts.append(f"cpu_{cluster}_mean_mhz={avg:.2f}")
            parts.append(f"cpu_{cluster}_coverage_pct={100*min(us, dt)/dt:.2f}")
            if have_compare:
                known, requested, low = int(compared), float(target), int(below)
                if not (0 < known <= us and 0 < requested < float("inf") and 0 <= low <= known):
                    raise ValueError("inconsistent CPU vote interval")
                parts.extend((f"cpu_{cluster}_target_mhz={requested:.2f}",
                              f"cpu_{cluster}_compared_us={known}",
                              f"cpu_{cluster}_below_target_pct={100*low/known:.2f}"))
    if parts:
        print("window-residency", *parts)


def card_report(lines, steps, segment, slow):
    screen = one(lines, "window id=")
    scene = one(lines, "window producer_hz=")
    if (screen["pixels"] != "3040x1904" or float(screen["scale"]) != 2 or
            scene["region"] != "0,45,1520,828" or scene["cover"] != "0,0,0,0" or
            scene["backdrop"] != "0" or "card_x" not in steps[0]):
        raise ValueError("card tracking requires the R84 default panel-window layout")

    # Accept only positions requested by this test in the last 100 ms.
    # A match proves neither unique frame identity nor physical scanout.
    starts = [step["move"] for step in steps]
    positions = [(step["card_x"]*2, step["card_bottom"]*2) for step in steps]
    # Preheat destinations are not in the step log. Exclude the first
    # matching horizon so a pending warm-up frame cannot spoil every run.
    first = bisect_left([row["sampled"] for row in segment], starts[0]+100_000_000)
    if len(segment)-first < 2:
        raise ValueError("not enough card samples after warm-up")
    observations, costs = [], []
    for row in segment[first:]:
        sample = row["sampled"]
        if not row["start"] <= row["ready"] <= sample <= row["notify"]:
            raise ValueError("card sampled outside the completed rotation")
        costs.append(sample-row["ready"])
        a = bisect_left(starts, sample-100_000_000)
        b = bisect_right(starts, sample)
        pos = (row["x"], row["bottom"])
        valid = (28 <= pos[0] <= 1340 and 1024 <= pos[1] <= 1746 and pos in positions[a:b])
        observations.append((sample, pos if valid else None))

    # Adjacent pairs only. Never bridge a missed or uncertain observation.
    changes, repeats, unknown = [], [], []
    for (t, x), (u, y) in zip(observations, observations[1:]):
        if t >= u:
            raise ValueError("unordered output observations")
        if x is None or y is None:
            unknown.append(u)
        elif x == y:
            repeats.append(u)
        else:
            changes.append(u)
    print(f"rotated-card samples={len(observations)} warmup={first} unmatched={sum(p is None for _, p in observations)}"
          f" changed={len(changes)} repeated={len(repeats)} unknown_pairs={len(unknown)}")
    distribution("ready-to-card", costs)
    card_fps = None
    if not unknown:
        duration = observations[-1][0]-observations[0][0]
        card_fps = 1e9*len(changes)/duration
        print(f"card-changes-per-s={1e9*len(changes)/duration:.2f}")
        distribution("card-change-interval", [b-a for a, b in zip(changes, changes[1:])])
    # Count a pair only if both samples lie inside the long interval.
    times = [t for t, _ in observations]
    covered = same = uncertain = 0
    for t, u, _ in slow:
        left = bisect_left(times, t)
        if left+1 >= len(times) or times[left+1] > u:
            continue
        lo = times[left]
        if bisect_right(unknown, u) > bisect_right(unknown, lo):
            uncertain += 1
            continue
        covered += 1
        same += bisect_right(changes, u) == bisect_right(changes, lo)
    print(f"card-app-ge48 total={len(slow)} covered={covered} uncertain={uncertain}"
          f" unchanged={same} changed={covered-same}")
    return {"samples": len(observations), "changed": len(changes),
            "repeated": len(repeats), "unknown_pairs": len(unknown), "fps": card_fps}


def window_pool(lines):
    if not any(s.startswith("window-pool ") for s in lines):
        return
    d = one(lines, "window-pool ")
    if d["valid"] == "0":
        print("pool unavailable")
        return
    if d["valid"] != "1" or d["carved"] not in ("0", "1") or int(d["pool_bytes"]) <= 0:
        raise ValueError("invalid pool counters")
    failed, cancelled = int(d["failed"]), int(d["cancelled"])
    if min(failed, cancelled) < 0:
        raise ValueError("negative pool failures")
    print(f"pool carved={d['carved']} failed={failed} cancelled={cancelled}")
    for i, name in enumerate(("lt256KiB", "256KiB", "1MiB", "4MiB+")):
        n, size, zero, wait, overlap = (int(d[f"{k}{i}"]) for k in
                                        ("n", "bytes", "zero_ns", "relock_ns", "overlap"))
        if (min(n, size, zero, wait, overlap) < 0 or overlap > n or
                (not n and (size or zero or wait)) or (n and not size) or
                ((not i or d["carved"] == "1") and (overlap or wait))):
            raise ValueError(f"inconsistent pool bucket {i}")
        print(f"pool-{name} n={n} MiB={size/1048576:.3f} zero_ms={zero/1e6:.3f}"
              f" relock_ms={wait/1e6:.3f} overlap={overlap}")


def delivery_parts(series, n, copy, notify):
    """Validate the active copy-to-validation gaps in one R145 batch."""
    if n not in series["pace"] or n not in series["delivery"]:
        raise ValueError(f"missing pace or delivery for batch {n}")
    pace_at, pace = series["pace"][n]
    mark, row = series["delivery"][n]
    if not copy <= pace_at <= mark <= notify:
        raise ValueError(f"out-of-order delivery markers for batch {n}")
    count, avg = int(pace["gap_n"]), int(pace["gap_avg"])
    values = tuple(int(row[k]) for k in
                   ("paired", "missing", "early", "before_us", "parent_us", "after_us",
                    "parent_max", "after_max"))
    paired, missing, early, before, parent, after, pmax, amax = values
    measured = before + parent + after
    # gap_avg is rounded down, not an exact total. Each missing sample
    # contributed between zero and 100 ms to the original active gap sum.
    if (min(values) < 0 or count != paired+missing or count > 120 or early > paired or
            not 0 <= avg <= 100000 or (not count and avg) or
            measured > 100000*paired or measured > count*avg+max(0, count-1) or
            measured + 100000*missing < count*avg or
            pmax > 100000 or amax > 100000 or not pmax <= parent <= pmax*paired or
            not amax <= after <= amax*(paired-early)):
        raise ValueError(f"inconsistent delivery accounting for batch {n}")
    return values


def delivery_report(parts):
    if not parts:
        print("dp-delivery complete_batches=0")
        return
    paired, missing, early, before, parent, after, pmax, amax = zip(*parts)
    n = sum(paired)
    print(f"dp-delivery complete_batches={len(parts)} paired={n} missing={sum(missing)}"
          f" early={sum(early)}")
    if n:
        print(f"dp-paired before_mean_us={sum(before)/n:.2f} parent_mean_us={sum(parent)/n:.2f}"
              f" after_mean_us={sum(after)/n:.2f} parent_max_us={max(pmax)} after_max_us={max(amax)}")


def dp_clock_report(path, begin, bounds):
    """Correlate timestamped batch markers in one unchanged 4K or other DP stream."""
    if len(bounds) < 2:
        raise ValueError("DP clock comparison needs two or more confirmed flips")
    # A reset of the DP route restarts cadence, but not the global counter.
    # Learn the offset from observed confirmations. Never match by ID alone.
    series = {k: {} for k in ("cadence", "batch", "notify", "pace", "delivery", "waits")}
    pattern = re.compile(r"^\[\s*(\d+)\.(\d{6})\]: BALDUR-(?:DP|EXTDISP): "
                         r"(cadence|batch|notify|pace|delivery|waits)=(\d+) (.*)$")
    for line in path.read_text(encoding="utf-8").splitlines():
        m = pattern.match(line)
        if not m:
            continue
        sec, us, kind, seq, rest = m.groups()
        stamp = (int(sec)*1_000_000+int(us))*1000
        if not bounds[0][0] <= stamp <= bounds[-1][1]:
            continue
        n = int(seq)
        if not n or n % 120 or n in series[kind]:
            raise ValueError("invalid or repeated DP batch ID")
        series[kind][n] = (stamp, parse_ext_waits(rest) if kind == "waits" else fields(rest))
    starts = [lo for lo, _ in bounds]
    results, parts, stage_rows, offset, prev = [], [], [], None, None
    for n, (stamp, _) in series["cadence"].items():
        i = bisect_right(starts, stamp)-1
        if (i < 0 or stamp > bounds[i][1] or (i and stamp <= bounds[i-1][1])):
            raise ValueError("ambiguous or missing DP clock anchor")
        delta = begin+1+i-n
        if delta < 0 or (prev is not None and (delta != offset or n != prev+120)):
            raise ValueError("DP clock discontinuity or stream reset")
        prev, offset = n, delta
        # DPU cadence includes initial slot 0 at route setup. The first
        # desktop submission requests the next slot. Verify that ordering
        # before reporting the observed delay to the following confirmation.
        if i+1 == len(bounds):
            continue
        if n not in series["batch"] or n not in series["notify"]:
            raise ValueError("incomplete DP batch markers")
        copy, batch = series["batch"][n]
        notify, signal = series["notify"][n]
        lo, hi = bounds[i+1]
        if (int(batch["drops"]) or int(signal["failed"]) or int(signal["released"]) != 120
                or not stamp <= copy <= notify <= lo):
            raise ValueError("unconfirmed DP submission order or release")
        if series["delivery"]:
            values = delivery_parts(series, n, copy, notify)
            # A lost leading cadence line can put the first usable anchor
            # 120+ flips into the run. Require the preceding matched marker,
            # not just enough elapsed flips to fit a batch.
            if results and i >= 120:
                parts.append(values)
                _, pace = series["pace"][n]
                waits = series["waits"].get(n, (None, None))[1]
                paired, _, early, _, _, after_us, _, after_max = values
                after_denom = max(1, paired - early)
                stage_rows.append({
                    "head_ns": int(batch["head"]) * 1000,
                    "head_max_ns": int(pace["head_max"]) * 1000,
                    "over": int(pace["over"]),
                    "after_ns": round(after_us * 1000 / after_denom) if paired > early else 0,
                    "after_max_ns": after_max * 1000,
                    "queue_ns": int(pace["queue_avg"]) * 1000,
                    "queue_max_ns": int(pace["queue_max"]) * 1000,
                    "gpu_ns": round(int(waits["gpu_total_us"]) * 1000 / 120) if waits else None,
                    "gpu_max_ns": int(waits["gpu_max_us"]) * 1000 if waits else None,
                })
        results.append((n, copy-stamp, notify-copy, lo-copy, hi-copy))
    if len(results) < 2:
        raise ValueError("need at least two matched DP batches from the same boot and stream")
    print(f"dp-clock batches={len(results)} cadence_offset={offset}")
    if series["delivery"]:
        delivery_report(parts)
    else:
        print("dp-delivery unavailable")
    for n, earlier, release, lo, hi in results:
        print(f"dp-marker batch={n} after_cadence_us={earlier//1000}"
              f" to_notify_us={release//1000} to_next_confirm_ms={lo/1e6:.3f}..{hi/1e6:.3f}")
    dp_stages = {}
    if stage_rows:
        over_total = sum(r["over"] for r in stage_rows)
        dp_stages["head_ms"] = emit_stage_budget(
            "dp-stage-budget", "head_ms", "batch", [r["head_ns"] for r in stage_rows],
            max(r["head_max_ns"] for r in stage_rows), f" frame_over_budget={over_total}")
        dp_stages["after_ms"] = emit_stage_budget(
            "dp-stage-budget", "after_ms", "batch", [r["after_ns"] for r in stage_rows],
            max(r["after_max_ns"] for r in stage_rows))
        dp_stages["queue_wait_ms"] = emit_stage_budget(
            "dp-stage-budget", "queue_wait_ms", "batch", [r["queue_ns"] for r in stage_rows],
            max(r["queue_max_ns"] for r in stage_rows))
        if all(r["gpu_ns"] is not None for r in stage_rows):
            dp_stages["gpu_ms"] = emit_stage_budget(
                "dp-stage-budget", "gpu_ms", "batch", [r["gpu_ns"] for r in stage_rows],
                max(r["gpu_max_ns"] for r in stage_rows))
    return dp_stages


def latch_load_report(lines, edges, begin, end, bounds, failed):
    """Stratify the following gap using only the last poll that saw the old count."""
    first = int(one(lines, "latch-load ")["first_read_end"])
    mode = one(lines, "window id=")
    hz = float(mode["hz"])
    if first <= 0 or mode.get("source") != "active-mode" or not 0 < hz <= 1000:
        raise ValueError("load comparison requires a timed active mode")
    period = 1e9 / hz
    labels = [None] * len(bounds)
    prior = None
    for edge in edges:
        read, stamp, demand, cap, panel, changed = (
            edge[k] for k in ("read_end", "stamp_us", "demand", "cap", "panel", "changed"))
        if (not first <= read or not edge["lo"] <= read <= edge["hi"] or
                not 0 < stamp*1000 <= read or min(demand, cap, panel) < 0 or
                (changed and not first < changed <= read)):
            raise ValueError("invalid load snapshot")
        if prior and (read <= prior["read_end"] or stamp < prior["stamp_us"] or
                      panel < prior["panel"] or
                      (panel == prior["panel"] and changed != prior["changed"]) or
                      (panel > prior["panel"] and changed <= prior["read_end"])):
            raise ValueError("inconsistent load history")
        prior = edge
        if edge["after"] != edge["before"]+1 or not begin < edge["after"] <= end:
            continue
        # Use the latest possible edge for the conservative age test. This
        # describes a published decision, not a measured hardware frequency.
        if not cap or not demand:
            gpu = "unknown"
        elif edge["hi"] - stamp*1000 > period:
            gpu = "stale"
        else:
            gpu = "above" if demand > cap else "within"
        # This clock belongs to the observation of a primary retirement,
        # not to a physical scanout. Avoid inferring activity from a new read.
        if changed and read - changed <= period:
            state = "recent"
        elif read - first >= period:
            state = "quiet"
        else:
            state = "unknown"
        labels[edge["after"]-begin-1] = gpu, state
    if failed:
        print("latch-load-gaps unavailable=read-failure")
        return
    groups = {}
    for i, (start, stop) in enumerate(zip(labels, labels[1:])):
        if start is None or stop is None:
            continue
        lo, hi = bounds[i]
        next_lo, next_hi = bounds[i+1]
        counts = groups.setdefault(start, [0, 0, 0, 0, 0])
        counts[0] += 1
        for j, threshold in ((1, 1.5*period), (3, 2.5*period)):
            counts[j] += next_lo - hi >= threshold
            counts[j+1] += next_hi - lo >= threshold
    n = sum(v[0] for v in groups.values())
    print(f"latch-load-gaps n={n} excluded={max(0, len(bounds)-1)-n}")
    for (gpu, panel), (count, a, b, c, d) in sorted(groups.items()):
        print(f"latch-load-group gpu={gpu} panel={panel} n={count} ge1.5={a}..{b} ge2.5={c}..{d}")


def latch_report(lines, begin, end, steps=None, clock_log=None):
    """Bound adjacent counter publications. A jump shares one observation window."""
    info = one(lines, "latch-trace ")
    first, last, reads, failed, widest, count = [
        int(info[k]) for k in ("first", "last", "reads", "failed", "widest_ns", "edges")]
    load = any(line.startswith("latch-load ") for line in lines)
    edges = samples(lines, "latch-edge ", "before after lo hi",
                    "read_end stamp_us demand cap panel changed")
    if any(("read_end" in edge) != load for edge in edges):
        raise ValueError("incomplete latch load samples")
    if (one(lines, "window id=")["builtin"] != "0" or
            not 0 <= first <= begin <= end <= last or not 0 <= count < reads or
            end-begin > 121_000 or  # --steps is limited to 120 s at up to 1000 Hz
            failed < 0 or widest < 0 or count != len(edges)):
        raise ValueError("missing or invalid latch coverage")
    # A backwards clock/count, missing edge, or a reset must not turn into
    # a large interval. The two reads for consecutive edges may overlap.
    prev = first
    left = right = jumps = 0
    bounds = []
    for edge in edges:
        a, b, lo, hi = [edge[k] for k in ("before", "after", "lo", "hi")]
        if (a != prev or b <= a or not 0 < lo <= hi or hi-lo > widest or
                lo < left or hi < right):
            raise ValueError("invalid latch observation")
        prev, left, right = b, lo, hi
        n = min(end, b) - max(begin, a)
        if n > 0:
            if b-a > 1:
                jumps += 1
            bounds.extend([(lo, hi)] * n)
    if prev != last or len(bounds) != end-begin:
        raise ValueError("incomplete latch series")
    widths = [hi-lo for lo, hi in bounds]
    print(f"latch-observed n={len(bounds)} reads={reads} failed={failed} jumps={jumps}"
          f" widest_read_ms={widest/1e6:.3f} widest_edge_ms={max(widths, default=0)/1e6:.3f}")
    if load:
        latch_load_report(lines, edges, begin, end, bounds, failed)
    dp_stages = {}
    if clock_log:
        dp_stages = dp_clock_report(clock_log, begin, bounds)
    if len(bounds) < 2:
        return {"n": len(bounds), "failed": failed, "jumps": jumps, "dp_stages": dp_stages}
    lower, upper = [], []
    for (lo, hi), (next_lo, next_hi) in zip(bounds, bounds[1:]):
        lower.append(max(0, next_lo-hi))
        upper.append(next_hi-lo)
    # The move and confirmation probes share CLOCK_UPTIME_RAW. Count only
    # complete move-to-flush calls inside the guaranteed part of each gap.
    # A completed AppKit call alone says nothing about composited content.
    mode = one(lines, "window id=")
    if steps and mode.get("source") == "active-mode":
        hz = float(mode["hz"])
        if not 0 < hz <= 1000:
            raise ValueError("invalid display refresh rate")
        starts = [a["move"] for a in steps]
        ends = [a["done"] for a in steps]
        if "peak_begin" in steps[0]:
            # Only the longest dispatch per complete step is retained.
            # A single event can straddle two gaps, so count gaps, not events.
            # Use the same nominal display mode as the gap threshold.
            slow = [a for a in steps if (a["type"], a["subtype"]) == (13, 4)
                    and a["peak"] >= 0.5e9/hz]
            begins = [a["peak_begin"] for a in slow]
            finishes = [a["peak_end"] for a in slow]

            def overlaps(left, right):
                return bisect_left(begins, right) > bisect_right(finishes, left)

        for periods in (1.5, 2.5):
            threshold = periods*1e9/hz
            inside = [bisect_right(ends, bounds[i+1][0]) - bisect_left(starts, bounds[i][1])
                      for i, gap in enumerate(lower) if gap >= threshold]
            possible = sum(v >= threshold for v in upper)
            print(f"latch-late periods={periods} gaps={len(inside)}..{possible}"
                  f" move_ge1={sum(v >= 1 for v in inside)} move_ge2={sum(v >= 2 for v in inside)}")
            if "peak_begin" in steps[0]:
                definite = possible_overlap = 0
                for i, gap in enumerate(lower):
                    if gap < threshold:
                        continue
                    lo, hi = bounds[i]
                    next_lo, next_hi = bounds[i+1]
                    definite += overlaps(hi, next_lo)
                    possible_overlap += overlaps(lo, next_hi)
                print(f"latch-dispatch periods={periods} confirmed_gaps={len(inside)}"
                      f" moved_peaks_ge_half_period={len(slow)}"
                      f" overlapping_gaps={definite}..{possible_overlap}")
    lower.sort()
    upper.sort()
    n = len(lower)
    tail = (n+99)//100
    # No point estimates. Inversion reverses the inequalities for low 1%.
    def rate(values):
        total = sum(values[-tail:])
        return f"{tail*1e9/total:.2f}" if total else "unbounded"
    def interval(i):
        return f"{lower[i]/1e6:.3f}..{upper[i]/1e6:.3f}"
    stats = " ".join(f"p{p}_ms={interval((p*n-1)//100)}" for p in (50, 95, 99))
    print(f"latch-gaps n={n} {stats} max_ms={interval(-1)}"
          f" low1={rate(upper)}..{rate(lower)}"
          f" ge48={n-bisect_left(lower,48_000_000)}..{n-bisect_left(upper,48_000_000)}")
    return {
        "n": len(bounds), "failed": failed, "jumps": jumps,
        "gap_p50_lo_ms": lower[(50*n-1)//100] / 1e6, "gap_p50_hi_ms": upper[(50*n-1)//100] / 1e6,
        "gap_p95_lo_ms": lower[(95*n-1)//100] / 1e6, "gap_p95_hi_ms": upper[(95*n-1)//100] / 1e6,
        "dp_stages": dp_stages,
    }


def event_cpu_report(name, rows):
    # One event per gap at most. A shorter event with higher CPU never
    # replaces the event selected by the probe on elapsed time.
    events = [a for a in rows if a["type"] >= 0]
    valid = [a for a in events if 0 <= a["peak_cpu_ns"] <= a["peak"]]
    missing = sum(a["peak_cpu_ns"] < 0 for a in events)
    print(f"{name} events={len(events)} paired={len(valid)} unavailable={missing}"
          f" cpu_gt_elapsed={len(events)-missing-len(valid)}")
    distribution(name + "-elapsed", [a["peak"] for a in valid], show_mean=True)
    distribution(name + "-thread", [a["peak_cpu_ns"] for a in valid], show_mean=True)
    # Includes time off CPU, e.g. descheduling. This does not identify a fence wait.
    distribution(name + "-elapsed-minus-thread",
                 [a["peak"] - a["peak_cpu_ns"] for a in valid], show_mean=True)


def parse_frame_stages(lines):
    specs = (
        ("head_ms", (("head_ns", 1), ("head_us", 1000), ("head_ms", 1_000_000))),
        ("after_ms", (("after_ns", 1), ("after_us", 1000), ("after_ms", 1_000_000))),
        ("queue_wait_ms", (("queue_wait_ns", 1), ("queue_wait_us", 1000),
                           ("queue_us", 1000), ("queue_wait_ms", 1_000_000))),
        ("gpu_ms", (("gpu_ns", 1), ("gpu_us", 1000), ("gpu_ms", 1_000_000))),
    )
    out = {name: [] for name, _ in specs}
    surfaces = []
    pat = re.compile(r"^(?:\[\s*\d+\.\d{6}\]:\s*BALDUR-(?:EXTDISP|GOP):\s*)?"
                     r"(?:frame-stage|ext-frame)\s+(.*)$")
    for line in lines:
        m = pat.match(line)
        if not m:
            continue
        row = fields(m.group(1))
        for name, keys in specs:
            for key, scale in keys:
                if key in row:
                    val = round(float(row[key]) * scale)
                    if val < 0:
                        raise ValueError(f"negative {name} sample")
                    out[name].append(val)
                    break
        for sk in ("surface", "iosurface"):
            if sk in row:
                surfaces.append(parse_int_auto(row[sk]))
                break
    results = {}
    for name, _ in specs:
        if out[name]:
            results[name] = emit_stage_budget("stage-budget", name, "frame", out[name])
    return results, surfaces


def phase0_report(lines, clock_log=None, nominal_hz=None):
    sources = list(lines)
    if clock_log:
        sources.extend(clock_log.read_text(encoding="utf-8").splitlines())
    pat = re.compile(r"^(?:\[\s*\d+\.\d{6}\]:\s*BALDUR-(?:GOP|DP|EXTDISP):\s*)?"
                     r"phase0(?:-(?:probe|vsync|swap))?\s+(.*)$")
    vsyncs, swaps, offsets, qmasks, surfaces = [], [], [], [], []
    for line in sources:
        m = pat.match(line)
        if not m:
            continue
        row = fields(m.group(1))
        v_ns = s_ns = None
        for k, scale in (("vsync_ns", 1), ("vsync_time", 1), ("vsync_us", 1000)):
            if k in row:
                v_ns = parse_int_auto(row[k]) * scale
                break
        for k, scale in (("swap_info_time", 1), ("swap_info_ns", 1), ("swap_info_us", 1000)):
            if k in row:
                s_ns = parse_int_auto(row[k]) * scale
                break
        if v_ns is not None:
            if v_ns <= 0 or (vsyncs and v_ns < vsyncs[-1]):
                raise ValueError("non-monotonic Phase-0 vsync timestamp")
            if not vsyncs or v_ns > vsyncs[-1]:
                vsyncs.append(v_ns)
        if s_ns is not None:
            if s_ns <= 0 or (swaps and s_ns <= swaps[-1]):
                raise ValueError("non-monotonic Phase-0 swap_info_time")
            swaps.append(s_ns)
            if v_ns is not None:
                if s_ns < v_ns:
                    raise ValueError("Phase-0 swap_info_time precedes paired vsync")
                offsets.append(s_ns - v_ns)
        if "qmask" in row:
            qm = parse_int_auto(row["qmask"])
            if not 0 <= qm <= 0xffffffff:
                raise ValueError("invalid Phase-0 qmask")
            qmasks.append(qm)
        for sk in ("surface", "iosurface"):
            if sk in row:
                surfaces.append(parse_int_auto(row[sk]))
                break
    out = {"surfaces": surfaces}
    if len(vsyncs) >= 2:
        dts = sorted(b - a for a, b in zip(vsyncs, vsyncs[1:]))
        n = len(dts)
        period = round(1e9 / nominal_hz) if nominal_hz and nominal_hz > 0 else dts[(50*n-1)//100]
        jit = sorted(abs(dt - period) for dt in dts)
        missed = sum(dt >= 1.5 * period for dt in dts)
        runt = sum(dt <= 0.5 * period for dt in dts)
        print(f"phase0-vsync n={n} period_ms={period/1e6:.3f}"
              f" p50_ms={dts[(50*n-1)//100]/1e6:.3f} p95_ms={dts[(95*n-1)//100]/1e6:.3f}"
              f" p99_ms={dts[(99*n-1)//100]/1e6:.3f} max_ms={dts[-1]/1e6:.3f}"
              f" jitter_p50_ms={jit[(50*n-1)//100]/1e6:.3f}"
              f" jitter_p95_ms={jit[(95*n-1)//100]/1e6:.3f}"
              f" jitter_p99_ms={jit[(99*n-1)//100]/1e6:.3f} jitter_max_ms={jit[-1]/1e6:.3f}"
              f" missed_ge1.5p={missed} runt_le0.5p={runt}")
        out["vsync_jitter_p95_ms"] = jit[(95*n-1)//100] / 1e6
        out["vsync_missed"] = missed
    if len(swaps) >= 2:
        dts = sorted(b - a for a, b in zip(swaps, swaps[1:]))
        n = len(dts)
        period = round(1e9 / nominal_hz) if nominal_hz and nominal_hz > 0 else dts[(50*n-1)//100]
        jit = sorted(abs(dt - period) for dt in dts)
        extra = ""
        if offsets:
            ofs = sorted(offsets)
            m = len(ofs)
            extra = (f" vsync_offset_p50_ms={ofs[(50*m-1)//100]/1e6:.3f}"
                     f" vsync_offset_p95_ms={ofs[(95*m-1)//100]/1e6:.3f}"
                     f" vsync_offset_p99_ms={ofs[(99*m-1)//100]/1e6:.3f}")
        print(f"phase0-swap-info n={n}"
              f" p50_ms={dts[(50*n-1)//100]/1e6:.3f} p95_ms={dts[(95*n-1)//100]/1e6:.3f}"
              f" p99_ms={dts[(99*n-1)//100]/1e6:.3f} max_ms={dts[-1]/1e6:.3f}"
              f" jitter_p50_ms={jit[(50*n-1)//100]/1e6:.3f}"
              f" jitter_p95_ms={jit[(95*n-1)//100]/1e6:.3f}"
              f" jitter_p99_ms={jit[(99*n-1)//100]/1e6:.3f} jitter_max_ms={jit[-1]/1e6:.3f}{extra}")
        out["swap_jitter_p95_ms"] = jit[(95*n-1)//100] / 1e6
    if qmasks:
        depths = [bin(q).count("1") for q in qmasks]
        nq = len(depths)
        d0, d1 = depths.count(0), depths.count(1)
        d2 = sum(d >= 2 for d in depths)
        print(f"phase0-qmask n={nq} depth0={d0} depth1={d1} depth2plus={d2}"
              f" max_depth={max(depths)} nonempty_pct={100*(nq-d0)/nq:.2f}")
        out["qmask_max_depth"] = max(depths)
        out["qmask_depth2plus"] = d2
    return out


def content_vs_latch_report(lines, display, builtin, card_info, surface_seq):
    elapsed_us = int(display["elapsed_us"])
    if elapsed_us <= 0:
        raise ValueError("invalid display elapsed_us")
    sec = elapsed_us * 1e-6
    total_presents = int(display["panel_swaps"] if builtin else display["dp_latches"])
    latch_hz = total_presents / sec
    latch_src = "panel_swaps" if builtin else "dp_latches"
    scan_rows = [fields(s) for s in lines if s.startswith("panel-scan phase=window-loop ")]
    if builtin and scan_rows and scan_rows[0].get("valid") == "1":
        latch_hz = 0.5 * (float(scan_rows[0]["left_hz"]) + float(scan_rows[0]["right_hz"]))
        latch_src = "panel_scan"
    content_fps = None
    content_src = "none"
    distinct = repeat = None
    if card_info and card_info["fps"] is not None:
        content_fps = card_info["fps"]
        content_src = "rotated_card"
        distinct = card_info["changed"]
        repeat = card_info["repeated"]
    else:
        key = next((k for k in ("distinct_flips", "iosurface_flips") if k in display), None)
        if key is not None:
            distinct = int(display[key])
            if not 0 <= distinct <= total_presents:
                raise ValueError("invalid distinct flip count")
            repeat = total_presents - distinct
            content_fps = distinct / sec
            content_src = key
        elif len(surface_seq) >= 2:
            changes = sum(a != b for a, b in zip(surface_seq, surface_seq[1:]))
            distinct = 1 + changes
            repeat = len(surface_seq) - distinct
            content_fps = distinct / sec
            content_src = "surface_trace"
    fps_txt = f"{content_fps:.2f}" if content_fps is not None else "unverified"
    dist_txt = str(distinct) if distinct is not None else "--"
    rep_txt = str(repeat) if repeat is not None else "--"
    print(f"frame-rates builtin={int(builtin)} scanout_latch_hz={latch_hz:.2f}"
          f" latch_source={latch_src} content_fps={fps_txt} content_source={content_src}"
          f" distinct_frames={dist_txt} repeat_frames={rep_txt}")
    return {"scanout_latch_hz": latch_hz, "latch_source": latch_src,
            "content_fps": content_fps, "content_source": content_src,
            "distinct_frames": distinct, "repeat_frames": repeat}


def report(path, rotation, markers=None, profile=None, clock_log=None):
    lines = path.read_text(encoding="utf-8").splitlines()
    x = samples(lines, "window-step ", "start move flush done due pump send calls",
                "peak type subtype", "peak_begin peak_end", "card_x card_bottom", "peak_cpu_ns")
    whole = one(lines, "window-loop ")
    display = one(lines, "display-delta phase=window-loop ")
    if (len(x) < 2 or len(x) != int(whole["n"]) + 1 or
            one(lines, "window focus_same=")["focus_same"] != "1" or
            one(lines, "window calls=")["valid"] != "1" or display["valid"] != "1"):
        raise ValueError("missing steps, invalid counters or foreground changed")
    has_trace = any(line.startswith(("latch-trace ", "latch-edge ", "latch-load ")) for line in lines)
    if has_trace or any(line.startswith("window-dp ") for line in lines):
        limits = one(lines, "window-dp ")
        begin, end = int(limits["begin"]), int(limits["end"])
        if begin < 0 or end < begin or end - begin != int(display["dp_latches"]):
            raise ValueError("invalid external latch range")
        print(f"window-dp begin={begin} end={end}")
    typed = "peak" in x[0]
    peak_times = "peak_begin" in x[0]
    if any(("peak" in step) != typed or ("peak_begin" in step) != peak_times or
           not 0 <= step.get("peak", 0) <= step["send"]
           for step in x):
        raise ValueError("invalid dispatch samples")
    event_cpu = "peak_cpu_ns" in x[0]
    if any(("peak_cpu_ns" in a) != event_cpu for a in x):
        raise ValueError("incomplete event CPU samples")
    if event_cpu and (not typed or not peak_times or any(
            a["peak_cpu_ns"] < -1 or a["type"] < -1 or
            (a["type"] == -1 and (a["peak_cpu_ns"] != -1 or a["peak"] != 0 or
                                  a["peak_begin"] or a["peak_end"]))
            for a in x)):
        raise ValueError("invalid event CPU samples")
    gaps, slow = [], []
    for a, b in zip(x, x[1:]):
        t, u = a["start"], b["start"]
        residual = u - a["done"] - a["pump"] - a["send"]
        if not (0 < t <= a["move"] <= a["flush"] <= a["done"] <= u and
                t < u and t < a["due"] and a["calls"] > 0 and
                min(a["pump"], a["send"]) >= 0 and residual >= -2):
            raise ValueError("invalid step timing")
        if peak_times:
            left, right = a["peak_begin"], a["peak_end"]
            if (not typed or abs(right-left-a["peak"]) > 1 or
                    ((left or right) and not a["done"] <= left <= right <= u)):
                raise ValueError("invalid event bounds")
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
    latch_info = None
    if has_trace:
        latch_info = latch_report(lines, begin, end, x[:-1], clock_log)
    elif clock_log:
        raise ValueError("--dp-clock requires a --latch-timing capture")
    window_load(lines, display)
    window_dvfs(lines, display)
    window_pool(lines)
    app_dist = distribution("app", gaps, True)
    distribution("past-due", [max(0, b["start"]-a["due"]) for a, b in zip(x, x[1:])])
    win_meta = one(lines, "window id=")
    builtin = win_meta["builtin"] == "1"
    hz = float(win_meta["hz"]) if "hz" in win_meta else 0.0
    app_budget = emit_stage_budget("app-budget", "step_ms", "frame", gaps,
                                   extra=f" hz={hz:.2f}" if hz > 0 else "")
    if typed:
        distribution("window-moved-peak", [a["peak"] for a in x[:-1]
                                            if (a["type"], a["subtype"]) == (13, 4)])
    if markers is not None:
        if one(lines, "window id=")["builtin"] != "1" or int(display["dp_latches"]):
            raise ValueError("clock matching requires the internal panel alone")
        match_callbacks(one(lines, "window-clock "), x, slow, markers, profile)
    if event_cpu:
        event_cpu_report("peak-cpu", x[:-1])
        event_cpu_report("window-moved-cpu", [a for a in x[:-1]
                                              if (a["type"], a["subtype"]) == (13, 4)])
        if slow:
            event_cpu_report("app-ge48-peak-cpu", [a for _, _, a in slow])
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
    card_info = None
    if rotation:
        if "sampled" in segment[0]:
            if int(display["dp_latches"]):
                raise ValueError("card tracking requires only the internal panel")
            card_info = card_report(lines, x, segment, slow)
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
    frame_stages, stage_surfaces = parse_frame_stages(lines)
    phase0_info = phase0_report(lines, clock_log, hz if win_meta.get("source") == "active-mode" else None)
    surfaces = phase0_info["surfaces"] or stage_surfaces
    rates = content_vs_latch_report(lines, display, builtin, card_info, surfaces)
    merged_stages = dict((latch_info or {}).get("dp_stages") or {})
    merged_stages.update(frame_stages)
    return {
        "file": path.name,
        "builtin": int(builtin),
        "hz": hz,
        "dp_under": int(display.get("dp_under", 0)),
        "over48ms": len(slow),
        "rates": rates,
        "app": app_dist,
        "app_budget": app_budget,
        "latch": latch_info,
        "stages": merged_stages,
        "phase0": {k: v for k, v in phase0_info.items() if k != "surfaces"},
    }


def read_ws_profile(path):
    lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    head = one(lines, "pid=")
    stamp = one(lines, "WS_TIMELINE ")
    pid = int(head["pid"])
    start, stop = int(stamp["start"]), int(stamp["end"])
    parts = {k: [] for k in ("begin", "drain", "execute", "ffi", "capture")}
    records = [fields(s) for s in lines if s.startswith("WS_SPAN ")]
    if (pid <= 0 or head["commits"] != "90" or stamp["v"] != "1" or
            not 0 < start < stop or stamp["lost"] != "0" or
            not 0 < len(records) == int(stamp["n"]) <= 512):
        raise ValueError("incomplete WindowServer CPU timeline")
    for rec in records:
        kind, a, b = rec["kind"], int(rec["start"]), int(rec["end"])
        if kind not in parts or not start <= a <= b <= stop or (kind == "begin" and a != b):
            raise ValueError("invalid WindowServer span")
        parts[kind].append((a, b))
    return pid, start, stop, parts


def ws_work_report(path, profile):
    pid, start, stop, parts = profile
    lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    if not any(s.startswith(("WS_WORK ", "WS_EMIT ")) for s in lines):
        return False  # R94 CPU-only timeline
    head = one(lines, "WS_WORK ")
    keys = ("start end main rc fence calls passes draws clear no_draw no_draw_clear scissor area "
            "words ib2 packets dispatch blit event idle memory bad")
    rows = samples(lines, "WS_EMIT ", keys)
    if (head["v"] != "1" or head["lost"] != "0" or
            int(head["start"]) != start or int(head["end"]) != stop or
            not 0 < len(rows) == int(head["n"]) <= 192):
        raise ValueError("incomplete WindowServer packet sample")
    ffi = sorted(parts["ffi"])
    main = sorted((r["start"], r["end"]) for r in rows if r["main"])
    if len(ffi) != len(main) or any(a != x or y > b for (a, b), (x, y) in zip(ffi, main)):
        raise ValueError("main-thread FFI calls do not match packet rows")
    by_fence = {}
    for i, row in enumerate(rows):
        n, d, c, both = (row[k] for k in ("passes", "no_draw", "clear", "no_draw_clear"))
        if (not start <= row["start"] <= row["end"] <= stop or
                any(v < 0 for k, v in row.items() if k != "rc") or
                row["main"] not in (0, 1) or row["bad"] or
                max(d, c, row["scissor"]) > n or both > min(d, c) or d+c-both > n or
                row["packets"] > row["words"] or
                sum(row[k] for k in ("dispatch", "blit", "event", "idle", "memory")) > row["packets"]):
            raise ValueError("invalid WindowServer work counters")
        if not row["rc"] and row["fence"]:
            by_fence.setdefault(row["fence"], []).append(i)
    waits = {}
    failed = unmatched = 0
    for line in lines:
        if not line.startswith("WS_SPAN "):
            continue
        r = fields(line)
        if r["kind"] != "capture":
            continue
        if int(r["rc"]):
            failed += 1
            continue
        ids = by_fence.get(int(r["fence"]), [])
        if len(ids) != 1 or rows[ids[0]]["end"] > int(r["start"]):
            unmatched += 1
            continue
        waits.setdefault(ids[0], []).append(int(r["end"])-int(r["start"]))
    # Unmatched calls can straddle the sample. Never attribute the wait
    # to a neighboring FFI just because its timestamp is closer.
    print(f"ws-work pid={pid} calls={len(rows)} errors={sum(bool(r['rc']) for r in rows)}"
          f" no_emit={sum(not r['calls'] for r in rows)} capture_calls={len(waits)}"
          f" unmatched_waits={unmatched} failed_waits={failed}")
    distribution("ws-work-wait", [t for group in waits.values() for t in group], show_mean=True)
    for tag in ("main", "background", "capture"):
        group = [r for i, r in enumerate(rows) if not r["rc"] and r["calls"] and
                 (i in waits if tag == "capture" else r["main"] == (tag == "main"))]
        if group:
            totals = " ".join(f"{k}={sum(r[k] for r in group)}" for k in keys.split()[5:-1])
            print(f"ws-work-{tag} ffi={len(group)} {totals}")
    return True


def union_length(intervals):
    end = total = 0
    for a, b in sorted(intervals):
        total += max(0, b-max(a, end))
        end = max(end, b)
    return total


def ws_gaps(profile, markers, indices, low, high, label):
    # A span may be inside execute and a capture wait simultaneously.
    # Measure unions, never sum nested inclusive costs. Use inner and
    # outer gap limits from the observed clock bounds, not a point offset.
    _, start, stop, parts = profile
    gaps = []
    for i in indices:
        a, b = markers[i-1][2][0x1ea], markers[i][2][0x1e1]
        if a < b and start <= a+low and b+high <= stop:
            gaps.append((a, b))
    if not gaps:
        if label == "trace":
            raise ValueError("no complete queue gap inside the CPU sample")
        print(f"ws-{label} covered=0")
        return
    inner = [(a+high, b+low) for a, b in gaps if a+high < b+low]
    outer = [(a+low, b+high) for a, b in gaps]
    def begins(windows):
        return sum(any(a < t <= b for a, b in windows) for t, _ in parts["begin"])

    print(f"ws-{label} covered={len(gaps)} gap_ms={sum(b-a for a, b in gaps)/1e6:.3f}"
          f" begins_inner={begins(inner)} begins_outer={begins(outer)}"
          f" offset_spread_ns={high-low}")
    # Each named row is inclusive. The combined row excludes duplicates.
    spans = [row for name, rows in parts.items() if name != "begin" for row in rows]
    for name in ("capture", "drain", "ffi", "execute", "combined"):
        events = spans if name == "combined" else parts[name]

        def clipped(windows):
            return union_length((max(a, x), min(b, y))
                                for a, b in windows for x, y in events if x < b and y > a)

        print(f"ws-{label}-{name} inner_ms={clipped(inner)/1e6:.3f}"
              f" outer_ms={clipped(outer)/1e6:.3f}")


def callback_pairs(markers, indices, label="app-ge48"):
    """Partition adjacent callback pairs in the supplied trace or covered gaps.

    Use the trace's single relative timebase for both endpoints and all
    stages. An overlapping submission has no additive idle interval.
    """
    parts = {"prior-tail": [], "next-queue-gap": [], "queue-call": [],
             "return-to-retire": [], "retire-to-marker": []}
    periods = []
    for i in indices:
        _, begin, a = markers[i-1]
        _, end, b = markers[i]
        if b[0x1e1] < a[0x1ea]:
            continue
        edges = (begin, a[0x1ea], b[0x1e1], b[0x1e2], b[0x1e9], end)
        if end <= begin or sorted(edges) != list(edges):
            raise ValueError("invalid callback pair order")
        periods.append(end-begin)
        for values, start, stop in zip(parts.values(), edges, edges[1:]):
            values.append(stop-start)
    print(f"{label}-pairs total={len(indices)} overlap={len(indices)-len(periods)}"
          f" serial={len(periods)}")
    if periods:
        distribution(label+"-callback", periods, show_mean=True)
        for key, values in parts.items():
            distribution(label+"-"+key, values, show_mean=True)
    return parts


# TB323FU, R75 kernel, single internal display. ktrace --ndjson uses a
# trace-relative clock. Only use the embedded 0x40 ticks to join the two.
def match_callbacks(clock, steps, slow, markers, profile=None):
    # Only the R75 single-display callback writes mach_continuous_time
    # into event 0x40. Never align using ktrace's relative epoch alone.
    numer, denom = int(clock["numer"]), int(clock["denom"])
    if min(numer, denom) <= 0:
        raise ValueError("invalid timebase")

    def ns(ticks):
        return ticks * numer // denom

    bounds = []
    for name in ("first", "last"):
        a, ticks, b = map(int, clock[name].split("/"))
        if ticks <= 0 or not 0 < a <= b <= a + 50000:
            raise ValueError("clock sample interrupted")
        if ((name == "first" and b > steps[0]["start"]) or
                (name == "last" and a < steps[-1]["done"])):
            raise ValueError("clock samples do not bracket steps")
        bounds.append((ns(ticks)-b-2, ns(ticks)-a+2))
    lo = max(x for x, _ in bounds)
    hi = min(y for _, y in bounds)
    if lo > hi:
        raise ValueError("clock offset changed, check for sleep")
    times = [ns(t) for t, _, _ in markers]
    offsets = [t-rel for t, (_, rel, _) in zip(times, markers)]
    spread = max(offsets)-min(offsets)
    if (spread > 50000 or any(a >= b for a, b in zip(times, times[1:])) or
            times[0]-hi < steps[0]["start"] or times[-1]-lo > steps[-1]["done"]):
        raise ValueError("trace must be continuous and inside the timed window")

    def counts(intervals, pairs=None):
        covered = []
        uncertain = 0
        for a, b in intervals:
            if a < times[0]-lo or b > times[-1]-hi:
                continue
            # Count (a,b]. Drop intervals whose boundary can change a count.
            left, right = bisect_right(times, a+hi), bisect_right(times, b+lo)
            lower = right-left
            upper = bisect_right(times, b+hi) - bisect_right(times, a+lo)
            if lower != upper:
                uncertain += 1
            else:
                covered.append(lower)
                if pairs is not None:
                    pairs.extend(range(left+1, right))
        return (f"total={len(intervals)} covered={len(covered)} boundary={uncertain}"
                f" zero={covered.count(0)} one={covered.count(1)}"
                f" multiple={sum(n >= 2 for n in covered)} callbacks={sum(covered)}")

    print(f"clock uncertainty_ns={hi-lo} trace_spread_ns={spread}")
    callback_pairs(markers, range(1, len(markers)), "trace")
    pairs = []
    print("callbacks-per-app-ge48", counts([(a, b) for a, b, _ in slow], pairs))
    callback_pairs(markers, pairs)
    if profile:
        low, high = min(offsets)-hi, max(offsets)-lo
        ws_gaps(profile, markers, range(1, len(markers)), low, high, "trace")
        ws_gaps(profile, markers, pairs, low, high, "app-ge48")
    if "peak_begin" in steps[0]:
        peaks = [(r["peak_begin"], r["peak_end"]) for r in steps[:-1]
                 if (r["type"], r["subtype"]) == (13, 4) and r["peak"] >= 16_666_667]
        print("callbacks-per-moved-ge16.7", counts(peaks))


def iomfb_report(path, match=False, ws_pid=None):
    submit = (0x1e1, 0x50, 0x10, 0x308, 0x1e2)
    retire = (0x1e9, 0x310, 0x1ea)
    stages = submit + retire
    required = set(stages) - {0x310}
    swaps = {}
    callbacks = {}
    previous = -1
    with path.open(encoding="utf-8") as f:
        for line in f:
            if not line.strip():
                continue
            e = json.loads(line)
            k = int(e["debugid"]) - 0x31800000
            if not 0 <= k < 0x10000:
                raise ValueError("expected only S0x3180 events, check filter or trace loss")
            if k not in stages and not (match and k == 0x40):
                continue
            t = int(e["timestampns"])
            sid, layer = (int(v) for v in e["args"][:2])
            if t < 0 or t < previous or not 0 < sid <= 0xffffffff:
                raise ValueError("invalid IOMFB time or swap ID")
            previous = t
            if k == 0x40:
                lower, mask = map(int, e["args"][2:4])
                if (sid in callbacks or mask != 1 or
                        not 0 <= layer <= 0xffffffff or not 0 <= lower <= 0xffffffff):
                    raise ValueError("unexpected continuous clock event")
                callbacks[sid] = ((layer << 32) | lower, t, int(e["pid"]), int(e["threadid"]))
                continue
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
    markers = []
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
        if match:
            if ws_pid is not None and row[0x1e1][1] != ws_pid:
                raise ValueError("WindowServer process differs from the trace")
            mark = callbacks.get(sid)
            if (not mark or mark[2:] != row[0x1e9][1:] or
                    not times[0x1e9] <= mark[1] <= times.get(0x310, times[0x1ea])):
                raise ValueError("missing or inconsistent retirement clock")
            markers.append((*mark[:2], times))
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
    return markers


def compare_abba(paths, order, max_reg_pct, clock_log=None, rotation=None):
    if len(paths) < 4 or len(paths) % 4:
        raise ValueError("--compare-abba requires a multiple of 4 window logs (4 or 8)")
    if order == "auto":
        order = "ABBA+BAAB" if len(paths) == 8 else "ABBA"
    blocks = {"ABBA": "ABBA", "BAAB": "BAAB", "ABBA+BAAB": "ABBABAAB"}[order]
    labels = (blocks * ((len(paths) + len(blocks) - 1) // len(blocks)))[:len(paths)]
    trace = load_rotation(rotation) if rotation else None
    runs = [report(p, trace, clock_log=clock_log) for p in paths]
    if len({r["builtin"] for r in runs}) != 1 or max(r["hz"] for r in runs) - min(r["hz"] for r in runs) > 0.5:
        raise ValueError("mismatched display target or refresh rate across ABBA runs")
    by_arm = {"A": [r for lbl, r in zip(labels, runs) if lbl == "A"],
              "B": [r for lbl, r in zip(labels, runs) if lbl == "B"]}
    have_content = all(r["rates"]["content_fps"] is not None for r in runs)
    hz = runs[0]["hz"]
    miss_key = "miss_8_33ms" if hz >= 100 else "miss_16_67ms"
    specs = [
        ("scanout_latch_hz", True, lambda r: r["rates"]["scanout_latch_hz"]),
        ("app_p50_ms", False, lambda r: r["app"]["p50_ms"]),
        ("app_p95_ms", False, lambda r: r["app"]["p95_ms"]),
        (miss_key, False, lambda r: float(r["app_budget"][miss_key])),
    ]
    if have_content:
        specs.insert(0, ("content_fps", True, lambda r: r["rates"]["content_fps"]))
    for sk in ("head_ms", "after_ms", "queue_wait_ms", "gpu_ms"):
        if all(sk in r["stages"] and r["stages"][sk] for r in runs):
            specs.append((f"{sk}_p95", False, lambda r, k=sk: r["stages"][k]["p95_ms"]))
    metrics, reasons = {}, []
    for r in runs:
        if r["dp_under"] > 0:
            reasons.append(f"dp_under:{r['file']}")
        if r["latch"] and (r["latch"]["failed"] > 0 or r["latch"]["jumps"] > 0):
            reasons.append(f"latch_integrity:{r['file']}")
    if sum(r["over48ms"] for r in by_arm["B"]) > sum(r["over48ms"] for r in by_arm["A"]):
        reasons.append("over48ms_regression")
    primary = "content_fps" if have_content else "scanout_latch_hz"
    for name, higher_better, fn in specs:
        sa = robust_summary([fn(r) for r in by_arm["A"]])
        sb = robust_summary([fn(r) for r in by_arm["B"]])
        d_med = sb["median"] - sa["median"]
        d_iqr = sb["iqr"] - sa["iqr"]
        d_p95 = sb["p95"] - sa["p95"]
        pct = (100.0 * d_med / sa["median"]) if sa["median"] > 1e-9 else 0.0
        metrics[name] = {"A": sa, "B": sb, "delta_median": d_med,
                         "delta_iqr": d_iqr, "delta_p95": d_p95, "delta_pct": pct}
        print(f"abba-metric name={name} A_med={sa['median']:.3f} A_iqr={sa['iqr']:.3f} A_p95={sa['p95']:.3f}"
              f" B_med={sb['median']:.3f} B_iqr={sb['iqr']:.3f} B_p95={sb['p95']:.3f}"
              f" delta_med={d_med:+.3f} delta_pct={pct:+.2f} delta_p95={d_p95:+.3f}")
        if name == primary and higher_better and -pct > max_reg_pct:
            reasons.append(f"{name}_regressed_{pct:.2f}pct")
        elif not higher_better and (name.endswith("_ms") or name.endswith("_p95")):
            if d_med > 0.25 and pct > max_reg_pct:
                reasons.append(f"{name}_regressed_+{pct:.2f}pct")
    order_flip = False
    if len(paths) == 8 and labels == "ABBABAAB":
        pfn = dict((n, f) for n, _, f in specs)[primary]
        b0 = robust_summary([pfn(runs[1]), pfn(runs[2])])["median"] - robust_summary([pfn(runs[0]), pfn(runs[3])])["median"]
        b1 = robust_summary([pfn(runs[4]), pfn(runs[7])])["median"] - robust_summary([pfn(runs[5]), pfn(runs[6])])["median"]
        order_flip = (b0 > 0.5 and b1 < -0.5) or (b0 < -0.5 and b1 > 0.5)
    passed = not reasons
    reason_txt = ",".join(reasons) if reasons else "none"
    print(f"abba-gate status={'PASS' if passed else 'FAIL'} order={labels}"
          f" primary={primary} order_flip={int(order_flip)} max_reg_pct={max_reg_pct:.2f} reasons={reason_txt}")
    return {"order": labels, "primary": primary, "order_flip": order_flip,
            "passed": passed, "reasons": reasons, "metrics": metrics, "runs": runs}, passed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("windows", nargs="*", type=Path)
    parser.add_argument("--iomfb", nargs="+", type=Path,
                        help="analyze separate S0x3180 NDJSON captures on the R75 internal path")
    parser.add_argument("--match-iomfb", type=Path,
                        help="match one R83 window log and its own shorter R75 panel trace")
    parser.add_argument("--rotation", type=Path)
    parser.add_argument("--dp-clock", type=Path,
                        help="timestamped DP cadence, batch, pace, delivery and notify lines from one boot and stream")
    parser.add_argument("--ws-profile", type=Path, help="WindowServer CPU timeline or standalone R101 work sample")
    parser.add_argument("--compare-abba", nargs="+", type=Path,
                        help="paired ABBA / BAAB / ABBA+BAAB regression comparison (4 or 8 logs)")
    parser.add_argument("--abba-order", choices=("auto", "ABBA", "BAAB", "ABBA+BAAB"), default="auto")
    parser.add_argument("--max-regression-pct", type=float, default=3.0)
    parser.add_argument("--json-out", type=Path, help="write structured JSON report")
    args = parser.parse_args()
    if args.compare_abba:
        if args.windows or args.iomfb or args.match_iomfb or args.ws_profile:
            parser.error("--compare-abba cannot be combined with positional windows, --iomfb or --ws-profile")
        if args.max_regression_pct < 0:
            parser.error("--max-regression-pct must be non-negative")
        try:
            summary, passed = compare_abba(args.compare_abba, args.abba_order,
                                           args.max_regression_pct, args.dp_clock, args.rotation)
            if args.json_out:
                args.json_out.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
        except (KeyError, ValueError, TypeError, OSError) as exc:
            print(f"frame report: {exc}", file=sys.stderr)
            return 1
        return 0 if passed else 2
    if args.dp_clock and (args.iomfb or args.rotation or args.match_iomfb or args.ws_profile):
        parser.error("--dp-clock accepts only external window logs")
    if args.ws_profile and not args.match_iomfb:
        if args.windows or args.rotation or args.iomfb:
            parser.error("standalone --ws-profile takes only the CPU sample")
        try:
            if not ws_work_report(args.ws_profile, read_ws_profile(args.ws_profile)):
                raise ValueError("standalone report requires R101 packet counts")
        except (KeyError, ValueError, TypeError, OSError) as exc:
            print(f"frame report: {exc}", file=sys.stderr)
            return 1
        return 0
    if args.match_iomfb and (args.iomfb or args.rotation or len(args.windows) != 1):
        parser.error("--match-iomfb requires exactly one window log and no other trace")
    if args.iomfb and (args.windows or args.rotation):
        parser.error("IOMFB traces use a separate clock. Report them separately.")
    if not args.iomfb and not args.windows:
        parser.error("provide window logs or --iomfb captures")
    try:
        for path in args.iomfb or []:
            iomfb_report(path)
        trace = load_rotation(args.rotation) if args.rotation else None
        profile = read_ws_profile(args.ws_profile) if args.ws_profile else None
        summaries = []
        for path in args.windows:
            markers = None
            if args.match_iomfb:
                markers = iomfb_report(args.match_iomfb, match=True, ws_pid=profile[0] if profile else None)
            summaries.append(report(path, trace, markers, profile, args.dp_clock))
            if profile:
                ws_work_report(args.ws_profile, profile)
        if args.json_out:
            args.json_out.write_text(json.dumps({"runs": summaries}, indent=2) + "\n", encoding="utf-8")
    except (KeyError, ValueError, TypeError, OSError) as exc:
        print(f"frame report: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
