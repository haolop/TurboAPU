# Copyright (c) 2026 weachy.
# SPDX-License-Identifier: BSD-3-Clause
"""Check paired daily reports without starting a window or contacting the GPU."""

from copy import deepcopy
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Tools"))
import uma_daily as daily


class DailyTest(unittest.TestCase):
    def setUp(self):
        host = dict(os="macOS", build="build", cpu="APU", ram=64, lilu="version",
                    displays=["4K60"], args=["-tauma"], smu={"mode": 2}, mapped_cache=True,
                    turbo={"uuid": "original"})
        counts = dict.fromkeys(daily.report.ERRORS + daily.report.VCN, 0)
        self.old = dict(host=host, inputs={"hevc.mp4": "fingerprint"}, complete=True,
                        before=counts, after=counts.copy(), runs=[g[0] for g in daily.GROUPS])
        self.new = dict(deepcopy(self.old), guard=1, vcn_ready=1)
        self.new["host"]["turbo"]["uuid"] = "candidate"

    def test_matching_captures(self):
        daily.validate_pair(self.old, self.new)
        self.assertEqual(len(self.new["runs"]), 8)

    def test_repeat_cannot_replace_primary(self):
        repeat = dict(self.new, runs=[g[0] for g in daily.RECHECK])
        daily.validate_run(repeat, daily.RECHECK)
        self.assertEqual(len(repeat["runs"]), 6)
        with self.assertRaises(ValueError):
            daily.validate_pair(self.old, repeat)
        with self.assertRaises(ValueError):
            daily.validate_run(dict(repeat, runs=repeat["runs"][::-1]), daily.RECHECK)

    def test_unverified_capture(self):
        for key, value in (("guard", 0), ("vcn_ready", 0), ("complete", False),
                           ("inputs", {"hevc.mp4": "changed"}), ("runs", self.new["runs"][:-1])):
            with self.subTest(key=key), self.assertRaises(ValueError):
                daily.validate_pair(self.old, {**self.new, key: value})

    def test_changed_conditions(self):
        for key, value in (("displays", []), ("smu", {"mode": 1}), ("turbo", {"uuid": "original"})):
            with self.subTest(key=key), self.assertRaises(ValueError):
                host = {**self.new["host"], key: value}
                daily.validate_pair(self.old, dict(self.new, host=host))

    def test_reset_before_or_during_capture(self):
        for capture in (self.old, self.new):
            for when in ("before", "after"):
                with self.subTest(when=when), self.assertRaises(ValueError):
                    capture[when]["engine_resets"] = 1
                    daily.validate_pair(self.old, self.new)
                capture[when]["engine_resets"] = 0

    def test_general_protocol_repeats_and_refusals(self):
        a = dict(self.old, schema=2, host=dict(self.old["host"], displays=[{}], ac=False, refresh_hz=75))
        daily.validate_pair(a, a)
        b = deepcopy(a)
        b["host"]["turbo"]["uuid"] = "another-build"
        daily.validate_pair(a, b)
        for change in (dict(ac=True), dict(refresh_hz=60)):
            with self.assertRaises(ValueError):
                daily.validate_pair(a, dict(b, host=dict(b["host"], **change)))
        with self.assertRaises(ValueError):
            daily.validate_pair(a, self.new)
        for key in daily.report.VCN:
            del b["before"][key], b["after"][key]
        daily.validate_pair(b, b)
        with self.assertRaises(ValueError):
            daily.validate_pair(a, b)
        b["after"]["allocation_failures"] += 1
        with self.assertRaises(ValueError):
            daily.validate_pair(b, b)

    def test_reject_incomplete_adaptive_metadata(self):
        bad = dict(self.new, schema=2)
        with self.assertRaises(ValueError):
            daily.validate_run(bad, daily.GROUPS)

if __name__ == "__main__":
    unittest.main()
