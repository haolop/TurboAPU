//
//  Rdna2Smu.hpp
//  TurboAPU
//
//  Copyright (c) 2026 weachy.
//  SPDX-License-Identifier: BSD-3-Clause
//

#pragma once

#include <Backends/Rdna2Gfx103/Rdna2Regs.hpp>
#include <stdint.h>

#ifdef KERNEL
#include <Core/PciDevice.hpp>
#include <Headers/kern_patcher.hpp>
#endif

namespace TurboAPU::Rdna2Gfx103 {

constexpr bool isAllowedSmu1301Msg(Smu1301Msg msg) {
    switch (msg) {
        case Smu1301Msg::GetSmuVersion:
        case Smu1301Msg::PowerDownVcn:
        case Smu1301Msg::PowerUpVcn:
        case Smu1301Msg::GfxDeviceDriverReset:
        case Smu1301Msg::DisallowGfxOff:
        case Smu1301Msg::PowerDownJpeg:
        case Smu1301Msg::PowerUpJpeg:
            return true;
        default:
            return false;
    }
}

#ifdef KERNEL
class Rdna2Smu {
public:
    static bool sendMessage(const PciDevice& pci, Smu1301Msg msg, uint32_t arg, uint32_t* respOut = nullptr);
    static bool disallowGfxOff(const PciDevice& pci);
    static uint32_t querySmuVersion(const PciDevice& pci);
    static void processHwLibs(KernelPatcher& patcher, size_t id, mach_vm_address_t slide, size_t size,
                              const PciDevice& pci);
};
#endif

} // namespace TurboAPU::Rdna2Gfx103
