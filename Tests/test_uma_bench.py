# Copyright (c) 2026 weachy.
# SPDX-License-Identifier: BSD-3-Clause
"""Offline checks for experiment labels, scheduling, summaries and comparisons."""

import copy
from pathlib import Path
from tempfile import TemporaryDirectory
from unittest.mock import patch
import subprocess
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Tools"))
from uma_bench import CASES, order, validate
from uma_report import ERRORS, VCN, OFFSCREEN, aggregate, clock_comparison, compatible, delta, pct

import uma_bench as bench
import uma_report as report


class UmaBenchTest(unittest.TestCase):
    def setUp(self):
        self.snap = {"ac": True, "uma": {"active": 1, "telemetry_version": 2}}
        self.host = dict(build="test", cpu="cpu", ram=64, probe_sha256="probe", lilu="test", args=["-tauma"],
                         turbo={"version": "0.7.5", "uuid": "example"}, mapped_cache=True,
                         displays=[{"_spdisplays_pixels": "3840 x 2160", "_spdisplays_resolution": "1920 x 1080 @ 60.00Hz"}],
                         smu=dict(mode=1, min=400, max=1600, targetMin=800, getMin=0, getMax=0, setMin=0, setMax=0))

    def test_balanced_order(self):
        for i in range(5):
            self.assertCountEqual(order(i), CASES)
        self.assertEqual(order(1), order(0)[::-1])
        self.assertEqual(order(3), order(2)[::-1])
        self.assertNotEqual(order(0)[0], order(2)[0])

    def test_label_and_policy(self):
        validate("B", self.host, self.snap)
        for label in ("A", "C"):
            with self.assertRaises(ValueError):
                validate(label, self.host, self.snap)
        self.host["smu"].update(mode=2, targetMin=1200)
        validate("C", self.host, self.snap)
        for change in ({"setMin": 11}, {"getMax": 1}, {"targetMin": 0}, {"targetMin": 800}, {"min": 1700}):
            h = copy.deepcopy(self.host)
            h["smu"].update(change)
            with self.assertRaises(ValueError):
                validate("C", h, self.snap)

    def test_conditions(self):
        with self.assertRaises(ValueError):
            validate("B", self.host, dict(self.snap, ac=False))
        self.host["displays"][0]["_spdisplays_resolution"] = "1920 x 1080 @ 30.00Hz"
        with self.assertRaises(ValueError):
            validate("B", self.host, self.snap)

    def test_build_guard(self):
        b = dict(profile="B", host=self.host, rounds=5)
        c = copy.deepcopy(b)
        c["profile"] = "C"
        c["host"]["args"].append("taperf=2")
        with self.assertRaises(ValueError):
            compatible(b, c)
        c["host"]["smu"].update(mode=2, targetMin=1200)
        compatible(b, c)
        for key in ("probe_sha256", "turbo", "mapped_cache", "lilu", "build"):
            changed = copy.deepcopy(c)
            changed["host"][key] = "different"
            with self.assertRaises(ValueError):
                compatible(b, changed)

    def test_statistics(self):
        self.assertEqual(pct(range(120, 0, -1), 95), 114)
        self.assertEqual(pct(range(120, 0, -1), 99), 119)
        group = aggregate([dict(profile="A", case="hevc-churn", n=120, total_ms_p95=t, over=i,
                                pool_large_requests=120, map_unmap_ms=170) for i, t in enumerate([25, 18, 20])])
        self.assertEqual((group["n"], group["over"], group["total_ms_p95"]), (360, 3, 20))
        self.assertNotIn("engine_resets", group)
        other = dict(group, profile="B", total_ms_p95=18, over_pct=0)
        self.assertAlmostEqual(delta(group, other)["change_pct"], -10)

    def test_clock_comparison(self):
        self.assertEqual(clock_comparison({"B": {}}, {}, []), "")
        runs = {p: dict(rounds=5, host=dict(smu=dict(targetMin=f))) for p, f in (("B", 800), ("C", 1200))}
        summary, blocks = {}, []
        for p in runs:
            for case in CASES:
                key = "total_ms" if case in OFFSCREEN else "gpu_ms"
                times = [8, 9, 9, 9, 11] if (p, case) == ("C", "hevc-mixed") else [10] * 5
                group = [dict(profile=p, case=case, n=120, over=0, block=i,
                              **{key+"_p95": t, key+"_p99": 12}, **dict.fromkeys(ERRORS + VCN, 0))
                         for i, t in enumerate(times, 1)]
                blocks.extend(group)
                summary[p, case] = aggregate(group)
        view = clock_comparison(runs, summary, blocks)
        self.assertIn("800 → 1200 MHz", view)
        self.assertIn("HEVC + 六层动画通过了耗时初筛", view)
        self.assertIn("4 / 5", view)
        mixed = summary["C", "hevc-mixed"]
        mixed.update(gpu_ms_p99=14)
        self.assertIn("暂无场景通过", clock_comparison(runs, summary, blocks))
        mixed.update(gpu_ms_p99=12, over=1, engine_resets=1)
        view = clock_comparison(runs, summary, blocks)
        self.assertIn("需要复核长帧或超时", view)
        self.assertIn("请先检查计数和日志", view)

    def test_auto_host_matrix(self):
        for pixels, rate in (("1920 x 1080", "59,94"), ("2560 x 1440", "75"), ("3840 x 2160", "120")):
            for ram in (8, 12, 16, 24, 32, 64):
                with self.subTest(pixels=pixels, rate=rate, ram=ram):
                    screen = dict(_name="Main", spdisplays_main="spdisplays_yes", _spdisplays_pixels=pixels,
                                  _spdisplays_resolution=f"{pixels} @ {rate}Hz")
                    host = dict(self.host, displays=[{}, screen], turbo={"version": "development"},
                                ram=ram << 30, smu={}, ac=False)
                    host["refresh_hz"] = bench.refresh(host)
                    validate("auto", host, dict(self.snap, ac=False))
                    self.assertIn(pixels, bench.screen_label(host))
                    self.assertIn("电池", bench.screen_label(host))
                    self.assertAlmostEqual(bench.interval_limit(host), 1500 / float(rate.replace(",", ".")))
                    with self.assertRaises(ValueError):
                        validate("auto", host, self.snap)

    def test_missing_and_conflicting_display_metadata(self):
        for screens in ([], [{}, {}], [{"spdisplays_main": True}]*2):
            with self.assertRaises(ValueError):
                bench.refresh(dict(displays=screens), 60)
        h = dict(displays=[{}])
        for rate in (None, 0, -1, float("nan"), float("inf"), 1001):
            with self.assertRaises(ValueError):
                bench.refresh(h, rate)
        self.assertEqual(bench.refresh(h, 90), 90)
        with self.assertRaises(ValueError):
            bench.refresh(self.host, 144)
        with self.assertRaises(ValueError):
            validate("auto", self.host, dict(self.snap, uma={"active": 0}))

    def test_virtual_screen_ceiling(self):
        h = dict(displays=[dict(mode_hz=60, max_hz=30)])
        h["refresh_hz"] = bench.refresh(h)
        self.assertEqual(bench.interval_limit(h), 50)
        self.assertIn("模式 60 Hz", bench.screen_label(h))
        with self.assertRaises(ValueError):
            bench.refresh(h, 60)

    def test_live_video_reader(self):
        text = "\n".join(f"debug.turboapu_vcn.{k}: 0" for k in VCN)
        with patch.object(bench, "command", return_value=text):
            self.assertEqual(bench.video_counters(), dict.fromkeys(VCN, 0))
        with patch.object(bench, "command", return_value="debug.turboapu_vcn.engine_resets: 0"):
            with self.assertRaises(ValueError):
                bench.video_counters()
        error = subprocess.CalledProcessError(1, "sysctl", stderr="sysctl: unknown oid 'debug.turboapu_vcn'")
        with patch.object(bench, "command", side_effect=error):
            self.assertEqual(bench.video_counters(), {})
            error.stderr = "Permission denied"
            with self.assertRaises(subprocess.CalledProcessError):
                bench.video_counters()

    def test_missing_profiler_fallback(self):
        mode = dict(mode_hz=60, max_hz=30, _spdisplays_pixels="3840 x 2160")
        with patch.object(bench, "desktop_modes", return_value=[mode]), patch.object(bench, "snapshot", return_value=self.snap):
            with patch.object(bench, "machine", return_value={"displays": []}) as machine:
                h = bench.capture_host()
                machine.assert_called_once_with(frame_probe=False)
            self.assertEqual(h["refresh_hz"], 30)
            self.assertIn("60 fps", report.playback_note(h))
            self.assertEqual(report.playback_note(self.host), "")

    def test_auto_pair_protocol(self):
        a = dict(profile="auto", rounds=2, host=dict(self.host, ac=True, refresh_hz=60))
        compatible(a, a)
        for change in (dict(ac=False), dict(refresh_hz=120), dict(ram=32), dict(mapped_cache=False),
                       dict(args=[]), dict(smu={}), dict(displays=[])):
            with self.assertRaises(ValueError):
                compatible(a, dict(a, host=dict(a["host"], **change)))

    def test_optional_counters_and_cache_labels(self):
        core = dict.fromkeys(ERRORS, 0)
        report.check_faults(core, False)
        report.check_faults({**core, **dict.fromkeys(VCN, 0)}, True)
        for key in ERRORS + VCN:
            with self.assertRaises(ValueError):
                report.check_faults({**core, key: 1})
        with self.assertRaises(ValueError):
            report.check_faults(core, True)
        with self.assertRaises(ValueError):
            report.check_faults(dict(core, engine_resets=0))
        labels = {bench.cache_label(self.host, hits) for hits in (0, None, 3)}
        labels.add(bench.cache_label({"mapped_cache": False}, 0))
        self.assertEqual(len(labels), 4)

    def test_display_budget_in_offline_report(self):
        # Fixed frame times with two different target rates exercise the raw CSV reader.
        core = ERRORS + ("map_va_ns", "unmap_va_ns", "pool_large_requests", "hot_cache_hits",
                         "pte_map_entries", "native_small_fallback_budget", "mapping_tracked_total")
        with TemporaryDirectory() as tmp:
            raw = Path(tmp)
            key = "01-hevc-reuse"
            log = "HEVC 3840x2160 hardware decode confirmed\nmode reuse\nthermal before 0\nthermal after 0\n"
            log += "".join(f"UMA delta  {k}  0\n" for k in core)
            (raw / (key + ".csv")).write_text("frame,gpu_ms,acquire_ms,decode_ms,total_ms\n" +
                                              "".join(f"{i},1,1,2,12\n" for i in range(120)))
            for hz, expected in ((60, 0), (120, 120)):
                (raw / (key + ".log")).write_text(log + f"target_hz {hz}\n")
                result = report.sample(raw, "auto", key, [], hz)
                self.assertEqual(result["over"], expected)
                self.assertNotIn("engine_resets", result)
                with self.assertRaises(ValueError):
                    report.sample(raw, "auto", key, [], hz+1)

if __name__ == "__main__":
    unittest.main()
