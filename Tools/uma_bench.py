#!/usr/bin/env python3
# Copyright (c) 2026 weachy.
# SPDX-License-Identifier: BSD-3-Clause
"""Capture one TurboAPU test boot. Never installs a kext or changes power settings."""

import argparse
import datetime as dt
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "Tools/uma_frame_probe.m"
PROBE = ROOT / "build/Tests/uma_frame_probe"
# One block has both sides of each contrast. Reverse pairs and rotate blocks
# to spread the cost of clip preparation and other time trends across modes.
CASES = ("h264-overlay", "hevc-churn", "hevc-reuse", "h264-pipeline", "h264-serial",
         "h264-stack", "h264-reuse", "h264-churn", "hevc-serial", "hevc-pipeline", "hevc-mixed")

ERRORS = ("allocation_failures", "native_small_tracking_failures", "mapping_tracking_failures",
          "mapping_va_changes", "scanout_denials", "pte_fallbacks")
VCN = ("engine_resets", "group_resets", "faults_cleared", "fence_replays")


def has_video(counts):
    fields = set(VCN).intersection(counts)
    if fields and len(fields) != len(VCN):
        raise ValueError("Incomplete VCN counters")
    return bool(fields)


def video_counters():
    counts = {}
    try:
        text = command("sysctl", "debug.turboapu_vcn")
    except subprocess.CalledProcessError as error:
        if "unknown oid 'debug.turboapu_vcn'" not in (error.stderr or ""):
            raise
        return counts
    for line in text.splitlines():
        k, val = line.split(": ", 1)
        if k.split(".")[-1] in VCN:
            counts[k.split(".")[-1]] = int(val)
    if not has_video(counts):
        raise ValueError("Missing video counters")
    return counts


def order(block):
    start = (block // 2 * 4) % len(CASES)
    cases = CASES[start:] + CASES[:start]
    return cases[::-1] if block % 2 else cases


def command(*args):
    return subprocess.check_output(args, text=True, timeout=45, stderr=subprocess.PIPE,
                                   env={**os.environ, "LC_ALL": "C"}).strip()


def save(path, data):
    path.write_text(json.dumps(data, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")


def snapshot(video=False):
    counters = {}
    for line in command("sysctl", "debug.turboapu_uma").splitlines():
        key, _, val = line.partition(": ")
        if val.isdecimal():
            counters[key.split(".")[-1]] = int(val)
    power = command("pmset", "-g", "ps")
    if "AC Power" not in power and "Battery Power" not in power:
        raise ValueError("Cannot determine AC or battery power")
    snap = {"uma": counters, "thermal": command("pmset", "-g", "therm"), "ac": "AC Power" in power}
    if video:
        snap["vcn"] = video_counters()
    return snap


def machine(*, frame_probe=True):
    loaded = command("kmutil", "showloaded")
    def version(name):
        match = re.search(re.escape(name) + r" \(([^)]+)\) ([A-Fa-f0-9-]{36})", loaded)
        if not match:
            raise ValueError(f"{name} is not loaded or its UUID is unavailable")
        return {"version": match[1], "uuid": match[2].upper()}

    # Whitelist fields. Never store NVRAM, EDIDs, serial numbers or full ioreg dumps.
    args = [arg for arg in command("sysctl", "-n", "kern.bootargs").split()
            if re.fullmatch(r"-?ta[a-z0-9]+(?:=[0-9]+)?", arg)]
    reg = command("ioreg", "-r", "-k", "TurboAPUUnifiedMemory", "-d", "1", "-l", "-w", "0")
    policy = re.search(r'"turboapu-smu12-policy" = "([^"]+)"', reg)
    smu = {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", policy[1])} if policy else {}
    screens = []
    for gpu in json.loads(command("system_profiler", "SPDisplaysDataType", "-json"))["SPDisplaysDataType"]:
        for screen in gpu.get("spdisplays_ndrvs", []):
            screens.append({k: screen.get(k) for k in ("_name", "_spdisplays_pixels", "_spdisplays_resolution",
                                                        "spdisplays_main", "spdisplays_depth")})
    host = dict(os=command("sw_vers", "-productVersion"), build=command("sw_vers", "-buildVersion"),
                cpu=command("sysctl", "-n", "machdep.cpu.brand_string"), ram=int(command("sysctl", "-n", "hw.memsize")),
                turbo=version("io.github.weachy.TurboAPU"), lilu=version("as.vit9696.Lilu"), displays=screens,
                args=args, smu=smu, mapped_cache='"TurboAPUUnifiedMemoryMappedCache" = Yes' in reg)
    if frame_probe:
        host["probe_sha256"] = hashlib.sha256(SOURCE.read_bytes()).hexdigest()
    return host


def desktop_modes():
    """system_profiler can omit virtual displays. Ask AppKit about the active desktop."""
    script = """
    ObjC.import('AppKit')
    ObjC.import('CoreGraphics')
    JSON.stringify($.NSScreen.screens.js.map(function(s) {
        const id = s.deviceDescription.objectForKey('NSScreenNumber').js
        const mode = $.CGDisplayCopyDisplayMode(id)
        return {_name: s.localizedName.js, spdisplays_main: Boolean($.CGDisplayIsMain(id)),
                _spdisplays_pixels: $.CGDisplayModeGetPixelWidth(mode) + ' x ' + $.CGDisplayModeGetPixelHeight(mode),
                _spdisplays_resolution: s.frame.size.width + ' x ' + s.frame.size.height,
                mode_hz: $.CGDisplayModeGetRefreshRate(mode), max_hz: Number(s.maximumFramesPerSecond)}
    }))
    """
    return json.loads(command("/usr/bin/osascript", "-l", "JavaScript", "-e", script))


def primary(host):
    screens = host["displays"]
    main = [d for d in screens if d.get("spdisplays_main") in ("spdisplays_yes", "yes", True)]
    if len(screens) == 1:
        return screens[0]
    if len(main) != 1:
        raise ValueError("Cannot identify one main display. Check your display layout.")
    return main[0]


def refresh(host, override=None):
    """Nominal mode, independent of the fixed-resolution source movie."""
    screen = primary(host)
    text = screen.get("_spdisplays_resolution") or ""
    m = re.search(r"@\s*(\d+(?:[.,]\d+)?)\s*Hz\b", text, re.I)
    reported = float(m[1].replace(",", ".")) if m else screen.get("mode_hz") or None
    ceiling = screen.get("max_hz")
    if reported and ceiling and ceiling > 0:
        reported = min(reported, ceiling)
    rate = override if override is not None else reported
    if rate is None or not math.isfinite(rate) or not 1 <= rate <= 1000:
        raise ValueError("Main refresh rate unavailable. Specify the active mode with --hz.")
    if override is not None and ((reported and abs(rate - reported) > 0.1)
                                 or (ceiling and rate > ceiling + 0.1)):
        raise ValueError("--hz does not match the main display mode")
    return float(reported or rate)


def capture_host(hz=None, *, frame_probe=False):
    # Desktop trials identify their own executables and media independently.
    h = machine(frame_probe=frame_probe)
    # A remote desktop can report a 60 Hz mode and a 30 Hz callback ceiling.
    desktop = desktop_modes()
    active = primary({"displays": desktop})
    try:
        main = primary(h)
    except ValueError:
        main = {}
    if len(h["displays"]) != len(desktop) or main.get("_spdisplays_pixels") != active["_spdisplays_pixels"]:
        h["displays"] = desktop
    else:
        main.update(mode_hz=active["mode_hz"], max_hz=active["max_hz"])
    h["refresh_hz"] = refresh(h, hz)
    h["ac"] = snapshot()["ac"]
    return h


def interval_limit(host):
    # Archived single-display sessions predate refresh metadata and ran at 60 Hz.
    return 1500 / (refresh(host, host["refresh_hz"]) if "refresh_hz" in host else 60)


def screen_label(host):
    screen = primary(host)
    pixels = screen.get("_spdisplays_pixels") or screen.get("_spdisplays_resolution") or "分辨率未报告"
    hz = host.get("refresh_hz", 60)
    detail = ""
    if screen.get("mode_hz") and screen.get("max_hz") and screen["mode_hz"] > screen["max_hz"]:
        detail = f'（模式 {screen["mode_hz"]:g} Hz，应用上限 {screen["max_hz"]:g} Hz）'
    return (f'{screen.get("_name") or "主屏"} · {pixels} · {hz:g} Hz{detail} · '
            f'{len(host["displays"])} 台显示器 · {"接电" if host.get("ac", True) else "电池"}')


def cache_label(host, hits):
    if not host.get("mapped_cache"):
        return "映射缓存未开启或没有启用标记，不能据此判断缓存收益"
    if hits is None:
        return "映射缓存已开启，缺少命中计数"
    if not hits:
        return "映射缓存已开启，测量期间未观察到命中"
    return f"映射缓存已开启，测量期间记录到 {hits:,} 次系统级命中"


def validate(profile, host, snap):
    if profile == "auto":
        refresh(host, host.get("refresh_hz"))
        if snap["uma"].get("active") != 1:
            raise ValueError("Enable UMA to run the memory benchmarks")
        if "ac" in host and snap["ac"] != host["ac"]:
            raise ValueError("Power source changed during measurement")
        return
    if profile not in ("A", "B", "C"):
        raise ValueError("Unknown benchmark profile")
    if not snap["ac"] or snap["uma"].get("active") != 1:
        raise ValueError("This comparison requires AC power and active UMA")
    display = host["displays"][0] if len(host["displays"]) == 1 else {}
    hz = re.search(r"@\s*([\d.]+)\s*Hz", display.get("_spdisplays_resolution") or "")
    if display.get("_spdisplays_pixels") != "3840 x 2160" or not hz or abs(float(hz[1]) - 60) > 0.1:
        raise ValueError("This protocol requires one 3840 x 2160 display at 60 Hz")
    expected = "0.7.4" if profile == "A" else "0.7.5"
    if host["turbo"]["version"] != expected:
        raise ValueError(f"Profile {profile} needs loaded {expected}, found {host['turbo']['version']}")
    if profile == "A":
        if any("taperf" in arg for arg in host["args"]) or snap["uma"].get("telemetry_version") != 1:
            raise ValueError("Use the original 0.7.4 default profile for A")
    else:
        smu = host["smu"]
        low, high = smu.get("min", 0), smu.get("max", 0)
        # Match computeTargetMinGfxclk, including firmware clamping.
        target = max(low, high // 2 if profile == "B" else high * 3 // 4)
        if (snap["uma"].get("telemetry_version") != 2 or smu.get("mode") != (1 if profile == "B" else 2)
                or not 0 < low <= high <= 65535 or smu.get("targetMin") != target
                or any(smu.get(k) != 0 for k in ("getMin", "getMax", "setMin", "setMax"))):
            raise ValueError(f"Profile {profile} has no matching, acknowledged SMU12 policy: {smu}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("profile", nargs="?", default="auto", choices=["auto", "A", "B", "C"],
                        help="auto uses the current setup. A/B/C retain the original 4K60 protocol.")
    parser.add_argument("--hz", type=float, help="Main display Hz if missing from the mode (auto)")
    parser.add_argument("--rounds", type=int, choices=range(1, 11), default=5)
    parser.add_argument("--out", type=Path, help="New directory. Defaults to build/uma-lab/<profile>-<date>.")
    args = parser.parse_args()
    adaptive = args.profile == "auto"
    if args.hz is not None and not adaptive:
        parser.error("--hz is only for auto")

    def get_host():
        return capture_host(args.hz, frame_probe=True) if adaptive else machine()

    host, before = get_host(), snapshot(adaptive)
    if adaptive:
        print("Main display:", screen_label(host), flush=True)
        if not host["mapped_cache"]:
            print("Mapped cache inactive or unavailable. Testing the active UMA path only.", flush=True)
    validate(args.profile, host, before)
    subprocess.run(["make", "uma-probe"], cwd=ROOT, check=True)
    start = dt.datetime.now().astimezone()
    folder = args.out or ROOT / "build/uma-lab" / (args.profile + "-" + start.strftime("%Y%m%d-%H%M%S"))
    folder.mkdir(parents=True, exist_ok=False)
    raw = folder / "raw"
    raw.mkdir()
    # Keep the executable constant even if a concurrent build replaces the original.
    local = folder / "uma_frame_probe"
    shutil.copy2(PROBE, local)
    manifest = dict(schema=2 if adaptive else 1, profile=args.profile, started=start.isoformat(), rounds=args.rounds, host=host,
                    before=before, runs=[], complete=False)
    save(folder / "run.json", manifest)
    print(f"Saving {folder}", flush=True)
    rate = host.get("refresh_hz", 60)
    timeout = max(60, math.ceil(150 / rate) + 30)
    for block in range(args.rounds):
        for case in order(block):
            if (folder / "STOP").exists():
                raise ValueError("Stopped by request")
            codec, mode = case.split("-")
            key = f"{block+1:02d}-{case}"
            t = time.monotonic()
            with (raw / (key + ".log")).open("x") as log:
                subprocess.run([str(local.resolve()), codec, mode], check=True, timeout=timeout, stdout=log,
                               stderr=subprocess.STDOUT, env={**os.environ, "TA_FRAME_CSV": str(raw / (key + ".csv")),
                                                              "TA_TARGET_HZ": str(rate)})
            text = (raw / (key + ".log")).read_text()
            if ("hardware decode confirmed" not in text or len((raw / (key + ".csv")).read_text().splitlines()) != 121
                    or re.search(r"thermal (?:before|after) [23]", text)):
                raise ValueError(f"Invalid sample or high thermal state: {key}")
            manifest["runs"].append(dict(key=key, seconds=round(time.monotonic() - t, 2)))
            save(folder / "run.json", manifest)
            metrics = [line for line in text.splitlines() if line.startswith(("serial total", "GPU vs target"))]
            print(f"{len(manifest['runs']):2}/{len(CASES)*args.rounds}  {key:19} {metrics[-1]}", flush=True)
        snap = snapshot(adaptive)
        save(raw / f"{block+1:02d}-snapshot.json", snap)
        validate(args.profile, host, snap)
        if adaptive and snap["vcn"] != before["vcn"]:
            raise ValueError(f"VCN counters changed during block {block+1}")
        for k in ERRORS:
            if k not in snap["uma"] or snap["uma"][k] != before["uma"].get(k):
                raise ValueError(f"{k} changed during block {block+1}, inspect the raw logs")
    if get_host() != host:
        raise ValueError("Display, driver, profile or probe changed during capture")
    manifest.update(complete=True, finished=dt.datetime.now().astimezone().isoformat(), after=snap)
    save(folder / "run.json", manifest)
    subprocess.run([sys.executable, "-B", str(ROOT / "Tools/uma_report.py"), str(folder)], check=True)


if __name__ == "__main__":
    main()
