//
//  Rdna2Display.hpp
//  TurboAPU
//
//  Copyright (c) 2026 weachy.
//  SPDX-License-Identifier: BSD-3-Clause
//

#pragma once

#include <Backends/Rdna2Gfx103/Rdna2Regs.hpp>
#include <Core/HardwareProfile.hpp>
#include <stddef.h>
#include <stdint.h>

#ifdef KERNEL
#include <Core/PciDevice.hpp>
#include <Headers/kern_patcher.hpp>
#endif

namespace TurboAPU::Rdna2Gfx103 {

struct DcnRegRemapEntry {
    uint32_t dcn302;
    uint32_t dcn312;
};

// Public DCN 3.0.2 (Navi 23) -> DCN 3.1.2 (Rembrandt) dword MMIO index remap subset.
// Strictly sorted ascending by dcn302 for binary search in remapDcn302To312Reg().
inline constexpr DcnRegRemapEntry kDcn302To312RemapTable[] = {
    {0x0000U, 0x0000U}, // DCCG base identity sentinel
    {0x0040U, 0x0044U}, // DCCG_AUDIO_DTO_SOURCE
    {0x00ABU, 0x00B0U}, // DCCG_AUDIO_DTBCLK_DTO_MODULO
    {0x00ACU, 0x00B1U}, // DCCG_AUDIO_DTBCLK_DTO_PHASE
    {0x01C0U, 0x01C8U}, // DCHUBBUB_ARB_WATERMARK_CHANGE_CNTL
    {0x01C4U, 0x01CCU}, // DCHUBBUB_ARB_DATA_URGENCY_WATERMARK_A
    {0x01C8U, 0x01D0U}, // DCHUBBUB_ARB_FRAC_URG_BW_FLIP_A
    {0x01D0U, 0x01D8U}, // DCHUBBUB_SDPIF_CFG0
    {0x01D1U, 0x01D9U}, // DCHUBBUB_SDPIF_CFG1
    {0x30C0U, 0x30C0U}, // DMCUB_CNTL
    {0x30C1U, 0x30C1U}, // DMCUB_CNTL2
    {0x30CEU, 0x30CEU}, // DMCUB_SCRATCH14
    {0x4100U, 0x4120U}, // BL0_PWM_BL_UPDATE_LOCK
    {0x4101U, 0x4121U}, // BL0_PWM_CONTROL
    {0x4102U, 0x4122U}, // BL0_PWM_PERIOD_CNTL
    {0x4103U, 0x4123U}, // BL0_PWM_DUTY_CYCLE_CNTL
    {0x4200U, 0x4210U}, // DC_HPD_INT_STATUS (port 0)
    {0x4201U, 0x4211U}, // DC_HPD_INT_CONTROL (port 0)
    {0x4202U, 0x4212U}, // DC_HPD_CONTROL (port 0)
};

inline constexpr size_t kDcn302To312RemapCount =
    sizeof(kDcn302To312RemapTable) / sizeof(kDcn302To312RemapTable[0]);

inline uint32_t remapDcn302To312Reg(uint32_t dcn302Reg) {
    size_t lo = 0U;
    size_t hi = kDcn302To312RemapCount;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2U;
        const uint32_t k = kDcn302To312RemapTable[mid].dcn302;
        if (k == dcn302Reg) {
            return kDcn302To312RemapTable[mid].dcn312;
        }
        if (k < dcn302Reg) {
            lo = mid + 1U;
        } else {
            hi = mid;
        }
    }
    return dcn302Reg;
}

constexpr bool isDalSmuMailboxReg(uint32_t regIndex) {
    return regIndex == kDalSmuMailboxReg;
}

constexpr uint32_t maskDcnPipeDisable(uint32_t rawPipeDis) {
    // Cap 5-pipe Navi 23 DCN 3.0.2 to 4-pipe Rembrandt DCN 3.1.2.
    return rawPipeDis | 0x10U;
}

constexpr uint32_t rescaleDpDtoPhase(uint32_t phase, uint32_t dcn302RefMhz = 600U, uint32_t dcn312RefMhz = 730U) {
    if (phase == 0U || dcn312RefMhz == 0U) {
        return phase;
    }
    return static_cast<uint32_t>((static_cast<uint64_t>(phase) * dcn302RefMhz) / dcn312RefMhz);
}

enum class HybridPolicy : uint8_t {
    SingleIgpu = 0,
    YieldToDgpu,
    HybridActive,
    ConflictNavi23Refused,
};

constexpr HybridPolicy evaluateRdna2HybridPolicy(ExternalDgpuKind dgpuKind, uint16_t extAmdDeviceId, bool forceIgpu,
                                                 bool hybridGpu) {
    if (dgpuKind == ExternalDgpuKind::None || dgpuKind == ExternalDgpuKind::NvidiaInactive) {
        return HybridPolicy::SingleIgpu;
    }
    if (hybridGpu) {
        if (dgpuKind == ExternalDgpuKind::AmdX6000 && extAmdDeviceId == 0x73FFU) {
            return HybridPolicy::ConflictNavi23Refused;
        }
        return HybridPolicy::HybridActive;
    }
    if (forceIgpu) {
        return HybridPolicy::SingleIgpu;
    }
    return HybridPolicy::YieldToDgpu;
}

#ifdef KERNEL
class Rdna2Display {
public:
    static void prepareDmub(const PciDevice& pci);
    static void processX6000Fb(KernelPatcher& patcher, size_t id, mach_vm_address_t slide, size_t size,
                               const PciDevice& pci, const HardwareProfile& profile);
};
#endif

} // namespace TurboAPU::Rdna2Gfx103
