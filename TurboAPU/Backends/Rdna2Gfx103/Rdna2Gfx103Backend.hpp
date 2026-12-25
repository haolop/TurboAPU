//
//  Rdna2Gfx103Backend.hpp
//  TurboAPU
//
//  Copyright (c) 2026 weachy.
//  SPDX-License-Identifier: BSD-3-Clause
//

#pragma once

#include <Backends/IApuBackend.hpp>
#include <Backends/Rdna2Gfx103/Rdna2Firmware.hpp>
#include <Core/HardwareProfile.hpp>
#include <Core/PciDevice.hpp>

namespace TurboAPU::Rdna2Gfx103 {

class Rdna2Gfx103Backend final : public IApuBackend {
public:
    Rdna2Gfx103Backend() = default;
    static Rdna2Gfx103Backend& singleton();

    void configure(const PciDevice& pci);

    ApuArchitecture architecture() const override { return ApuArchitecture::Rdna2Gfx103; }
    const char* name() const override { return "Rdna2Gfx103"; }

    bool init() override;
    void processPatcher(KernelPatcher& patcher) override;
    void processKext(KernelPatcher& patcher, size_t id, mach_vm_address_t slide, size_t size) override;

private:
    const PciDevice* pciDev {nullptr};
    RembrandtFirmwareBundle fwBundle {};
    bool initialized {false};
};

} // namespace TurboAPU::Rdna2Gfx103
