//
//  Rdna2Vbios.hpp
//  TurboAPU
//
//  Copyright (c) 2026 weachy.
//  SPDX-License-Identifier: BSD-3-Clause
//

#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef KERNEL
#include <Core/PciDevice.hpp>
#include <Headers/kern_patcher.hpp>
#endif

namespace TurboAPU::Rdna2Gfx103 {

inline constexpr uint16_t kSpoofNavi23DeviceId = 0x73FFU;
inline constexpr uint8_t kSpoofNavi23Revision  = 0xC7U;

enum class UmaMemoryType : uint8_t {
    Unknown = 0,
    Lpddr4x,
    Ddr5,
    Lpddr5,
};

constexpr uint8_t normalizeRembrandtPciRev(uint8_t /*rev*/) {
    return kSpoofNavi23Revision;
}

constexpr uint32_t resolveUmaMemoryWidth(UmaMemoryType type, uint32_t channelCount) {
    switch (type) {
        case UmaMemoryType::Lpddr4x:
        case UmaMemoryType::Lpddr5:
            return channelCount > 0U ? channelCount * 32U : 128U;
        case UmaMemoryType::Ddr5:
            return channelCount > 0U ? channelCount * 64U : 128U;
        case UmaMemoryType::Unknown:
        default:
            return 128U;
    }
}

bool extractVfctRom(const uint8_t* vfct, size_t vfctSize, uint16_t vendorId, uint16_t deviceId,
                    const uint8_t*& outRom, size_t& outRomSize);

bool augmentRembrandtVbios(const uint8_t* srcRom, size_t srcSize, uint32_t umaSizeMb, uint32_t memBusWidthBits,
                           uint8_t* dstBuf, size_t dstCap, size_t& outSize);

#ifdef KERNEL
class Rdna2Vbios {
public:
    static void init(KernelPatcher& patcher, const PciDevice& pci);
    static bool injectRuntimeVfct(const PciDevice& pci);
};
#endif

} // namespace TurboAPU::Rdna2Gfx103
