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

namespace TurboAPU::Rdna2Gfx103 {

class Rdna2Gfx {
public:
    static void applyGoldenSettings(const PciDevice& pci);
    static void mirrorShaderArrayConfig(const PciDevice& pci);
    static void syncSdmaAddrConfig(const PciDevice& pci);
};

} // namespace TurboAPU::Rdna2Gfx103
#endif
