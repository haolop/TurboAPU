//
//  Rdna2Accel.cpp
//  TurboAPU
//
//  Copyright (c) 2026 weachy.
//  SPDX-License-Identifier: BSD-3-Clause
//

#include <Backends/Rdna2Gfx103/Rdna2Accel.hpp>

#ifdef KERNEL
#include <Backends/Rdna2Gfx103/Rdna2Gfx.hpp>
#include <Backends/Rdna2Gfx103/Rdna2Regs.hpp>
#include <Backends/Rdna2Gfx103/Rdna2Smu.hpp>
#include <Core/PatchUtils.hpp>
#include <Headers/kern_util.hpp>
#include <IOKit/IOLib.h>

namespace TurboAPU::Rdna2Gfx103 {

namespace {

const PciDevice* gPci {nullptr};
uint64_t gFbPhysicalOffset {0};
volatile uint8_t gHwLibsReady {0};
volatile uint8_t gFbWaitedForHwLibs {0};

// AMDRadeonX6000 originals
mach_vm_address_t gOrgAdjustVRAMAddress {0};
mach_vm_address_t gOrgAllocateLargeBlocks {0};
mach_vm_address_t gFnAllocateNonContiguous {0};
mach_vm_address_t gOrgUpdateHWInfoClocks {0};
mach_vm_address_t gOrgPowerUpHWEngines {0};
mach_vm_address_t gOrgStartHWEngines {0};
mach_vm_address_t gOrgGetHWChannel {0};
mach_vm_address_t gOrgShouldAllocScanoutDcc {0};
mach_vm_address_t gOrgStartKIQ {0};

// AMDRadeonX6000Framebuffer originals
mach_vm_address_t gOrgPopulateDeviceInfo {0};
mach_vm_address_t gOrgPopulateXGmiConfig {0};
mach_vm_address_t gOrgCreateFbStubs {0};
mach_vm_address_t gOrgMessageAccelerator {0};

void refreshFbPhysicalOffset(const PciDevice& pci, bool logAll) {
    if (!pci.isMmioReady()) {
        return;
    }
    const uint32_t offsetReg = pci.readReg32(kGcBase0 + kGcmcVmFbLocationOffset);
    if (offsetReg != 0xFFFFFFFFU) {
        gFbPhysicalOffset = static_cast<uint64_t>(offsetReg) << 24ULL;
    }
    if (logAll) {
        const uint32_t baseReg = pci.readReg32(kGcBase0 + kGcmcVmFbLocationBase);
        const uint32_t topReg  = pci.readReg32(kGcBase0 + kGcmcVmFbLocationTop);
        SYSLOG("TurboAPU", "Rdna2Accel: GCMC_VM_FB_LOCATION BASE=0x%08X TOP=0x%08X OFFSET=0x%08X (pa=0x%llX)",
               baseReg, topReg, offsetReg, static_cast<unsigned long long>(gFbPhysicalOffset));
    }
}

uint64_t wrapAdjustVRAMAddress(void* self, uint64_t addr) {
    if (self != nullptr && gFbPhysicalOffset != 0U) {
        const auto* base          = reinterpret_cast<const uint8_t*>(self);
        const uint64_t vramMcBase = *reinterpret_cast<const uint64_t*>(base + 0x60U);
        const uint64_t blockSize  = *reinterpret_cast<const uint64_t*>(base + 0x40U);
        const uint32_t blockCount = *reinterpret_cast<const uint32_t*>(base + 0x1B8U);
        return adjustUmaVramAddress(addr, vramMcBase, blockSize * static_cast<uint64_t>(blockCount),
                                    gFbPhysicalOffset);
    }
    if (gOrgAdjustVRAMAddress != 0) {
        return reinterpret_cast<uint64_t (*)(void*, uint64_t)>(gOrgAdjustVRAMAddress)(self, addr);
    }
    return addr;
}

bool wrapAllocateLargeBlocks(void* self, void* elem, uint64_t size, uint64_t align, uint64_t minBlockSize,
                             uint32_t orig, uint32_t opType, bool onlyNonVisible) {
    bool ok = false;
    if (gOrgAllocateLargeBlocks != 0) {
        ok = reinterpret_cast<bool (*)(void*, void*, uint64_t, uint64_t, uint64_t, uint32_t, uint32_t, bool)>(
            gOrgAllocateLargeBlocks)(self, elem, size, align, minBlockSize, orig, opType, onlyNonVisible);
    }
    if (!ok && gFnAllocateNonContiguous != 0) {
        // alloclow fallback for 512 MB - 1 GB UMA carve-outs: retry non-contiguous with onlyNonVisible=false.
        ok = reinterpret_cast<bool (*)(void*, void*, uint64_t, uint64_t, uint64_t, uint64_t, bool, bool, uint32_t,
                                       uint32_t)>(gFnAllocateNonContiguous)(
            self, elem, size, align, minBlockSize, 0ULL, false, false, orig, opType);
        DBGLOG("TurboAPU", "Rdna2Accel: alloclow fallback size=0x%llX result=%d",
               static_cast<unsigned long long>(size), ok ? 1 : 0);
    }
    return ok;
}

uint32_t wrapUpdateHWInfoClocks(void* self) {
    uint32_t ret = 0U;
    if (gOrgUpdateHWInfoClocks != 0) {
        ret = reinterpret_cast<uint32_t (*)(void*)>(gOrgUpdateHWInfoClocks)(self);
    }
    DBGLOG("TurboAPU", "Rdna2Accel: updateHWInfoClocks ret=0x%X", ret);
    return ret;
}

uint32_t wrapPowerUpHWEngines(void* self) {
    uint32_t ret = 0U;
    if (gOrgPowerUpHWEngines != 0) {
        ret = reinterpret_cast<uint32_t (*)(void*)>(gOrgPowerUpHWEngines)(self);
    }
    if (ret != 0U) {
        SYSLOG("TurboAPU", "Rdna2Accel: powerUpHWEngines ret=0x%X (continuing)", ret);
    }
    return ret;
}

uint32_t wrapStartHWEngines(void* self) {
    uint32_t ret = 0U;
    if (gOrgStartHWEngines != 0) {
        ret = reinterpret_cast<uint32_t (*)(void*)>(gOrgStartHWEngines)(self);
    }
    if (ret != 0U) {
        SYSLOG("TurboAPU", "Rdna2Accel: startHWEngines ret=0x%X (continuing)", ret);
    }
    return ret;
}

void* wrapGetHWChannel(void* self, uint32_t engineType, uint32_t ringType) {
    const uint32_t clampedRing = clampSdmaRingType(engineType, ringType);
    if (gOrgGetHWChannel != 0) {
        return reinterpret_cast<void* (*)(void*, uint32_t, uint32_t)>(gOrgGetHWChannel)(self, engineType, clampedRing);
    }
    return nullptr;
}

bool wrapShouldAllocScanoutDcc(const void* self, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    (void)self;
    (void)a;
    (void)b;
    (void)c;
    (void)d;
    return false;
}

uint32_t wrapStartKIQ(void* self, uint64_t a, uint64_t b, const void* spec, uint32_t* out) {
    if (gPci != nullptr) {
        Rdna2Smu::disallowGfxOff(*gPci);
        Rdna2Gfx::mirrorShaderArrayConfig(*gPci);
        Rdna2Gfx::syncSdmaAddrConfig(*gPci);
    }
    if (gOrgStartKIQ != 0) {
        return reinterpret_cast<uint32_t (*)(void*, uint64_t, uint64_t, const void*, uint32_t*)>(gOrgStartKIQ)(
            self, a, b, spec, out);
    }
    return 0U;
}

uint32_t wrapPopulateDeviceInfo(void* self) {
    uint32_t ret = 0U;
    if (gOrgPopulateDeviceInfo != 0) {
        ret = reinterpret_cast<uint32_t (*)(void*)>(gOrgPopulateDeviceInfo)(self);
    }
    DBGLOG("TurboAPU", "Rdna2Accel: populateDeviceInfo ret=0x%X", ret);
    return ret;
}

uint32_t wrapPopulateXGmiConfig(void* self) {
    uint32_t ret = 0U;
    if (gOrgPopulateXGmiConfig != 0) {
        ret = reinterpret_cast<uint32_t (*)(void*)>(gOrgPopulateXGmiConfig)(self);
    }
    if (gPci != nullptr) {
        refreshFbPhysicalOffset(*gPci, true);
    }
    return ret;
}

uint32_t wrapCreateFbStubs(void* self, uint8_t count) {
    const uint8_t effective = clampMinFbStubCount(count);
    if (effective != count) {
        SYSLOG("TurboAPU", "Rdna2Accel: createFbStubs raised %u -> %u", count, effective);
    }
    if (gOrgCreateFbStubs != 0) {
        return reinterpret_cast<uint32_t (*)(void*, uint8_t)>(gOrgCreateFbStubs)(self, effective);
    }
    return 0U;
}

uint32_t wrapMessageAccelerator(const void* self, uint32_t reqType, void* p1, void* p2, void* p3) {
    if (__atomic_exchange_n(&gFbWaitedForHwLibs, 1U, __ATOMIC_ACQ_REL) == 0U) {
        const bool ready = Rdna2Accel::waitForHwLibsReady(500U);
        DBGLOG("TurboAPU", "Rdna2Accel: messageAccelerator HWLibs barrier ready=%d", ready ? 1 : 0);
    }
    if (gOrgMessageAccelerator != 0) {
        return reinterpret_cast<uint32_t (*)(const void*, uint32_t, void*, void*, void*)>(gOrgMessageAccelerator)(
            self, reqType, p1, p2, p3);
    }
    return 0U;
}

} // namespace

void Rdna2Accel::markHwLibsReady() {
    __atomic_store_n(&gHwLibsReady, 1U, __ATOMIC_RELEASE);
}

bool Rdna2Accel::waitForHwLibsReady(uint32_t maxMs) {
    if (__atomic_load_n(&gHwLibsReady, __ATOMIC_ACQUIRE) != 0U) {
        return true;
    }
    constexpr uint32_t kStepMs = 10U;
    uint32_t elapsed           = 0U;
    while (elapsed < maxMs) {
        IOSleep(kStepMs);
        elapsed += kStepMs;
        if (__atomic_load_n(&gHwLibsReady, __ATOMIC_ACQUIRE) != 0U) {
            return true;
        }
    }
    return false;
}

void Rdna2Accel::processX6000(KernelPatcher& patcher, size_t id, mach_vm_address_t slide, size_t size,
                              const PciDevice& pci) {
    gPci = &pci;
    refreshFbPhysicalOffset(pci, false);

    gFnAllocateNonContiguous = PatchUtils::solveSymbolSafe(
        patcher, id,
        "__ZN26AMDRadeonX6000_AMDHWMemory21allocateNonContiguousEP16AMDMemoryElementyyyybby15_eOP_ORIGINATOR9_eOP_TYPE");

    size_t routed = 0;
    if (PatchUtils::routeSymbolSafe(patcher, id, "__ZN26AMDRadeonX6000_AMDHWMemory17adjustVRAMAddressEy",
                                    reinterpret_cast<mach_vm_address_t>(wrapAdjustVRAMAddress),
                                    gOrgAdjustVRAMAddress, slide, size, true)) {
        ++routed;
    }
    if (PatchUtils::routeSymbolSafe(
            patcher, id,
            "__ZN26AMDRadeonX6000_AMDHWMemory19allocateLargeBlocksEP16AMDMemoryElementyyy15_eOP_ORIGINATOR9_eOP_TYPEb",
            reinterpret_cast<mach_vm_address_t>(wrapAllocateLargeBlocks), gOrgAllocateLargeBlocks, slide, size, true)) {
        ++routed;
    }
    if (PatchUtils::routeSymbolSafe(patcher, id, "__ZN26AMDRadeonX6000_AMDHardware18updateHWInfoClocksEv",
                                    reinterpret_cast<mach_vm_address_t>(wrapUpdateHWInfoClocks),
                                    gOrgUpdateHWInfoClocks, slide, size, true)) {
        ++routed;
    }
    if (PatchUtils::routeSymbolSafe(patcher, id, "__ZN26AMDRadeonX6000_AMDHardware16powerUpHWEnginesEv",
                                    reinterpret_cast<mach_vm_address_t>(wrapPowerUpHWEngines),
                                    gOrgPowerUpHWEngines, slide, size, true)) {
        ++routed;
    }
    if (PatchUtils::routeSymbolSafe(patcher, id, "__ZN26AMDRadeonX6000_AMDHardware14startHWEnginesEv",
                                    reinterpret_cast<mach_vm_address_t>(wrapStartHWEngines),
                                    gOrgStartHWEngines, slide, size, true)) {
        ++routed;
    }
    if (PatchUtils::routeSymbolSafe(
            patcher, id,
            "__ZN26AMDRadeonX6000_AMDHardware12getHWChannelE20_eAMD_HW_ENGINE_TYPE18_eAMD_HW_RING_TYPE",
            reinterpret_cast<mach_vm_address_t>(wrapGetHWChannel), gOrgGetHWChannel, slide, size, true)) {
        ++routed;
    }
    if (PatchUtils::routeSymbolSafe(
            patcher, id, "__ZNK36AMDRadeonX6000_AMDAccelResourceAddr221shouldAllocScanoutDccEjjjj",
            reinterpret_cast<mach_vm_address_t>(wrapShouldAllocScanoutDcc), gOrgShouldAllocScanoutDcc, slide, size,
            true)) {
        ++routed;
    }
    if (PatchUtils::routeSymbolSafe(
            patcher, id, "__ZN35AMDRadeonX6000_AMDGFX10KIQHWChannel8startKIQEyyPK18AMD_PM4_QUEUE_SPECPj",
            reinterpret_cast<mach_vm_address_t>(wrapStartKIQ), gOrgStartKIQ, slide, size, true)) {
        ++routed;
    }

    SYSLOG("TurboAPU", "Rdna2Accel: routed %zu/8 AMDRadeonX6000 hooks (allocNonContig=%d)", routed,
           gFnAllocateNonContiguous != 0 ? 1 : 0);
}

void Rdna2Accel::processX6000Fb(KernelPatcher& patcher, size_t id, mach_vm_address_t slide, size_t size,
                                const PciDevice& pci) {
    gPci = &pci;

    size_t routed = 0;
    if (PatchUtils::routeSymbolSafe(patcher, id, "__ZN31AMDRadeonX6000_AmdAsicInfoNavi218populateDeviceInfoEv",
                                    reinterpret_cast<mach_vm_address_t>(wrapPopulateDeviceInfo),
                                    gOrgPopulateDeviceInfo, slide, size, true)) {
        ++routed;
    }
    if (PatchUtils::routeSymbolSafe(patcher, id, "__ZN31AMDRadeonX6000_AmdAsicInfoNavi218populateXGmiConfigEv",
                                    reinterpret_cast<mach_vm_address_t>(wrapPopulateXGmiConfig),
                                    gOrgPopulateXGmiConfig, slide, size, true)) {
        ++routed;
    }
    if (PatchUtils::routeSymbolSafe(patcher, id, "__ZN34AMDRadeonX6000_AmdRadeonController13createFbStubsEh",
                                    reinterpret_cast<mach_vm_address_t>(wrapCreateFbStubs), gOrgCreateFbStubs, slide,
                                    size, true)) {
        ++routed;
    }
    if (PatchUtils::routeSymbolSafe(
            patcher, id,
            "__ZNK34AMDRadeonX6000_AmdRadeonController18messageAcceleratorE25_eAMDAccelIOFBRequestTypePvS1_S1_",
            reinterpret_cast<mach_vm_address_t>(wrapMessageAccelerator), gOrgMessageAccelerator, slide, size, true)) {
        ++routed;
    }

    SYSLOG("TurboAPU", "Rdna2Accel: routed %zu/4 AMDRadeonX6000Framebuffer hooks", routed);
}

} // namespace TurboAPU::Rdna2Gfx103
#endif
