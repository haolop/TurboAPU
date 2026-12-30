#!/usr/bin/env python3
# Copyright (c) 2026 cwr31
# SPDX-License-Identifier: BSD-3-Clause
"""Build only by default. The optional isolated-host workload can hang the GPU and reboot macOS."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess as sp
import tempfile
import time
import uuid

ROOT = Path(__file__).resolve().parent
REPORTS = Path("/Library/Logs/DiagnosticReports")
COUNTERS = ("engine_resets", "group_resets", "fence_replays", "faults_cleared")


def read(*cmd):
    return sp.check_output(cmd, text=True, timeout=5).strip()


def baseline():
    boot = read("/usr/sbin/sysctl", "-n", "kern.bootsessionuuid")
    # The four recovery counters are optional. Check all of them if exposed.
    available = read("/usr/sbin/sysctl", "debug.turboapu_vcn")
    counters = dict(line.split(": ", 1) for line in available.splitlines())
    values = [counters["debug.turboapu_vcn." + key] for key in COUNTERS
              if "debug.turboapu_vcn." + key in counters]
    if values and (len(values) != len(COUNTERS) or any(int(v) for v in values)):
        raise RuntimeError("VCN reset, replay or cleared-fault counter is already nonzero")
    return boot, frozenset(REPORTS.glob("*.gpuRestart"))


def ring_counts():
    names = ("debug.turboapu_vcn.ring_clears", "debug.turboapu_vcn.reset_ring_clears")
    return [int(v) for v in read("/usr/sbin/sysctl", "-n", *names).splitlines()]


def trial(exe, args):
    build = read("/usr/bin/sw_vers", "-buildVersion")
    loaded = read("/usr/bin/kmutil", "showloaded", "-b", "io.github.weachy.TurboAPU")
    match = re.search(r"io\.github\.weachy\.TurboAPU \(([^)]+)\) ([a-fA-F0-9-]{36})", loaded)
    if build != "25G450" or not match or uuid.UUID(match[2]) != args.expect_driver:
        raise RuntimeError("Check 25G450 and the loaded TurboAPU UUID")
    initial = baseline()
    before = ring_counts()
    out = args.output.resolve()
    out.mkdir(mode=0o700, exist_ok=False)
    info = dict(os=build, driver=match[1], uuid=match[2], boot=initial[0], trace=False,
                start=time.strftime("%Y-%m-%d %H:%M:%S%z"), rounds=45, frames=260, rate=13,
                prime_pictures=0, timed=False)
    children = []
    deadline = time.monotonic() + 26

    def save(name):
        with (out / name).open("x") as f:
            json.dump(info, f, indent=2)
            f.flush()
            os.fsync(f.fileno())

    def check():
        if any(p.poll() not in (None, 0) for p in children):
            raise RuntimeError("Worker error. Check the worker logs")
        if time.monotonic() > deadline or baseline() != initial:
            raise RuntimeError("Timeout, boot change or GPU restart")
        time.sleep(0.1)

    def launch(name, mode):
        check()
        with (out / name).open("xb", buffering=0) as f:
            children.append(sp.Popen([str(exe), "--isolated-test", mode], stdout=f, stderr=sp.STDOUT))

    save("initial.json")
    info["result"] = "interrupted"
    try:
        (out / "started").touch(exist_ok=False)
        launch("encoder.log", "encode")
        while True:
            ready = re.search(r"encoder ready ([0-9]+\.[0-9]+) ", (out / "encoder.log").read_text())
            if ready:
                break
            check()
        launch("decoder.log", "hevc")
        while any(p.poll() is None for p in children):
            check()
        for _ in range(10):
            check()
        dec = (out / "decoder.log").read_text()
        if ("encoder done 260 " not in (out / "encoder.log").read_text()
                or "HEVC profile 2 depth 10" not in dec or dec.count(" closed uptime=") != 180
                or len(re.findall("^round ", dec, re.M)) != 45):
            raise RuntimeError("Incomplete run")
        after = ring_counts()
        info["clear_deltas"] = [end - start for start, end in zip(before, after)]
        if len(info["clear_deltas"]) != 2 or min(info["clear_deltas"]) < 180:
            raise RuntimeError("Both ring hooks must cover all 180 sessions")
        info["result"] = "workers completed"
    except BaseException as error:
        info.update(result="stopped", error=str(error))
        raise
    finally:
        for child in children:
            if child.poll() is None:
                child.terminate()
        for child in children:
            try:
                child.wait(timeout=2)
            except sp.TimeoutExpired:
                child.kill()
        info["end"] = time.strftime("%Y-%m-%d %H:%M:%S%z")
        save("result.json")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--isolated-test", action="store_true", help="run ONE trial on an authorized test boot")
    parser.add_argument("--expect-driver", type=uuid.UUID, help="expected UUID of the loaded kext")
    parser.add_argument("--output", type=Path, help="a new, non-existing output directory")
    args = parser.parse_args()
    if args.isolated_test:
        if not args.expect_driver or not args.output or os.geteuid() == 0:
            parser.error("An isolated run requires a non-root user, --expect-driver and --output")
    elif args.output or args.expect_driver:
        parser.error("The default operation only compiles the worker")
    os.umask(0o077)
    with tempfile.TemporaryDirectory(prefix="vcn-build-") as tmp:
        exe = Path(tmp) / "worker"
        sp.run(["xcrun", "clang", "-O2", "-fobjc-arc", "-Wall", "-Wextra", "-Werror",
                "-mmacosx-version-min=14.0", str(ROOT / "worker.m"), "-o", str(exe),
                "-framework", "Foundation", "-framework", "VideoToolbox",
                "-framework", "CoreMedia", "-framework", "CoreVideo"], check=True, timeout=60)
        if args.isolated_test:
            trial(exe, args)
        else:
            print("Build OK. No worker started.")


if __name__ == "__main__":
    main()
