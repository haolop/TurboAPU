#!/usr/bin/env python3
# Copyright (c) 2026 cwr31.
# SPDX-License-Identifier: BSD-3-Clause
"""Run the checkout's BAR5 initialization and address conversion on a fake PCI device."""
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    here = Path(__file__).resolve().parent
    source = here.parents[1] / "TurboAPU"
    pci = (source / "Core/PciDevice.cpp").read_text()
    header = (source / "Core/PciDevice.hpp").read_text()
    controller = (source / "Core/Controller.cpp").read_text()
    accel = (source / "Backends/VegaGfx9/AccelX5000.cpp").read_text()

    def section(code, start, end):
        offset = code.index(start)
        return code[offset:code.index(end, offset)]

    with tempfile.TemporaryDirectory(prefix="bar5-") as folder:
        root = Path(folder)
        # Expose the probed fields for fixture setup, preserving the real defaults.
        decl = section(header, "class PciDevice {", "} // namespace TurboAPU")
        (root / "device.inc").write_text(decl.replace("private:", "public:"))
        (root / "hooks.inc").write_text("".join([
            section(pci, "constexpr uint32_t kPciBar5Offset", "bool isAmdApuEntry("),
            section(pci, "bool PciDevice::mapMmio(", "bool PciDevice::isInD0("),
            section(pci, "uint32_t PciDevice::readReg32(", "} // namespace TurboAPU"),
            section(controller, "void Controller::onPatcherLoad(", "} // namespace TurboAPU"),
            section(accel, "uint64_t wrapAdjustVRAMAddress(", "bool wrapAllocateLargeBlocks("),
        ]))
        flags = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"] if os.getenv("SANITIZE") else []
        binary = root / "replay"
        subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                        *flags, "-I", str(source), "-I", folder, str(here / "init.cpp"),
                        str(source / "Core/HardwareProfile.cpp"), "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    main()
