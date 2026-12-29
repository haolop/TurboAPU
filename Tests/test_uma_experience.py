# Copyright (c) 2026 weachy.
# SPDX-License-Identifier: BSD-3-Clause
"""Exercise the daily-use report parser without launching a GUI or loading a driver."""

from pathlib import Path
import subprocess
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Tools"))
from uma_experience import expected, parse, summarize
from uma_present import plan, window_times
from uma_report import ERRORS, VCN

JSC = Path("/System/Library/Frameworks/JavaScriptCore.framework/Versions/A/Helpers/jsc")


def sample(case, **metrics):
    counters = dict.fromkeys(ERRORS + VCN, 0)
    counters.update(hot_cache_medium_mapped_hits=0, hot_cache_mapped_hits=0,
                    native_small_fallback_budget=0, pool_requests=0, map_va_ns=0, unmap_va_ns=0)
    return dict(case=case, round=int(case != "idle"), thermal=0, slots_before=3,
                metrics=metrics or dict(ms=1000), counters=counters)


class ExperienceTest(unittest.TestCase):
    @unittest.skipUnless(JSC.is_file(), "Needs the macOS JavaScriptCore shell")
    def test_scroll_end_with_millisecond_timestamps(self):
        # Run the page's actual loop with synthetic refresh times. At 60 Hz the
        # 120th interval can end at 1999 ms even when every frame was delivered.
        page = Path(__file__).resolve().parents[1] / "Tools/uma_experience.html"
        script = page.read_text().split("<script>", 1)[1].split("</script>", 1)[0]
        harness = """
        const document = {querySelector: () => ({pause(){}, currentTime:0, appendChild(){}}),
                          createElement: () => ({})};
        let tick, end, scrollY;
        function scrollTo(x, y) { scrollY=y; }
        function requestAnimationFrame(cb) { cb(Math.round((tick++ - 10) * end / 120)); }
        """
        verify = """
        (async () => {
            for (end of [1999, 2000, 2001]) {
                tick=0;
                const r=await testScroll(false);
                print(r.distance, r.gaps_ms.length, r.gaps_ms.reduce((a,b)=>a+b,0));
            }
        })();
        """
        output = subprocess.check_output([str(JSC), "-e", harness + script + verify], text=True, timeout=5)
        self.assertEqual(output.splitlines(), [f"3200 120 {ms}" for ms in (1999, 2000, 2001)])

    def test_overview_is_opt_in(self):
        self.assertNotIn("overview", [name for name, _ in plan(False)])
        self.assertEqual(plan(True)[1:], plan(False))

    def test_observer_time_is_distinct_from_motion(self):
        events = [(10, 0, 100, True), (27, 0, 120, True), (44, 1, 120, False),
                  (60, 0, 150, True), (93, 0, 200, True)]
        s = window_times(events, "resize")
        self.assertEqual((s["intervals"], s["long"], s["uncertain"], s["confirmed"]), (3, 2, 1, 1))
        with self.assertRaises(ValueError):
            window_times(events, "minimize")
        with self.assertRaises(ValueError):
            window_times(events, "idle")
        with self.assertRaises(ValueError):
            window_times(events[::-1], "resize")
        self.assertEqual(window_times([(5, 0, 100, False), (22, 1, 100, False)], "idle"), {})

    def test_first_open_only_once_per_process(self):
        items = [sample("idle"), sample("open-hevc"), sample("seek-15-hevc", ms=140, advance_ms=190, target=135),
                 sample("seek-30-hevc", ms=250, advance_ms=300, target=270),
                 sample("seek-0-hevc", ms=100, advance_ms=150, target=360), sample("open-h264"),
                 sample("seek-15-h264", ms=50, advance_ms=100, target=135),
                 sample("seek-0-h264", ms=30, advance_ms=80, target=240)]
        s = summarize(parse("player-hevc-first", 1, items))
        self.assertIn("open-hevc-first", s)
        self.assertIn("open-h264", s)
        items[2]["metrics"]["target"] = 120
        with self.assertRaises(ValueError):
            parse("player-hevc-first", 1, items)

    def test_web_long_intervals_and_missing_video_counter(self):
        gaps = [17] * 116 + [25, 26]
        items = [sample("idle"), sample("scroll", gaps_ms=gaps, distance=3200),
                 sample("scroll-video", gaps_ms=gaps, distance=3200, video_seconds=2)]
        s = summarize(parse("web", 1, items))["scroll-video"]
        self.assertEqual((s["long"], s["median_ms"], s["worst"]), (1, 17, 26))
        self.assertNotIn("dropped", s)
        items[-1]["metrics"].update(video_total=115, video_dropped=2)
        self.assertEqual(summarize(parse("web", 1, items))["scroll-video"]["dropped"], 2)
        items[-1]["metrics"]["video_seconds"] = 0
        with self.assertRaises(ValueError):
            parse("web", 1, items)

    def test_dock_control_and_failures(self):
        self.assertEqual(list(expected("dock-control", 2)), ["minimize", "idle-hidden", "restore", "idle-visible"])
        items = [sample(k) for k in ("idle", "idle-visible", "minimize", "idle-hidden", "restore")]
        items[2]["counters"].update(hot_cache_medium_mapped_hits=3, hot_cache_mapped_hits=3)
        s = summarize(parse("dock-control", 1, items))["minimize-control"]
        self.assertEqual((s["hit_trials"], s["hits"]), (1, 3))
        with self.assertRaises(ValueError):
            parse("dock-control", 1, items[:-1])
        items[1]["counters"]["engine_resets"] = 1
        with self.assertRaises(ValueError):
            parse("dock-control", 1, items)

    def test_control_only_blocks(self):
        self.assertEqual(plan(False, True), [("control", 2), ("control", 2)])
        with self.assertRaises(ValueError):
            plan(True, True)

    def test_refresh_dependent_intervals(self):
        gaps = [10] * 195 + [20, 30]
        items = [sample("idle"), sample("scroll", gaps_ms=gaps, distance=3200),
                 sample("scroll-video", gaps_ms=gaps, distance=3200, video_seconds=2)]
        events = [(t, 0, 100, True) for t in (0, 10, 30, 60)]
        for gap, expected_long in ((50, 0), (25, 1), (12.5, 2)):
            self.assertEqual(window_times(events, "move", gap)["long"], expected_long)
            self.assertEqual(parse("web", 1, items, gap)[-1]["long"], expected_long)

    def test_missing_video_telemetry_requires_consistency(self):
        items = [sample(k) for k in ("idle", "idle-visible", "minimize", "idle-hidden", "restore")]
        for item in items:
            for key in VCN:
                del item["counters"][key]
        parse("dock-control", 1, items, video=False)
        with self.assertRaises(ValueError):
            parse("dock-control", 1, items, video=True)
        items[-1]["counters"].update(dict.fromkeys(VCN, 0))
        with self.assertRaises(ValueError):
            parse("dock-control", 1, items, video=False)

if __name__ == "__main__":
    unittest.main()
