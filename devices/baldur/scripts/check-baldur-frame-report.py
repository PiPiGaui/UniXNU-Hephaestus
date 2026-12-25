#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Self-test suite for scripts/baldur-frame-report.py (legacy R75-R148 + R151 B1-B7)."""

import contextlib
import importlib.util
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "scripts" / "baldur-frame-report.py"


def load_module():
    spec = importlib.util.spec_from_file_location("baldur_frame_report", SCRIPT)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


FR = load_module()


def make_window_log(*, builtin=0, hz=120.0, n_steps=10, step_ns=8_000_000,
                    dp_latches=10, panel_swaps=10, dp_under=0, elapsed_us=80_000,
                    distinct_flips=None, with_latch=False, latch_begin=100,
                    latch_failed=0, latch_jumps=0, over48_idx=None,
                    extra_lines=()):
    lines = [
        f"window id=42 builtin={builtin} pixels={'3040x1904' if builtin else '3840x2160'}"
        f" scale=2.0 hz={hz:.2f} source=active-mode",
        "window producer_hz=120 region=0,45,1520,828 cover=0,0,0,0 backdrop=0",
        "window focus_same=1",
        f"window calls={n_steps} valid=1",
    ]
    t = 1_000_000_000
    over48 = 0
    for i in range(n_steps + 1):
        dt = 50_000_000 if (over48_idx is not None and i == over48_idx) else step_ns
        if i < n_steps and dt >= 48_000_000:
            over48 += 1
        move = t + 100_000
        flush = t + 400_000
        done = t + 900_000
        due = t + 8_333_333
        pump = 200_000
        send = dt - 900_000 - pump if i < n_steps else 100_000
        lines.append(
            f"window-step start={t} move={move} flush={flush} done={done} due={due}"
            f" pump={pump} send={send} calls=1 peak=50000 type=13 subtype=4"
            f" peak_begin={done + 10_000} peak_end={done + 60_000}"
            f" card_x={20 + (i % 40) * 4} card_bottom={600 + (i % 10) * 4} peak_cpu_ns=20000"
        )
        t += dt
    lines.append(f"window-loop n={n_steps} over48ms={over48}")
    dd = (f"display-delta phase=window-loop valid=1 elapsed_us={elapsed_us}"
          f" panel_swaps={panel_swaps} panel_per_s={panel_swaps*1e6/elapsed_us:.2f}"
          f" dp_latches={dp_latches} dp_per_s={dp_latches*1e6/elapsed_us:.2f} dp_under={dp_under}")
    if distinct_flips is not None:
        dd += f" distinct_flips={distinct_flips}"
    lines.append(dd)
    if with_latch:
        end = latch_begin + dp_latches
        lines.append(f"window-dp begin={latch_begin} end={end}")
        edges = []
        cur = latch_begin
        base_ns = 1_000_000_000
        while cur < end:
            step = 2 if (latch_jumps and cur == latch_begin and end - cur >= 2) else 1
            lo = base_ns + (cur - latch_begin) * 8_000_000
            hi = lo + 400_000
            edges.append(f"latch-edge before={cur} after={cur + step} lo={lo} hi={hi}")
            cur += step
        lines.append(
            f"latch-trace first={latch_begin} last={end} reads={len(edges) + 20}"
            f" failed={latch_failed} widest_ns=1000000 edges={len(edges)}"
        )
        lines.extend(edges)
    lines.extend(extra_lines)
    return "\n".join(lines) + "\n"


class FrameReportTests(unittest.TestCase):
    def run_report(self, text, **kwargs):
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "win.txt"
            p.write_text(text, encoding="utf-8")
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                res = FR.report(p, kwargs.get("rotation"), kwargs.get("markers"),
                                kwargs.get("profile"), kwargs.get("clock_log"))
            return res, buf.getvalue()

    def test_legacy_basic_and_unverified_content_fps(self):
        res, out = self.run_report(make_window_log(builtin=0, dp_latches=10, elapsed_us=100_000))
        self.assertIn("win.txt panel_swaps=10 dp_latches=10", out)
        self.assertIn("app n=10 ", out)
        self.assertIn("frame-rates builtin=0 scanout_latch_hz=100.00 latch_source=dp_latches"
                      " content_fps=unverified content_source=none", out)
        self.assertIsNone(res["rates"]["content_fps"])
        self.assertAlmostEqual(res["rates"]["scanout_latch_hz"], 100.0, places=2)

    def test_content_fps_vs_scanout_latch_distinct_flips(self):
        # 120 Hz latch confirmation rate, but only 60 distinct IOSurface flips (50% repeats)
        log = make_window_log(builtin=0, dp_latches=120, elapsed_us=1_000_000, distinct_flips=60)
        res, out = self.run_report(log)
        self.assertAlmostEqual(res["rates"]["scanout_latch_hz"], 120.0, places=2)
        self.assertAlmostEqual(res["rates"]["content_fps"], 60.0, places=2)
        self.assertEqual(res["rates"]["distinct_frames"], 60)
        self.assertEqual(res["rates"]["repeat_frames"], 60)
        self.assertIn("scanout_latch_hz=120.00 latch_source=dp_latches content_fps=60.00"
                      " content_source=distinct_flips distinct_frames=60 repeat_frames=60", out)

    def test_invalid_distinct_flips_rejected(self):
        bad = make_window_log(builtin=0, dp_latches=10, distinct_flips=11)
        with self.assertRaisesRegex(ValueError, "invalid distinct flip count"):
            self.run_report(bad)

    def test_builtin_panel_scan_and_surface_trace_separation(self):
        extras = [
            "panel-scan phase=window-loop valid=1 elapsed_us=1000000 frames=164/164"
            " left_hz=164.000 right_hz=164.000 edge_us=100/100",
            "phase0-swap surface=0x1001 qmask=0x1",
            "phase0-swap surface=0x1001 qmask=0x1",
            "phase0-swap surface=0x1002 qmask=0x2",
            "phase0-swap surface=0x1003 qmask=0x0",
        ]
        log = make_window_log(builtin=1, hz=164.0, panel_swaps=120, dp_latches=0,
                              elapsed_us=100_000, extra_lines=extras)
        res, out = self.run_report(log)
        # 4 swap samples with 2 transitions => 3 distinct frames in 0.1s = 30.00 FPS vs 164.00 Hz scanout
        self.assertAlmostEqual(res["rates"]["scanout_latch_hz"], 164.0, places=2)
        self.assertEqual(res["rates"]["latch_source"], "panel_scan")
        self.assertAlmostEqual(res["rates"]["content_fps"], 30.0, places=2)
        self.assertEqual(res["rates"]["distinct_frames"], 3)
        self.assertEqual(res["rates"]["repeat_frames"], 1)
        self.assertIn("phase0-qmask n=4 depth0=1 depth1=3 depth2plus=0 max_depth=1", out)

    def test_per_frame_stage_percentiles_and_budget_misses(self):
        # 10 frames: 8 at 4.0 ms, 1 at 10.0 ms (>8.33 ms), 1 at 20.0 ms (>16.67 ms)
        us_vals = [4000] * 8 + [10000, 20000]
        extras = [
            f"frame-stage head_us={v} after_us={v // 2} queue_wait_us={v // 4} gpu_us={v}"
            for v in us_vals
        ]
        res, out = self.run_report(make_window_log(extra_lines=extras))
        head = res["stages"]["head_ms"]
        self.assertEqual(head["n"], 10)
        self.assertAlmostEqual(head["p50_ms"], 4.0, places=3)
        self.assertAlmostEqual(head["p95_ms"], 20.0, places=3)
        self.assertAlmostEqual(head["p99_ms"], 20.0, places=3)
        self.assertAlmostEqual(head["max_ms"], 20.0, places=3)
        self.assertEqual(head["miss_8_33ms"], 2)
        self.assertEqual(head["miss_16_67ms"], 1)
        self.assertIn("stage-budget metric=head_ms scope=frame n=10", out)
        self.assertIn("stage-budget metric=gpu_ms scope=frame n=10", out)

    def test_dp_clock_r148_boundary_and_waits_disambiguation(self):
        # 365 flips starting at begin=119 -> latch after=120..484 (cadence_offset=0).
        # Cadence at n=120 (i=0), n=240 (i=120), n=360 (i=240) => 2 complete delivery/stage batches (240, 360).
        win = make_window_log(builtin=0, n_steps=20, dp_latches=365, with_latch=True, latch_begin=119)
        clock_lines = []
        for idx, n in ((0, 120), (120, 240), (240, 360)):
            base_ns = 1_000_000_000 + idx * 8_000_000
            sec = base_ns // 1_000_000_000
            us = (base_ns % 1_000_000_000) // 1000 + 50
            def ts(add_us):
                tot = sec * 1_000_000 + us + add_us
                return f"[{tot // 1_000_000:5d}.{tot % 1_000_000:06d}]"
            head_us = 9000 if n == 360 else 5000
            # Note duplicate total_us / max_us on waits= line matching BaldurExtSwap.inc:585!
            # GPU total_us = 240000 (2.0 ms/frame), slot total_us = 12000 (0.1 ms/frame).
            clock_lines.extend([
                f"{ts(0)}: BALDUR-DP: cadence={n} ok=1",
                f"{ts(100)}: BALDUR-EXTDISP: batch={n} avg_us head={head_us} flush=900 copy=1500 drops=0",
                f"{ts(110)}: BALDUR-EXTDISP: pace={n} armed=120 short=10 over=3 head_max=18000"
                f" queue_avg=400 queue_max=2500 gap_n=120 gap_avg=5000 gap_max=9000 overlap=0 idle=0",
                f"{ts(115)}: BALDUR-EXTDISP: waits={n} gpu_frames=120 total_us=240000 max_us=19000"
                f" depth=2 unavailable=0 slot_frames=10 total_us=12000 max_us=800",
                f"{ts(120)}: BALDUR-EXTDISP: delivery={n} paired=120 missing=0 early=0"
                f" before_us=12000 parent_us=24000 after_us=564000 parent_max=500 after_max=9500",
                f"{ts(140)}: BALDUR-EXTDISP: notify={n} released=120 failed=0",
            ])
        with tempfile.TemporaryDirectory() as td:
            wp = Path(td) / "ext.txt"
            cp = Path(td) / "clock.log"
            wp.write_text(win, encoding="utf-8")
            cp.write_text("\n".join(clock_lines) + "\n", encoding="utf-8")
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                res = FR.report(wp, None, clock_log=cp)
            out = buf.getvalue()
        self.assertIn("dp-clock batches=3 cadence_offset=0", out)
        self.assertIn("dp-delivery complete_batches=2 paired=240", out)
        # GPU mean must be 240000 us / 120 = 2.000 ms (NOT slot 12000 / 120 = 0.100 ms!)
        self.assertAlmostEqual(res["stages"]["gpu_ms"]["p50_ms"], 2.0, places=3)
        self.assertAlmostEqual(res["stages"]["gpu_ms"]["max_ms"], 19.0, places=3)
        self.assertEqual(res["stages"]["head_ms"]["miss_8_33ms"], 1)

    def test_phase0_vsync_swap_info_and_qmask_jitter(self):
        # 120 Hz nominal => 8,333,333 ns period; inject one missed VSync (17,000,000 ns)
        vs = [100_000_000, 108_333_333, 116_666_666, 133_666_666, 142_000_000]
        masks = [0x0, 0x1, 0x3, 0x7, 0x1]
        extras = [
            f"[   10.000{i:03d}]: BALDUR-GOP: phase0-probe vsync_ns={v}"
            f" swap_info_time={v + 500_000 + i * 10_000} qmask=0x{m:x}"
            for i, (v, m) in enumerate(zip(vs, masks))
        ]
        res, out = self.run_report(make_window_log(hz=120.0, extra_lines=extras))
        self.assertEqual(res["phase0"]["vsync_missed"], 1)
        self.assertEqual(res["phase0"]["qmask_max_depth"], 3)
        self.assertEqual(res["phase0"]["qmask_depth2plus"], 2)
        self.assertIn("phase0-vsync n=4 period_ms=8.333", out)
        self.assertIn("vsync_offset_p50_ms=", out)

        bad_extras = [
            "phase0-vsync vsync_ns=200000000",
            "phase0-vsync vsync_ns=199000000",
        ]
        with self.assertRaisesRegex(ValueError, "non-monotonic Phase-0 vsync"):
            self.run_report(make_window_log(extra_lines=bad_extras))

    def test_compare_abba_pass_fail_and_order_flip_cli(self):
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            # 8-run ABBA+BAAB where B improves distinct content FPS (110 vs 100)
            abba_labels = "ABBABAAB"
            good_files = []
            for idx, arm in enumerate(abba_labels):
                flips = 110 if arm == "B" else 100
                p = td_path / f"good_{idx}_{arm}.txt"
                p.write_text(make_window_log(dp_latches=120, distinct_flips=flips,
                                             elapsed_us=1_000_000), encoding="utf-8")
                good_files.append(str(p))
            jout = td_path / "good.json"
            proc = subprocess.run(
                [sys.executable, "-B", str(SCRIPT), "--compare-abba", *good_files,
                 "--json-out", str(jout)],
                capture_output=True, text=True
            )
            self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
            self.assertIn("abba-gate status=PASS order=ABBABAAB primary=content_fps", proc.stdout)
            payload = json.loads(jout.read_text(encoding="utf-8"))
            self.assertTrue(payload["passed"])
            self.assertFalse(payload["order_flip"])
            self.assertAlmostEqual(payload["metrics"]["content_fps"]["delta_median"], 10.0, places=2)

            # 4-run BAAB where B regresses content FPS by -12% (> 3% threshold) => exit code 2
            bad_files = []
            for idx, arm in enumerate("BAAB"):
                flips = 88 if arm == "B" else 100
                p = td_path / f"bad_{idx}_{arm}.txt"
                p.write_text(make_window_log(dp_latches=120, distinct_flips=flips,
                                             elapsed_us=1_000_000), encoding="utf-8")
                bad_files.append(str(p))
            proc_bad = subprocess.run(
                [sys.executable, "-B", str(SCRIPT), "--compare-abba", *bad_files,
                 "--abba-order", "BAAB", "--max-regression-pct", "3.0"],
                capture_output=True, text=True
            )
            self.assertEqual(proc_bad.returncode, 2)
            self.assertIn("abba-gate status=FAIL order=BAAB", proc_bad.stdout)
            self.assertIn("content_fps_regressed", proc_bad.stdout)

            # 8-run order-bias detection (Block 0 ABBA: B > A; Block 1 BAAB: B < A, neutral overall)
            flip_fps = [90, 100, 100, 90, 90, 100, 100, 90]
            flip_files = []
            for idx, flips in enumerate(flip_fps):
                p = td_path / f"flip_{idx}.txt"
                p.write_text(make_window_log(dp_latches=120, distinct_flips=flips,
                                             elapsed_us=1_000_000), encoding="utf-8")
                flip_files.append(str(p))
            summary, passed = FR.compare_abba([Path(x) for x in flip_files], "ABBA+BAAB", 3.0)
            self.assertTrue(passed)
            self.assertTrue(summary["order_flip"])


if __name__ == "__main__":
    unittest.main(verbosity=2)
