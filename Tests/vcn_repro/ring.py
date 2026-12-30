#!/usr/bin/env python3
# Copyright (c) 2026 cwr31.
# SPDX-License-Identifier: BSD-3-Clause
"""Run the checkout's VCN2 decode ring hooks with user-space callbacks."""
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    here = Path(__file__).resolve().parent
    source = here.parents[1] / "TurboAPU"
    code = (source / "Subsystems/Media/VcnMediaController.cpp").read_text()

    def section(start, end):
        offset = code.index(start)
        return code[offset:code.index(end, offset)]

    def declaration(start):
        return section(start, ";") + ";\n"

    with tempfile.TemporaryDirectory(prefix="vcn-ring-") as folder:
        root = Path(folder)
        (root / "ring.inc").write_text("".join([
            section("using HwInitRingFn =", "struct VmFaultInfo"),
            declaration("HwInitRingFn gOrgHwInitRing"),
            declaration("HwInitRingFn gOrgHwResetRing"),
            section("void* gVcn2EngineObj", "uint32_t gMmhubMmioApplied"),
            section("uint32_t gVcnRingClears", "// IORegistry"),
            section("constexpr size_t kHwChannelSentOffset", "constexpr size_t kVcnEngineDecUsersOff"),
            section("class VcnReservation {", "bool wrapEngineReset("),
            section("bool clearDecodeRing(", "// Check the loaded image"),
        ]))
        binary = root / "ring"
        subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                        "-I", str(source), "-I", folder, str(here / "ring.cpp"), "-o", str(binary)],
                       check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    main()
