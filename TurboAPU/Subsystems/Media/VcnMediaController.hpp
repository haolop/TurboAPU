//
//  VcnMediaController.hpp
//  TurboAPU
//
//  Copyright (c) 2026 weachy.
//  SPDX-License-Identifier: BSD-3-Clause
//

#pragma once

#include <Core/Config.hpp>
#include <Core/HardwareProfile.hpp>
#include <Core/ISubsystem.hpp>
#include <stdint.h>

#ifdef KERNEL
#include <Headers/kern_patcher.hpp>
#include <IOKit/IORegistryEntry.h>
#endif

namespace TurboAPU::Subsystems::Media {

enum CodecMask : uint8_t {
    CodecNone = 0,
    CodecAvc  = 1 << 0,
    CodecHevc = 1 << 1,
    CodecVp9  = 1 << 2,
};

/**
 * Computes enabled hardware video codec bitmask from APU VCN generation and boot-args.
 * Note: VCN 1.0 (Raven/Picasso/Raven2) is disabled by default due to hardware decode
 * instability unless overridden with -taforcevda.
 */
inline constexpr uint8_t selectCodecMask(const HardwareProfile& profile, const Config& cfg, bool hasExternalAmdGpu) {
    if (cfg.disableVda) {
        return CodecNone;
    }
    if (hasExternalAmdGpu && !cfg.forceVda) {
        return CodecNone;
    }
    if (profile.vcn == VcnVersion::Vcn10 && !cfg.forceVda) {
        return CodecNone;
    }
    if (profile.vcn == VcnVersion::None) {
        return CodecNone;
    }
    uint8_t mask = CodecAvc;
    if (!cfg.disableHevc) {
        mask |= CodecHevc;
    }
    return mask;
}

// The two shared clients have the same external method signature, but their
// hardware query and request slots differ. Never guess a provider on detach.
using StableClockFn = int32_t (*)(void* client, const void* input, void* output);

inline constexpr StableClockFn selectStableClockHandler(bool bridgeActive, bool isX5000, bool isX6000,
                                                        uint32_t x5000Bytes, uint32_t x6000Bytes,
                                                        StableClockFn x5000, StableClockFn x6000) {
    if (!bridgeActive) {
        return x6000;
    }
    if (isX5000 == isX6000) {
        return nullptr;
    }
    if (isX6000) {
        return x6000;
    }
    return x5000Bytes != 0 && x5000Bytes == x6000Bytes ? x5000 : nullptr;
}

// AMDHWChannel indices are scheduler IDs. The VCN2 engine owns three rings
// and two queue references. The encoder and its LLQ share one reference.
struct VcnQueues {
    uint32_t dec;
    uint32_t enc;

    constexpr uint32_t activeRings() const {
        return (dec ? 1U : 0U) | (enc ? 6U : 0U);
    }

    constexpr uint32_t sharedRings() const {
        return (dec > 1U ? 1U : 0U) | (enc > 1U ? 6U : 0U);
    }
};

inline bool ownsVcnRing(const void* channel, const void* const* rings, uint32_t ring) {
    return channel != nullptr && ring < 3U && rings[ring] == channel;
}

struct VcnFenceLayout {
    uint32_t frameBytes;
    uint32_t ibOffset;
    uint32_t fenceOffset;
    uint32_t fenceSlot;
    uint32_t fenceId;
    uint32_t fenceBytes;
    uint32_t stampOffset;
    uint32_t nopSlot;
    uint32_t nopId;
    uint32_t nopBytes;

    constexpr uint32_t ibWords() const {
        return (fenceOffset - ibOffset) / sizeof(uint32_t);
    }

    constexpr bool fits(uint32_t capacity) const {
        return frameBytes <= capacity && ibOffset < fenceOffset && fenceOffset < frameBytes &&
               (nopBytes == 4U || nopBytes == 8U) && (fenceOffset - ibOffset) % nopBytes == 0U &&
               fenceBytes <= frameBytes - fenceOffset && stampOffset < fenceBytes &&
               sizeof(uint32_t) <= fenceBytes - stampOffset && ((ibOffset | stampOffset) & 3U) == 0U;
    }
};

// VCN2 TTL command selectors, IDs and byte widths. Stamp offsets are
// relative to the fence. Each decode NOP occupies a register/value pair.
inline constexpr VcnFenceLayout vcnDecodeFence {
    0x100U, 0x10U, 0x48U, 2U, 0x10003U, 32U, 4U, 0U, 0x10001U, 8U};
inline constexpr VcnFenceLayout vcnEncodeFence {
    0x80U, 0U, 0x14U, 0x15U, 0x30004U, 16U, 12U, 0x12U, 0x30001U, 4U};
static_assert(vcnDecodeFence.fits(vcnDecodeFence.frameBytes) && vcnEncodeFence.fits(vcnDecodeFence.frameBytes));

// Renoir-family APUs (Renoir, Lucienne, Cezanne, Barcelo) share VCN 2.2 and
// the reused X5000HWLibs decode ring. Do not key this on the Renoir family
// enum alone: the 25G450 test unit (0x1636, revision 0xD1) is classified as
// Lucienne.
inline bool shouldClearDecodeRingOnInit(const HardwareProfile& profile, const Config& cfg,
                                        bool hasExternalAmdGpu, bool isSupportedKernel) {
    return isSupportedKernel && profile.architecture == ApuArchitecture::VegaGfx9 &&
           profile.vcn == VcnVersion::Vcn22 &&
           selectCodecMask(profile, cfg, hasExternalAmdGpu) != CodecNone;
}

// Both 32-bit stamps can wrap. Only compare the stamps of the actual queue.
inline constexpr bool shouldClearDecodeRing(bool queueMatches, bool recoveryActive, uint32_t sent, uint32_t done) {
    return queueMatches && !recoveryActive && done == sent;
}

// A decode command ring is written by the CPU and read by VCN firmware. The
// driver's queue object stores a ring pointer and geometry; never trust it
// without a kernel-space and size check. The ring is 256 x 256 B on 25G450.
inline constexpr bool canClearVcnRing(uint64_t base, uint32_t slots, uint32_t stride,
                                      uint32_t allocated) {
    const uint64_t bytes = static_cast<uint64_t>(slots) * static_cast<uint64_t>(stride);
    return base >= 0xffffff8000000000ULL && (base & 7ULL) == 0ULL &&
           slots != 0U && slots <= 0x1000U &&
           stride >= 0x20U && stride <= 0x1000U &&
           bytes <= 0x100000ULL && bytes == allocated && base <= UINT64_MAX - bytes;
}

class VcnQuotaTracker {
public:
    static constexpr uint32_t kDefaultMaxConcurrent = 4;
    static constexpr uint32_t kDefaultCooldownMs    = 2000;

    bool tryAcquire(uint64_t nowMs) {
        if (isInCooldown(nowMs) || activeSessions >= kDefaultMaxConcurrent) {
            return false;
        }
        ++activeSessions;
        lastStartMs = nowMs;
        return true;
    }

    void release() {
        if (activeSessions > 0) {
            --activeSessions;
        }
    }

    void recordFault(uint64_t nowMs) { cooldownUntilMs = nowMs + kDefaultCooldownMs; }

    bool isInCooldown(uint64_t nowMs) const { return nowMs < cooldownUntilMs; }

    static bool shouldDelayHardwareRelease(uint64_t nowMs, uint64_t lastStart, uint32_t minOnMs) {
        return nowMs >= lastStart && (nowMs - lastStart) < minOnMs;
    }

    uint32_t activeCount() const { return activeSessions; }
    uint64_t lastStart() const { return lastStartMs; }

private:
    uint32_t activeSessions {0};
    uint64_t lastStartMs {0};
    uint64_t cooldownUntilMs {0};
};

#ifdef KERNEL
class VcnMediaController {
public:
    static void processHWLibs(KernelPatcher& patcher, size_t id, mach_vm_address_t slide, size_t size,
                              const HardwareProfile& profile, bool hasExternalAmdGpu);
    static void processX5000(KernelPatcher& patcher, size_t id, mach_vm_address_t slide, size_t size,
                             const HardwareProfile& profile, bool hasExternalAmdGpu);
    static void processX6000(KernelPatcher& patcher, size_t id, mach_vm_address_t slide, size_t size,
                             const HardwareProfile& profile, bool hasExternalAmdGpu);
    static void requestX6000Load();
    static bool isVcnReady();
    static OSObject* allocVcn2Engine();
    static void publishAcceleratorProperties(IORegistryEntry* accelService);
    static void publishDiagnostics(IORegistryEntry* target);
};
#endif

} // namespace TurboAPU::Subsystems::Media
