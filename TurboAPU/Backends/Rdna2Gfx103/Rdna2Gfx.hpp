//
//  Rdna2Gfx.hpp
//  TurboAPU
//
//  Copyright (c) 2026 weachy.
//  SPDX-License-Identifier: BSD-3-Clause
//

#pragma once

#ifdef KERNEL
#include <Core/PciDevice.hpp>
#include <Headers/kern_patcher.hpp>

namespace TurboAPU::Rdna2Gfx103 {

class Rdna2Gfx {
public:
    static void applyGoldenSettings(const PciDevice& pci);
    static void mirrorShaderArrayConfig(const PciDevice& pci);
    static void syncSdmaAddrConfig(const PciDevice& pci);
    static void processHwLibs(KernelPatcher& patcher, size_t id, mach_vm_address_t slide, size_t size,
                              const PciDevice& pci);
};

} // namespace TurboAPU::Rdna2Gfx103
#endif
