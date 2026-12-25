//
//  Rdna2Gfx.cpp
//  TurboAPU
//
//  Copyright (c) 2026 weachy.
//  SPDX-License-Identifier: BSD-3-Clause
//

#include <Backends/Rdna2Gfx103/Rdna2Gfx.hpp>
#include <Backends/Rdna2Gfx103/Rdna2Regs.hpp>

#ifdef KERNEL
#include <Headers/kern_util.hpp>

namespace TurboAPU::Rdna2Gfx103 {

void Rdna2Gfx::applyGoldenSettings(const PciDevice& pci) {
    if (!pci.isMmioReady()) {
        return;
    }
    for (size_t i = 0; i < kGoldenGc1033Count; ++i) {
        const auto& entry = kGoldenGc1033[i];
        const uint32_t cur = pci.readReg32(entry.regIndex);
        if (cur == 0xFFFFFFFFU) {
            continue;
        }
        const uint32_t next = (cur & ~entry.mask) | (entry.value & entry.mask);
        if (next != cur) {
            pci.writeReg32(entry.regIndex, next);
        }
    }
    DBGLOG("TurboAPU", "Rdna2Gfx: applied %zu GC 10.3.3 golden registers", kGoldenGc1033Count);
}

void Rdna2Gfx::mirrorShaderArrayConfig(const PciDevice& pci) {
    if (!pci.isMmioReady()) {
        return;
    }
    const uint32_t cc = pci.readReg32(kGcBase0 + kCcGcShaderArrayConfig);
    if (cc != 0xFFFFFFFFU) {
        pci.writeReg32(kGcBase0 + kGcUserShaderArrayConfig, cc);
        DBGLOG("TurboAPU", "Rdna2Gfx: mirrored SHADER_ARRAY_CONFIG=0x%08X", cc);
    }
}

void Rdna2Gfx::syncSdmaAddrConfig(const PciDevice& pci) {
    if (!pci.isMmioReady()) {
        return;
    }
    const uint32_t gb = pci.readReg32(kGcBase0 + kGbAddrConfig);
    if (gb != 0xFFFFFFFFU) {
        pci.writeReg32(kGcBase0 + kSdma0GbAddrConfig, gb);
        pci.writeReg32(kGcBase0 + kSdma0GbAddrConfigRead, gb);
        DBGLOG("TurboAPU", "Rdna2Gfx: synced SDMA0 GB_ADDR_CONFIG=0x%08X", gb);
    }
}

} // namespace TurboAPU::Rdna2Gfx103
#endif
