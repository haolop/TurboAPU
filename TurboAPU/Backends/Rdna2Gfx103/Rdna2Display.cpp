//
//  Rdna2Display.cpp
//  TurboAPU
//
//  Copyright (c) 2026 weachy.
//  SPDX-License-Identifier: BSD-3-Clause
//

#include <Backends/Rdna2Gfx103/Rdna2Display.hpp>

#ifdef KERNEL
#include <Core/PatchUtils.hpp>
#include <Headers/kern_util.hpp>
#include <IOKit/IOLib.h>
#include <Subsystems/Display/Backlight.hpp>
#include <Subsystems/Display/DisplayTopology.hpp>

namespace TurboAPU::Rdna2Gfx103 {

namespace {

const PciDevice* gDispPci {nullptr};

mach_vm_address_t gOrgHwReadReg32 {0};
mach_vm_address_t gOrgWriteReg32 {0};
mach_vm_address_t gOrgInitializeDmcuB {0};
mach_vm_address_t gOrgNavi2IsPoweredUp {0};
mach_vm_address_t gOrgSetupBootWatermarks {0};
mach_vm_address_t gOrgControllerPowerUp {0};
mach_vm_address_t gOrgDetectLink {0};
mach_vm_address_t gOrgTrainAttempt {0};

uint32_t wrapHwReadReg32(void* self, uint32_t regIndex) {
    if (isDalSmuMailboxReg(regIndex)) {
        return 0xFFU;
    }
    const uint32_t remapped = remapDcn302To312Reg(regIndex);
    uint32_t val            = 0U;
    if (gOrgHwReadReg32 != 0) {
        val = reinterpret_cast<uint32_t (*)(void*, uint32_t)>(gOrgHwReadReg32)(self, remapped);
    }
    if (remapped == kCcDcPipeDisReg && val != 0xFFFFFFFFU) {
        val = maskDcnPipeDisable(val);
    }
    return val;
}

void wrapWriteReg32(void* self, uint32_t regIndex, uint32_t value) {
    if (isDalSmuMailboxReg(regIndex)) {
        return;
    }
    const uint32_t remapped = remapDcn302To312Reg(regIndex);
    if (gOrgWriteReg32 != 0) {
        reinterpret_cast<void (*)(void*, uint32_t, uint32_t)>(gOrgWriteReg32)(self, remapped, value);
    }
}

uint32_t wrapInitializeDmcuB(void* self, uint64_t arg) {
    if (gDispPci != nullptr) {
        Rdna2Display::prepareDmub(*gDispPci);
    }
    uint32_t ret = 0U;
    if (gOrgInitializeDmcuB != 0) {
        ret = reinterpret_cast<uint32_t (*)(void*, uint64_t)>(gOrgInitializeDmcuB)(self, arg);
    }
    SYSLOG("TurboAPU", "Rdna2Display: initializeDmcuB ret=0x%X", ret);
    return ret;
}

bool wrapNavi2IsPoweredUp(void* self) {
    (void)self;
    return true;
}

uint32_t wrapSetupBootWatermarks(void* self) {
    uint32_t ret = 0U;
    if (gOrgSetupBootWatermarks != 0) {
        ret = reinterpret_cast<uint32_t (*)(void*)>(gOrgSetupBootWatermarks)(self);
    }
    DBGLOG("TurboAPU", "Rdna2Display: setupBootWatermarks ret=0x%X", ret);
    return ret;
}

uint32_t wrapControllerPowerUp(void* self) {
    uint32_t ret = 0U;
    if (gOrgControllerPowerUp != 0) {
        ret = reinterpret_cast<uint32_t (*)(void*)>(gOrgControllerPowerUp)(self);
    }
    Subsystems::Display::Backlight::onControllerPowerUp();
    return ret;
}

uint32_t wrapDetectLink(void* self, uint32_t reason, void* outStatus) {
    uint32_t ret = 0U;
    if (gOrgDetectLink != 0) {
        ret = reinterpret_cast<uint32_t (*)(void*, uint32_t, void*)>(gOrgDetectLink)(self, reason, outStatus);
    }
    DBGLOG("TurboAPU", "Rdna2Display: detectLink reason=%u ret=0x%X", reason, ret);
    return ret;
}

uint32_t wrapTrainAttempt(void* self, const void* config, void* results) {
    uint32_t ret = 0U;
    if (gOrgTrainAttempt != 0) {
        ret = reinterpret_cast<uint32_t (*)(void*, const void*, void*)>(gOrgTrainAttempt)(self, config, results);
    }
    DBGLOG("TurboAPU", "Rdna2Display: trainAttempt ret=0x%X", ret);
    return ret;
}

} // namespace

void Rdna2Display::prepareDmub(const PciDevice& pci) {
    if (!pci.isMmioReady()) {
        return;
    }
    const uint32_t scratch14 = pci.readReg32(kDmcuBScratch14);
    if (scratch14 == 0xFFFFFFFFU) {
        return;
    }
    if ((scratch14 & 0x1U) == 0U) {
        SYSLOG("TurboAPU", "Rdna2Display: DMUB pre-init scratch14=0x%08X; issuing soft reset", scratch14);
        const uint32_t cntl2 = pci.readReg32(kDmcuBCntl2);
        if (cntl2 != 0xFFFFFFFFU) {
            pci.writeReg32(kDmcuBCntl2, cntl2 | 0x1U);
            IODelay(10);
            pci.writeReg32(kDmcuBCntl2, cntl2 & ~0x1U);
        }
    }
}

void Rdna2Display::processX6000Fb(KernelPatcher& patcher, size_t id, mach_vm_address_t slide, size_t size,
                                  const PciDevice& pci, const HardwareProfile& profile) {
    gDispPci = &pci;

    size_t routed = 0;
    if (PatchUtils::routeSymbolSafe(patcher, id, "__ZN32AMDRadeonX6000_AmdRegisterAccess11hwReadReg32Ej",
                                    reinterpret_cast<mach_vm_address_t>(wrapHwReadReg32), gOrgHwReadReg32, slide, size,
                                    true)) {
        ++routed;
    }
    if (PatchUtils::routeSymbolSafe(patcher, id, "__ZN32AMDRadeonX6000_AmdRegisterAccess10writeReg32Ejj",
                                    reinterpret_cast<mach_vm_address_t>(wrapWriteReg32), gOrgWriteReg32, slide, size,
                                    true)) {
        ++routed;
    }
    if (PatchUtils::routeSymbolSafe(patcher, id, "__ZN34AMDRadeonX6000_AmdBiosParserHelper15initializeDmcuBEy",
                                    reinterpret_cast<mach_vm_address_t>(wrapInitializeDmcuB), gOrgInitializeDmcuB,
                                    slide, size, true)) {
        ++routed;
    }
    if (PatchUtils::routeSymbolSafe(patcher, id, "__ZN39AMDRadeonX6000_AmdRadeonControllerNavi211isPoweredUpEv",
                                    reinterpret_cast<mach_vm_address_t>(wrapNavi2IsPoweredUp), gOrgNavi2IsPoweredUp,
                                    slide, size, true)) {
        ++routed;
    }
    if (PatchUtils::routeSymbolSafe(patcher, id,
                                    "__ZN39AMDRadeonX6000_AmdRadeonControllerNavi219setupBootWatermarksEv",
                                    reinterpret_cast<mach_vm_address_t>(wrapSetupBootWatermarks),
                                    gOrgSetupBootWatermarks, slide, size, true)) {
        ++routed;
    }
    if (PatchUtils::routeSymbolSafe(patcher, id, "__ZN34AMDRadeonX6000_AmdRadeonController7powerUpEv",
                                    reinterpret_cast<mach_vm_address_t>(wrapControllerPowerUp), gOrgControllerPowerUp,
                                    slide, size, true)) {
        ++routed;
    }
    if (PatchUtils::routeSymbolSafe(
            patcher, id, "__ZN22AMDRadeonX6000_AmdLink10detectLinkE17AmdFbDetectReasonP18DetectedLinkStatus",
            reinterpret_cast<mach_vm_address_t>(wrapDetectLink), gOrgDetectLink, slide, size, true)) {
        ++routed;
    }
    if (PatchUtils::routeSymbolSafe(
            patcher, id, "__ZN22AMDRadeonX6000_AmdLink12trainAttemptEPK15AmdDpLinkConfigR20AmdDpTrainingResults",
            reinterpret_cast<mach_vm_address_t>(wrapTrainAttempt), gOrgTrainAttempt, slide, size, true)) {
        ++routed;
    }

    SYSLOG("TurboAPU", "Rdna2Display: routed %zu/8 AMDRadeonX6000Framebuffer display hooks", routed);

    Subsystems::Display::DisplayTopology::processFramebuffer(patcher, id, slide, size, profile);
    Subsystems::Display::Backlight::processFramebuffer(patcher, id, slide, size, profile);
}

} // namespace TurboAPU::Rdna2Gfx103
#endif
