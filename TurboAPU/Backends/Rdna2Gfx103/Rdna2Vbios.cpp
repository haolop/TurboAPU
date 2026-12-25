//
//  Rdna2Vbios.cpp
//  TurboAPU
//
//  Copyright (c) 2026 weachy.
//  SPDX-License-Identifier: BSD-3-Clause
//

#include <Backends/Rdna2Gfx103/Rdna2Regs.hpp>
#include <Backends/Rdna2Gfx103/Rdna2Vbios.hpp>
#include <string.h>

#ifdef KERNEL
#include <Headers/kern_iokit.hpp>
#include <Headers/kern_util.hpp>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/acpi/IOACPIPlatformExpert.h>
#include <libkern/c++/OSData.h>
#endif

namespace TurboAPU::Rdna2Gfx103 {

namespace {

inline constexpr size_t kVfctHeaderSize = 0x34U;
inline constexpr size_t kVfctImageHdr   = 0x18U;
inline constexpr size_t kPspTableSize   = 0x414U;
inline constexpr size_t kVramInfoSize   = 0x358U;
inline constexpr uint16_t kMdtSlotPsp   = 0x16U;
inline constexpr uint16_t kMdtSlotVram  = 0x3CU;

inline uint16_t readLe16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8U);
}

inline uint32_t readLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8U) |
           (static_cast<uint32_t>(p[2]) << 16U) | (static_cast<uint32_t>(p[3]) << 24U);
}

inline void writeLe16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFU);
    p[1] = static_cast<uint8_t>((v >> 8U) & 0xFFU);
}

inline void writeLe32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFU);
    p[1] = static_cast<uint8_t>((v >> 8U) & 0xFFU);
    p[2] = static_cast<uint8_t>((v >> 16U) & 0xFFU);
    p[3] = static_cast<uint8_t>((v >> 24U) & 0xFFU);
}

bool patchPcirDeviceId(uint8_t* rom, size_t romSize, uint16_t targetDevId) {
    if (rom == nullptr || romSize < 0x40U) {
        return false;
    }
    const uint16_t pcirOff = readLe16(rom + 0x18U);
    if (pcirOff == 0U || static_cast<size_t>(pcirOff) + 0x08U > romSize) {
        return false;
    }
    if (memcmp(rom + pcirOff, "PCIR", 4) != 0) {
        return false;
    }
    writeLe16(rom + pcirOff + 0x06U, targetDevId);
    return true;
}

} // namespace

bool extractVfctRom(const uint8_t* vfct, size_t vfctSize, uint16_t vendorId, uint16_t deviceId,
                    const uint8_t*& outRom, size_t& outRomSize) {
    outRom     = nullptr;
    outRomSize = 0;
    if (vfct == nullptr || vfctSize < kVfctHeaderSize + kVfctImageHdr) {
        return false;
    }
    if (memcmp(vfct, "VFCT", 4) != 0) {
        return false;
    }
    const uint32_t tableLen = readLe32(vfct + 0x04U);
    const size_t limit      = (tableLen >= kVfctHeaderSize && tableLen <= vfctSize) ? tableLen : vfctSize;
    size_t pos              = kVfctHeaderSize;

    while (pos + kVfctImageHdr <= limit) {
        const uint16_t entryVendor = readLe16(vfct + pos + 0x04U);
        const uint16_t entryDevice = readLe16(vfct + pos + 0x06U);
        const uint32_t imageLen    = readLe32(vfct + pos + 0x14U);
        const size_t imageOff      = pos + kVfctImageHdr;
        if (imageLen == 0U || imageOff > limit || imageLen > (limit - imageOff)) {
            break;
        }
        if (entryVendor == vendorId && entryDevice == deviceId) {
            outRom     = vfct + imageOff;
            outRomSize = imageLen;
            return true;
        }
        pos = imageOff + imageLen;
    }
    return false;
}

bool augmentRembrandtVbios(const uint8_t* srcRom, size_t srcSize, uint32_t umaSizeMb, uint32_t memBusWidthBits,
                           uint8_t* dstBuf, size_t dstCap, size_t& outSize) {
    outSize = 0;
    if (srcRom == nullptr || dstBuf == nullptr || srcSize < 0x80U) {
        return false;
    }
    if (srcRom[0] != 0x55U || srcRom[1] != 0xAAU) {
        return false;
    }

    const uint16_t romHdrOff = readLe16(srcRom + 0x48U);
    if (romHdrOff == 0U || static_cast<size_t>(romHdrOff) + 0x24U > srcSize) {
        return false;
    }
    const uint16_t mdtOff = readLe16(srcRom + romHdrOff + 0x20U);
    if (mdtOff == 0U || static_cast<size_t>(mdtOff) + kMdtSlotVram + 2U > srcSize) {
        return false;
    }

    const size_t pspOff  = (srcSize + 0x0FU) & ~0x0FU;
    const size_t vramOff = pspOff + kPspTableSize;
    const size_t rawEnd  = vramOff + kVramInfoSize;
    const size_t aligned = (rawEnd + 511U) & ~static_cast<size_t>(511U);
    if (aligned > dstCap || (aligned / 512U) > 0xFFU) {
        return false;
    }

    memset(dstBuf, 0, aligned);
    memcpy(dstBuf, srcRom, srcSize);

    // Rewrite PCI ROM device ID to Navi 23 (0x73FF) so Apple's AtomBIOS parser matches.
    patchPcirDeviceId(dstBuf, srcSize, kSpoofNavi23DeviceId);

    // Synthetic $PSP directory header v2.1 (0 entries).
    uint8_t* psp = dstBuf + pspOff;
    writeLe16(psp + 0x00U, static_cast<uint16_t>(kPspTableSize));
    psp[0x02U] = 2U;
    psp[0x03U] = 1U;
    memcpy(psp + 0x04U, "$PSP", 4);
    writeLe16(dstBuf + mdtOff + kMdtSlotPsp, static_cast<uint16_t>(pspOff));

    // Synthetic vram_info v2.6 (single UMA module marked GDDR6 = 0x70).
    uint8_t* vram = dstBuf + vramOff;
    writeLe16(vram + 0x00U, static_cast<uint16_t>(kVramInfoSize));
    vram[0x02U] = 2U;
    vram[0x03U] = 6U;
    vram[0x04U] = 1U; // num_vram_modules
    vram[0x06U] = 0x70U; // memory_type = GDDR6
    writeLe32(vram + 0x08U, umaSizeMb);
    writeLe16(vram + 0x0CU, static_cast<uint16_t>(memBusWidthBits));
    memcpy(vram + 0x10U, "RMB-UMA", 7);
    writeLe16(dstBuf + mdtOff + kMdtSlotVram, static_cast<uint16_t>(vramOff));

    // Update ROM block count (512-byte units) and legacy checksum at 0x21.
    dstBuf[0x02U] = static_cast<uint8_t>(aligned / 512U);
    dstBuf[0x21U] = 0U;
    uint8_t sum   = 0U;
    for (size_t i = 0; i < aligned; ++i) {
        sum = static_cast<uint8_t>(sum + dstBuf[i]);
    }
    dstBuf[0x21U] = static_cast<uint8_t>(0U - sum);

    outSize = aligned;
    return true;
}

#ifdef KERNEL
namespace {

IOPCIDevice* gTargetPci      = nullptr;
mach_vm_address_t gOrgRead8  = 0;
mach_vm_address_t gOrgRead16 = 0;
mach_vm_address_t gOrgRead32 = 0;

UInt8 wrapConfigRead8(IOPCIDevice* self, IOByteCount offset, UInt64 space) {
    UInt8 val = gOrgRead8 != 0 ? reinterpret_cast<UInt8 (*)(IOPCIDevice*, IOByteCount, UInt64)>(gOrgRead8)(self, offset, space)
                               : 0xFFU;
    if (self == gTargetPci && offset == WIOKit::kIOPCIConfigRevisionID) {
        return normalizeRembrandtPciRev(val);
    }
    return val;
}

UInt16 wrapConfigRead16(IOPCIDevice* self, IOByteCount offset, UInt64 space) {
    UInt16 val = gOrgRead16 != 0 ? reinterpret_cast<UInt16 (*)(IOPCIDevice*, IOByteCount, UInt64)>(gOrgRead16)(self, offset, space)
                                 : 0xFFFFU;
    if (self == gTargetPci && offset == WIOKit::kIOPCIConfigDeviceID) {
        return kSpoofNavi23DeviceId;
    }
    return val;
}

UInt32 wrapConfigRead32(IOPCIDevice* self, IOByteCount offset, UInt64 space) {
    UInt32 val = gOrgRead32 != 0 ? reinterpret_cast<UInt32 (*)(IOPCIDevice*, IOByteCount, UInt64)>(gOrgRead32)(self, offset, space)
                                 : 0xFFFFFFFFU;
    if (self == gTargetPci) {
        if (offset == WIOKit::kIOPCIConfigVendorID) {
            return (val & 0x0000FFFFU) | (static_cast<UInt32>(kSpoofNavi23DeviceId) << 16U);
        }
        if (offset == 0x08U) {
            return (val & 0xFFFFFF00U) | static_cast<UInt32>(normalizeRembrandtPciRev(static_cast<uint8_t>(val)));
        }
    }
    return val;
}

} // namespace

void Rdna2Vbios::init(KernelPatcher& patcher, const PciDevice& pci) {
    gTargetPci = pci.pciDevice();
    if (gTargetPci == nullptr) {
        SYSLOG("TurboAPU", "Rdna2Vbios: IOPCIDevice unavailable, skipping PCI spoof");
        return;
    }

    KernelPatcher::RouteRequest reqs[] = {
        {"__ZN11IOPCIDevice18extendedConfigRead8Emy", reinterpret_cast<mach_vm_address_t>(wrapConfigRead8), gOrgRead8},
        {"__ZN11IOPCIDevice19extendedConfigRead16Emy", reinterpret_cast<mach_vm_address_t>(wrapConfigRead16), gOrgRead16},
        {"__ZN11IOPCIDevice19extendedConfigRead32Emy", reinterpret_cast<mach_vm_address_t>(wrapConfigRead32), gOrgRead32},
    };
    if (!patcher.routeMultipleLong(KernelPatcher::KernelID, reqs, arrsize(reqs))) {
        SYSLOG("TurboAPU", "Rdna2Vbios: failed to route IOPCIDevice::extendedConfigRead* (%d)",
               static_cast<int>(patcher.getError()));
        patcher.clearError();
    }

    injectRuntimeVfct(pci);
}

bool Rdna2Vbios::injectRuntimeVfct(const PciDevice& pci) {
    auto* igpu = pci.igpu();
    if (igpu == nullptr) {
        return false;
    }
    auto* acpi = OSDynamicCast(IOACPIPlatformExpert, IOService::getPlatform());
    if (acpi == nullptr) {
        DBGLOG("TurboAPU", "Rdna2Vbios: IOACPIPlatformExpert unavailable");
        return false;
    }
    auto* tables = OSDynamicCast(OSDictionary, acpi->getProperty("ACPI Tables"));
    auto* vfctData = tables != nullptr ? OSDynamicCast(OSData, tables->getObject("VFCT")) : nullptr;
    if (vfctData == nullptr) {
        DBGLOG("TurboAPU", "Rdna2Vbios: ACPI VFCT table not available");
        return false;
    }
    const auto* vfctBytes = static_cast<const uint8_t*>(vfctData->getBytesNoCopy());
    const size_t vfctLen  = vfctData->getLength();
    const uint8_t* rawRom = nullptr;
    size_t rawLen         = 0;
    const bool found      = extractVfctRom(vfctBytes, vfctLen, pci.vendorId(), pci.deviceId(), rawRom, rawLen);
    if (!found || rawRom == nullptr || rawLen == 0) {
        SYSLOG("TurboAPU", "Rdna2Vbios: no VFCT entry matching %04X:%04X", pci.vendorId(), pci.deviceId());
        return false;
    }

    const uint32_t rawMemMb = pci.readReg32(kRccConfigMemsize);
    const uint32_t umaMb    = (rawMemMb != 0xFFFFFFFFU && rawMemMb >= 256U) ? rawMemMb : 2048U;
    const uint32_t busWidth = resolveUmaMemoryWidth(UmaMemoryType::Unknown, 4U);

    constexpr size_t kMaxOut = 128U * 1024U;
    auto* outBuf             = static_cast<uint8_t*>(IOMalloc(kMaxOut));
    if (outBuf == nullptr) {
        return false;
    }

    size_t outLen = 0;
    const bool ok = augmentRembrandtVbios(rawRom, rawLen, umaMb, busWidth, outBuf, kMaxOut, outLen);
    if (!ok || outLen == 0) {
        IOFree(outBuf, kMaxOut);
        SYSLOG("TurboAPU", "Rdna2Vbios: failed to augment VFCT ROM (%zu bytes)", rawLen);
        return false;
    }

    OSData* prop = OSData::withBytes(outBuf, static_cast<unsigned int>(outLen));
    IOFree(outBuf, kMaxOut);
    if (prop == nullptr) {
        return false;
    }
    igpu->setProperty("ATY,bin_image", prop);
    prop->release();
    SYSLOG("TurboAPU", "Rdna2Vbios: injected ATY,bin_image (%zu bytes, UMA=%u MB, bus=%u-bit)", outLen, umaMb, busWidth);
    return true;
}
#endif

} // namespace TurboAPU::Rdna2Gfx103
