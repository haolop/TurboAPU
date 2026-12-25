//
//  Rdna2Accel.hpp
//  TurboAPU
//
//  Copyright (c) 2026 weachy.
//  SPDX-License-Identifier: BSD-3-Clause
//

#pragma once

#include <stdint.h>

#ifdef KERNEL
#include <Core/PciDevice.hpp>
#include <Headers/kern_patcher.hpp>
#endif

namespace TurboAPU::Rdna2Gfx103 {

// Pure host-testable helpers.
inline uint64_t adjustUmaVramAddress(uint64_t mcAddr, uint64_t fbLocationBase, uint64_t fbApertureSize,
                                     uint64_t fbPhysicalOffset) {
    if (fbApertureSize > 0U && mcAddr >= fbLocationBase && (mcAddr - fbLocationBase) < fbApertureSize) {
        return (mcAddr - fbLocationBase) + fbPhysicalOffset;
    }
    return mcAddr;
}

constexpr uint8_t clampMinFbStubCount(uint8_t requested) {
    return requested < 2U ? 2U : requested;
}

constexpr uint32_t clampSdmaRingType(uint32_t engineType, uint32_t ringType) {
    // On Rembrandt there is a single SDMA engine (engineType == 2). Clamp secondary ring requests to ring 0.
    return (engineType == 2U && ringType > 0U) ? 0U : ringType;
}

#ifdef KERNEL
class Rdna2Accel {
public:
    static void markHwLibsReady();
    static bool waitForHwLibsReady(uint32_t maxMs);

    static void processX6000(KernelPatcher& patcher, size_t id, mach_vm_address_t slide, size_t size,
                             const PciDevice& pci);
    static void processX6000Fb(KernelPatcher& patcher, size_t id, mach_vm_address_t slide, size_t size,
                               const PciDevice& pci);
};
#endif

} // namespace TurboAPU::Rdna2Gfx103
