//
//  Rdna2Firmware.hpp
//  TurboAPU
//
//  Copyright (c) 2026 weachy.
//  SPDX-License-Identifier: BSD-3-Clause
//

#pragma once

#include <Core/HardwareProfile.hpp>
#include <stddef.h>
#include <stdint.h>

#ifdef KERNEL
#include <Headers/kern_patcher.hpp>
#endif

namespace TurboAPU::Rdna2Gfx103 {

struct FirmwareSlice {
    const uint8_t* data {nullptr};
    size_t size {0};

    bool valid() const { return data != nullptr && size > 0; }
};

struct RlcSlices {
    FirmwareSlice ucode {};
    FirmwareSlice srlistCntl {};
    FirmwareSlice srlistGpm {};
    FirmwareSlice srlistSrm {};
    FirmwareSlice rlcIram {};
    FirmwareSlice rlcDram {};

    bool valid() const {
        return ucode.valid() && srlistCntl.valid() && srlistGpm.valid() && srlistSrm.valid() &&
               rlcIram.valid() && rlcDram.valid();
    }
};

struct RembrandtFirmwareBundle {
    FirmwareSlice ce {};
    FirmwareSlice me {};
    FirmwareSlice pfp {};
    FirmwareSlice mec {};
    FirmwareSlice mecJt {};
    RlcSlices rlc {};
    FirmwareSlice sdma {};
    FirmwareSlice toc {};
    FirmwareSlice dmcub {};
    FirmwareSlice vcn {};

    bool valid() const {
        return ce.valid() && me.valid() && pfp.valid() && mec.valid() && mecJt.valid() &&
               rlc.valid() && sdma.valid() && toc.valid() && dmcub.valid() && vcn.valid();
    }
};

constexpr bool shouldSkipPspFwType(uint32_t fwType) {
    return fwType == 30U || fwType == 31U || fwType == 32U;
}

constexpr uint32_t remapGcHwVersion(uint32_t ver) {
    return (ver == 0x000A0303U) ? 0x000A0304U : ver;
}

FirmwareSlice sliceCommonFirmware(const uint8_t* blob, size_t blobSize);
bool sliceGfxFirmware(const uint8_t* blob, size_t blobSize, FirmwareSlice& outUcode, FirmwareSlice& outJt);
bool sliceRlcV22Firmware(const uint8_t* blob, size_t blobSize, RlcSlices& out);
FirmwareSlice sliceDmcubFirmware(const uint8_t* blob, size_t blobSize);
bool sliceRembrandtFirmware(const HardwareProfile& profile, RembrandtFirmwareBundle& out);

#ifdef KERNEL
class Rdna2Firmware {
public:
    static void processHwLibs(KernelPatcher& patcher, size_t id, mach_vm_address_t slide, size_t size,
                              const RembrandtFirmwareBundle& fw);
};
#endif

} // namespace TurboAPU::Rdna2Gfx103
