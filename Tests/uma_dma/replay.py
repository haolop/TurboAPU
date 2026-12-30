#!/usr/bin/env python3
# Copyright (c) 2026 cwr31.
# SPDX-License-Identifier: BSD-3-Clause
"""Compile the checkout's PTE batching code with user-space callbacks."""
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    here = Path(__file__).resolve().parent
    source = here.parents[1] / "TurboAPU"
    code = (source / "Subsystems/Memory/X5000Memory.cpp").read_text()

    def section(start, end):
        offset = code.index(start)
        return code[offset:code.index(end, offset)]

    with tempfile.TemporaryDirectory(prefix="uma-dma-") as folder:
        root = Path(folder)
        (root / "hooks.inc").write_text("".join([
            section("    UInt64 mapVaNs{", "    UInt64 allocFactoryHistogram"),
            section("    UInt64 mapVaHistogram[", "    using X5000Memory::TaskMapping"),
            section("    constexpr UInt32 sdmaWriteLinear", "    SYSCTL_NODE(_debug, OID_AUTO, turboapu_uma"),
        ]))
        binary = root / "replay"
        subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                        "-I", str(source), "-I", folder, str(here / "batch.cpp"), "-o", str(binary)],
                       check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    main()
