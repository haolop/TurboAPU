//
//  VcnMediaController.cpp
//  TurboAPU
//
//  Copyright (c) 2026 weachy.
//  SPDX-License-Identifier: BSD-3-Clause
//

#include <Subsystems/Media/VcnMediaController.hpp>
#include <Core/Config.hpp>
#include <Core/PatchUtils.hpp>
#include <Core/PatternMatch.hpp>
#include <Headers/kern_mach.hpp>
#include <Headers/kern_util.hpp>
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <kern/task.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <string.h>
#include <sys/sysctl.h>

SYSCTL_DECL(_debug);

namespace TurboAPU::Subsystems::Media {

namespace {

const char* gMediaStatus {"unknown"};

bool gVcnRequested {false};
bool gX5000Ready {false};
bool gX6000Ready {false};
bool gX6000LoadAttempted {false};
bool gVcn2Allocated {false};

const OSMetaClass* gVcn2EngineMC {nullptr};
const OSMetaClass* gX6000SharedMC {nullptr};
const OSMetaClass* gX5000ClientMC {nullptr};
const OSMetaClass* gX6000ClientMC {nullptr};

struct MetaClassPair {
    const OSMetaClass* x5000;
    const OSMetaClass* x6000;
};
MetaClassPair gMetaPairs[4] {};

using NewVideoContextFn = void* (*)(void*);
using NewObjFn = void* (*)();
using SafeMetaCastFn = OSMetaClassBase* (*)(const OSMetaClassBase*, const OSMetaClass*);
using ClientLifecycleFn = bool (*)(void*, void*);
using ClientStopFn = void (*)(void*, void*);
using SurfaceCopyFn = uint64_t (*)(void*, void*, uint64_t, void*);
using CreateSmlFn = void* (*)(uint32_t);
using NotifyGfxAccessFn = void (*)(void*);
using InitVmInvalidateFn = void (*)(void*);
using ResetAndReplayFn = uint32_t (*)(void*);
using VcnQueueOpFn = bool (*)(void*, uint32_t);
using VcnBoolFn = bool (*)(void*);
using CommitIcbFn = uint32_t (*)(void*, void*);
using EngineResetFn = bool (*)(void*, uint32_t, uint32_t*);
using HwInitRingFn = uint32_t (*)(void*);

struct VmFaultInfo {
    uint64_t address;
    uint32_t vmid;
    uint32_t access;
    uint32_t client;
    uint32_t status;
};
static_assert(sizeof(VmFaultInfo) == 0x18U && offsetof(VmFaultInfo, status) == 0x14U, "VmFaultInfo ABI");

using GetVmFaultInfoFn = bool (*)(void*, uint32_t, VmFaultInfo*);
using ClearVmFaultFn = void (*)(void*, uint32_t);

NewVideoContextFn gOrgX5000NewVideoContext {nullptr};
NewVideoContextFn gX6000NewVideoContext {nullptr};
NewObjFn gOrgNewShared {nullptr};
NewObjFn gOrgNewClient {nullptr};
SafeMetaCastFn gOrgSafeMetaCast {nullptr};
ClientLifecycleFn gX5000ClientStart {nullptr};
ClientLifecycleFn gOrgX6000ClientStart {nullptr};
ClientStopFn gX5000ClientStop {nullptr};
ClientStopFn gOrgX6000ClientStop {nullptr};
StableClockFn gX5000StableClock {nullptr};
mach_vm_address_t gOrgX6000StableClock {0};
SurfaceCopyFn gX5000SurfaceCopy {nullptr};
SurfaceCopyFn gOrgX6000SurfaceCopy {nullptr};
CreateSmlFn gOrgCreateSml5000 {nullptr};
CreateSmlFn gX6000CreateSml {nullptr};
NotifyGfxAccessFn gX5000NotifyGfxAccess {nullptr};
InitVmInvalidateFn gOrgInitVmInvalidate {nullptr};
ResetAndReplayFn gOrgResetAndReplay {nullptr};
ResetAndReplayFn gOrgX6000ResetAndReplay {nullptr};
VcnQueueOpFn gVcnStopQueue {nullptr};
VcnQueueOpFn gVcnStartQueue {nullptr};
VcnBoolFn gVcnEnableTimestampIrq {nullptr};
CommitIcbFn gOrgCommitVcn2Dec {nullptr};
CommitIcbFn gOrgCommitVcn2Enc {nullptr};
EngineResetFn gOrgEngineReset {nullptr};
HwInitRingFn gOrgHwInitRing {nullptr};
HwInitRingFn gOrgHwResetRing {nullptr};
VcnQueueOpFn gVcnInitHardware {nullptr};
VcnQueueOpFn gVcnReleaseHardware {nullptr};
GetVmFaultInfoFn gFnGetVmFaultInfo {nullptr};
ClearVmFaultFn gFnClearVmFault {nullptr};
void* gVcnHwObj {nullptr};
void* gVcn2EngineObj {nullptr};
bool gDecodeChannelLayoutVerified {false};
bool gEngineResetting {false};
thread_t gReplayOwner {nullptr};
uint32_t gVcnRecoveryEpoch {0U};

uint32_t gMmhubMmioApplied {0U};
uint32_t gMmhubSdmaApplied {0U};
uint32_t gGroupResets {0U};
uint32_t gFenceReplays {0U};
uint32_t gX6000VtableFixed {0U};
uint32_t gVideoCmdGuarded {0U};
uint32_t gVcnFaultsCleared {0U};
uint32_t gVcnEngineResets {0U};
uint32_t gVcnRingClears {0U};
uint32_t gVcnResetRingClears {0U};

// IORegistry contains a startup snapshot. Expose the existing counters by
// reference so monitoring does not allocate or publish from a reset handler.
SYSCTL_NODE(_debug, OID_AUTO, turboapu_vcn, CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, "TurboAPU VCN recovery");
SYSCTL_UINT(_debug_turboapu_vcn, OID_AUTO, engine_resets, CTLFLAG_RD | CTLFLAG_LOCKED, &gVcnEngineResets, 0,
            "VCN engine reset attempts");
SYSCTL_UINT(_debug_turboapu_vcn, OID_AUTO, group_resets, CTLFLAG_RD | CTLFLAG_LOCKED, &gGroupResets, 0,
            "VCN channel group resets");
SYSCTL_UINT(_debug_turboapu_vcn, OID_AUTO, fence_replays, CTLFLAG_RD | CTLFLAG_LOCKED, &gFenceReplays, 0,
            "VCN fence-only replay submissions");
SYSCTL_UINT(_debug_turboapu_vcn, OID_AUTO, faults_cleared, CTLFLAG_RD | CTLFLAG_LOCKED, &gVcnFaultsCleared, 0,
            "Matching MMHUB faults cleared during VCN recovery");
SYSCTL_UINT(_debug_turboapu_vcn, OID_AUTO, ring_clears, CTLFLAG_RD | CTLFLAG_LOCKED, &gVcnRingClears, 0,
            "Decode command rings cleared after hardware ring initialization");
SYSCTL_UINT(_debug_turboapu_vcn, OID_AUTO, reset_ring_clears, CTLFLAG_RD | CTLFLAG_LOCKED, &gVcnResetRingClears, 0,
            "Decode command rings cleared before hardware ring reset");

void registerRecoveryCounters() {
    static bool registered = false;
    if (__atomic_exchange_n(&registered, true, __ATOMIC_ACQ_REL)) { return; }
    sysctl_register_oid(&sysctl__debug_turboapu_vcn);
    sysctl_register_oid(&sysctl__debug_turboapu_vcn_engine_resets);
    sysctl_register_oid(&sysctl__debug_turboapu_vcn_group_resets);
    sysctl_register_oid(&sysctl__debug_turboapu_vcn_fence_replays);
    sysctl_register_oid(&sysctl__debug_turboapu_vcn_faults_cleared);
    sysctl_register_oid(&sysctl__debug_turboapu_vcn_ring_clears);
    sysctl_register_oid(&sysctl__debug_turboapu_vcn_reset_ring_clears);
}

bool patchHwVtableSlot(KernelPatcher& patcher, size_t id, const char* symbol, uint32_t oldDisp, uint32_t newDisp,
                       size_t expectedHits = 1U, size_t scanLimit = 0x200U) {
    const mach_vm_address_t fnAddr = patcher.solveSymbol(id, symbol);
    if (fnAddr == 0) {
        patcher.clearError();
        DBGLOG("TurboAPU", "VCN: missing %s for vtable alignment", symbol);
        return false;
    }
    auto* fnBytes     = reinterpret_cast<uint8_t*>(fnAddr);
    size_t hitOffsets[8] {};
    size_t hitCount   = 0U;
    for (size_t i = 2; i + sizeof(uint32_t) <= scanLimit; ++i) {
        if (fnBytes[i - 2U] == 0xFFU && ((fnBytes[i - 1U] & 0xF0U) == 0x90U || (fnBytes[i - 1U] & 0xF0U) == 0x50U)) {
            uint32_t disp = 0U;
            memcpy(&disp, fnBytes + i, sizeof(disp));
            if (disp == oldDisp) {
                if (hitCount < arrsize(hitOffsets)) {
                    hitOffsets[hitCount] = i;
                }
                ++hitCount;
            }
        }
    }
    if (hitCount != expectedHits) {
        DBGLOG("TurboAPU", "VCN: 0x%x vtable call count=%zu (expected=%zu) in %s", oldDisp, hitCount, expectedHits,
               symbol);
        return false;
    }
    if (MachInfo::setKernelWriting(true, KernelPatcher::kernelWriteLock) != KERN_SUCCESS) {
        return false;
    }
    for (size_t k = 0; k < hitCount; ++k) {
        memcpy(fnBytes + hitOffsets[k], &newDisp, sizeof(newDisp));
    }
    MachInfo::setKernelWriting(false, KernelPatcher::kernelWriteLock);
    __atomic_fetch_add(&gX6000VtableFixed, static_cast<uint32_t>(hitCount), __ATOMIC_RELAXED);
    return true;
}

// CPU MMIO MMHUB REQ readback barrier in AMDGFX9VMM::programAndInvalidateVM:
//   83 38 00       cmp dword ptr [rax], 0
//   75 ??          jne +0x0F / +0x10 (skips readReg32(REQ) when hubType != 0)
//   8B 75 B8       mov esi, dword ptr [rbp - 0x48]
// Patching `75 ??` -> `90 90` restores the posted-write readback for MMHUB.
const uint8_t kMmhubMmioPattern[] = {0x83, 0x38, 0x00, 0x75, 0x00, 0x8B, 0x75, 0xB8};
const uint8_t kMmhubMmioMask[]    = {0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0xFF, 0xFF, 0xFF};

constexpr uint32_t kVcnChannelDec = 8U;
constexpr uint32_t kVcnChannelEnc = 9U;

constexpr size_t kHwEngineVcn0Offset = 0x3F8U; // 0x3B8 + 8 * 8 (kAMDHWEngineTypeVCN0)
constexpr size_t kAccelHwOffset = 0x5C8U;      // AMDAccelChannel::m_pHW (+0x18 is AMDGraphicsAccelerator*)
constexpr size_t kAccelHwChannelOffset = 0xE8U;
constexpr size_t kHwChannelRingOffset = 0x18U;
constexpr size_t kHwChannelSentOffset = 0x80U;
constexpr size_t kHwChannelDoneOffset = 0x84U;
constexpr size_t kVcnEngineChannelsOffset = 0xC0U;
constexpr size_t kVcnChannelInstanceOffset = 0x138U;
constexpr size_t kVcnChannelTtlOffset = 0x140U;
constexpr size_t kVcnChannelNopWordsOffset = 0x14CU;
constexpr size_t kVcnChannelQueueOffset = 0x150U;
constexpr size_t kVcnEngineTtlOffset = 0x250U;
constexpr size_t kVcnEngineInstanceOffset = 0x25CU;
constexpr size_t kTtlDecodeHandleOffset = 0x978U;
constexpr size_t kVcnHandleQueueOffset = 0x8U;
constexpr uint32_t kVcnClient = 9U;
constexpr size_t kVcnQueueIndexOffset = 0x50U;

constexpr size_t kVcnEngineDecUsersOff = 0x2B8U;
constexpr size_t kVcnEngineEncUsersOff = 0x2BCU;

constexpr size_t kSdmaGfxHubPollOff = 0x440U;
constexpr size_t kSdmaGfxHubAckOff = 0x458U;
constexpr size_t kSdmaMmHubPollOff = 0x640U;
constexpr size_t kSdmaMmHubAckOff = 0x658U;
constexpr size_t kSdmaPollPacketBytes = 24U; // 6 DWORDs
constexpr uint32_t kSdmaOpPollRegMemAlways = 0x00000008U;
constexpr uint32_t kSdmaOpPollRegMemEqual = 0x30000008U;
constexpr uint32_t kSdmaOpNop = 0x00050000U;

struct SubmitCmdBufInfoHeader {
    uint32_t flags;
    uint32_t pad04;
    uint64_t unk08;
    uint64_t unk10;
    uint32_t timestamp;
    uint32_t pad1C[12];
    uint32_t ibSize;
};
static_assert(offsetof(SubmitCmdBufInfoHeader, timestamp) == 0x18U, "timestamp offset mismatch");
static_assert(offsetof(SubmitCmdBufInfoHeader, ibSize) == 0x4CU, "ibSize offset mismatch");

void patchMmhubMmioBarrier(KernelPatcher& patcher, size_t id) {
    const mach_vm_address_t fnAddr = patcher.solveSymbol(
        id, "__ZN25AMDRadeonX5000_AMDGFX9VMM22programAndInvalidateVMEPK22AMD_VM_INVALIDATE_INFO");
    if (fnAddr == 0) {
        patcher.clearError();
        DBGLOG("TurboAPU", "VCN: programAndInvalidateVM symbol not found, skipping MMHUB MMIO barrier");
        return;
    }

    auto* fnBytes = reinterpret_cast<uint8_t*>(fnAddr);
    constexpr size_t kScanLimit = 0x1A0U;
    size_t matchOff = SIZE_MAX;
    for (size_t i = 0; i + sizeof(kMmhubMmioPattern) <= kScanLimit; ++i) {
        bool matched = true;
        for (size_t j = 0; j < sizeof(kMmhubMmioPattern); ++j) {
            if ((fnBytes[i + j] & kMmhubMmioMask[j]) != (kMmhubMmioPattern[j] & kMmhubMmioMask[j])) {
                matched = false;
                break;
            }
        }
        if (matched) {
            if (matchOff != SIZE_MAX) {
                DBGLOG("TurboAPU", "VCN: ambiguous MMHUB MMIO pattern in programAndInvalidateVM, skipping");
                return;
            }
            matchOff = i;
        }
    }
    if (matchOff == SIZE_MAX) {
        DBGLOG("TurboAPU", "VCN: MMHUB MMIO pattern not found in programAndInvalidateVM, skipping");
        return;
    }

    if (MachInfo::setKernelWriting(true, KernelPatcher::kernelWriteLock) == KERN_SUCCESS) {
        fnBytes[matchOff + 3U] = 0x90U;
        fnBytes[matchOff + 4U] = 0x90U;
        MachInfo::setKernelWriting(false, KernelPatcher::kernelWriteLock);
        __atomic_fetch_add(&gMmhubMmioApplied, 1U, __ATOMIC_RELAXED);
        DBGLOG("TurboAPU", "VCN: patched MMHUB MMIO REQ readback barrier (+0x%zx)", matchOff + 3U);
    }
}

void wrapInitializeVMInvalidateFrame(void* self) {
    if (gOrgInitVmInvalidate != nullptr) {
        gOrgInitVmInvalidate(self);
    }
    if (self == nullptr) {
        return;
    }

    const auto base = reinterpret_cast<uintptr_t>(self);
    const uint32_t gfxPoll = *reinterpret_cast<const uint32_t*>(base + kSdmaGfxHubPollOff);
    const uint32_t gfxAck  = *reinterpret_cast<const uint32_t*>(base + kSdmaGfxHubAckOff);
    const uint32_t mmPoll  = *reinterpret_cast<const uint32_t*>(base + kSdmaMmHubPollOff);
    const uint32_t mmAck   = *reinterpret_cast<const uint32_t*>(base + kSdmaMmHubAckOff);
    if (gfxPoll != kSdmaOpPollRegMemAlways || gfxAck != kSdmaOpPollRegMemEqual ||
        mmPoll != kSdmaOpNop || mmAck != kSdmaOpPollRegMemEqual) {
        DBGLOG("TurboAPU", "VCN: SDMA VMInvalidate template mismatch (gfx=0x%x/0x%x mm=0x%x/0x%x), skipping",
               gfxPoll, gfxAck, mmPoll, mmAck);
        return;
    }

    const uint32_t gfxReqReg = *reinterpret_cast<const uint32_t*>(base + kSdmaGfxHubPollOff + 4U);
    const uint32_t gfxAckReg = *reinterpret_cast<const uint32_t*>(base + kSdmaGfxHubAckOff + 4U);
    const uint32_t mmAckReg  = *reinterpret_cast<const uint32_t*>(base + kSdmaMmHubAckOff + 4U);
    if (gfxAckReg <= gfxReqReg) {
        return;
    }
    const uint32_t ackReqDelta = gfxAckReg - gfxReqReg;
    if (ackReqDelta == 0U || ackReqDelta > 0x80U || mmAckReg <= ackReqDelta) {
        return;
    }

    memcpy(reinterpret_cast<void*>(base + kSdmaMmHubPollOff),
           reinterpret_cast<const void*>(base + kSdmaGfxHubPollOff), kSdmaPollPacketBytes);
    *reinterpret_cast<uint32_t*>(base + kSdmaMmHubPollOff + 4U) = mmAckReg - ackReqDelta;
    __atomic_fetch_add(&gMmhubSdmaApplied, 1U, __ATOMIC_RELAXED);
    DBGLOG("TurboAPU", "VCN: installed SDMA0 MMHUB REQ readback barrier (reg=0x%x)", mmAckReg - ackReqDelta);
}

bool isVcnBridgeActive() {
    return VcnMediaController::isVcnReady() && __atomic_load_n(&gVcn2Allocated, __ATOMIC_ACQUIRE);
}

OSMetaClassBase* wrapSafeMetaCast(const OSMetaClassBase* object, const OSMetaClass* target) {
    OSMetaClassBase* result = gOrgSafeMetaCast != nullptr ? gOrgSafeMetaCast(object, target) : nullptr;
    if (result != nullptr || object == nullptr || target == nullptr || !VcnMediaController::isVcnReady()) {
        return result;
    }
    for (const auto& pair : gMetaPairs) {
        const OSMetaClass* alt = target == pair.x5000 ? pair.x6000 : (target == pair.x6000 ? pair.x5000 : nullptr);
        if (alt == nullptr) {
            continue;
        }
        result = gOrgSafeMetaCast(object, alt);
        if (result != nullptr && result->getMetaClass()->getClassSize() >= target->getClassSize()) {
            return result;
        }
    }
    return nullptr;
}

template <typename Fn, typename... Args>
inline auto dispatchBridge(Fn primary, Fn fallback, Args... args) -> decltype(primary(args...)) {
    const Fn target = (isVcnBridgeActive() && primary != nullptr) ? primary : fallback;
    if (target == nullptr) {
        using Ret = decltype(primary(args...));
        if constexpr (!__is_same(Ret, void)) {
            return Ret{};
        } else {
            return;
        }
    }
    return target(args...);
}

inline void* allocOrFallback(const OSMetaClass* mc, NewObjFn fallback) {
    if (isVcnBridgeActive() && mc != nullptr) {
        return mc->alloc();
    }
    return fallback != nullptr ? fallback() : nullptr;
}

void* wrapNewShared() {
    return allocOrFallback(gX6000SharedMC, gOrgNewShared);
}

void* wrapNewSharedUserClient() {
    return allocOrFallback(gX6000ClientMC, gOrgNewClient);
}

bool wrapClientStart(void* self, void* provider) {
    return dispatchBridge(gX5000ClientStart, gOrgX6000ClientStart, self, provider);
}

void wrapClientStop(void* self, void* provider) {
    dispatchBridge(gX5000ClientStop, gOrgX6000ClientStop, self, provider);
}

// A shared client borrowed from X6000 still targets the X5000 hardware.
// Route the entire method so all queries, changes and cleanup use one ABI.
// Use the original cast: wrapSafeMetaCast deliberately aliases both families.
IOReturn wrapSetStableClockMode(void* self, const void* input, void* output) {
    if (self == nullptr || input == nullptr || output == nullptr) {
        return kIOReturnBadArgument;
    }
    const bool active = isVcnBridgeActive();
    auto* provider = active ? static_cast<IORegistryEntry*>(self)->copyParentEntry(gIOServicePlane) : nullptr;
    const auto& accel = gMetaPairs[0];
    const bool canIdentify = provider != nullptr && gOrgSafeMetaCast != nullptr &&
                             accel.x5000 != nullptr && accel.x6000 != nullptr;
    const bool isX5000 = canIdentify && gOrgSafeMetaCast(provider, accel.x5000) != nullptr;
    const bool isX6000 = canIdentify && gOrgSafeMetaCast(provider, accel.x6000) != nullptr;
    const auto handler = selectStableClockHandler(
        active, isX5000, isX6000, isX5000 && gX5000ClientMC ? gX5000ClientMC->getClassSize() : 0U,
        isX5000 && gX6000ClientMC ? gX6000ClientMC->getClassSize() : 0U, gX5000StableClock,
        reinterpret_cast<StableClockFn>(gOrgX6000StableClock));
    const IOReturn result = handler != nullptr ? handler(self, input, output) : kIOReturnUnsupported;
    if (provider != nullptr) {
        provider->release();
    }
    return result;
}

uint64_t wrapSurfaceCopy(void* self, void* input, uint64_t size, void* event) {
    return dispatchBridge(gX5000SurfaceCopy, gOrgX6000SurfaceCopy, self, input, size, event);
}

void* wrapCreateSmlInterface(uint32_t configuration) {
    // AMDRadeonX5000::createSMLInterface tests 0xFFF8FFFF; X6000 tests 0xFFC0FFFF.
    constexpr uint32_t kX5000GfxSmlMask = 0xFFF8FFFFU;
    if (VcnMediaController::isVcnReady() && gX6000CreateSml != nullptr && (configuration & kX5000GfxSmlMask) != 0U) {
        return gX6000CreateSml(configuration | 1U);
    }
    return gOrgCreateSml5000 != nullptr ? gOrgCreateSml5000(configuration) : nullptr;
}

void* wrapX5000NewVideoContext(void* self) {
    return dispatchBridge(gX6000NewVideoContext, gOrgX5000NewVideoContext, self);
}

bool isApuVcnChannel(const void* channel) {
    const auto engine = reinterpret_cast<uintptr_t>(__atomic_load_n(&gVcn2EngineObj, __ATOMIC_ACQUIRE));
    if (engine == 0 || channel == nullptr) {
        return false;
    }
    // AMDHWChannel::vtable[0x120] returns the scheduler index (12 for
    // VCN0Dec on Renoir). The engine's channel table is indexed by ring.
    const auto ring = *reinterpret_cast<const uint32_t*>(reinterpret_cast<uintptr_t>(channel) + kHwChannelRingOffset);
    const auto* channels = reinterpret_cast<const void* const*>(engine + kVcnEngineChannelsOffset);
    return ownsVcnRing(channel, channels, ring);
}

void* vmmFromHw(void* hw) {
    if (hw == nullptr) {
        return nullptr;
    }
    return *reinterpret_cast<void* const*>(reinterpret_cast<uintptr_t>(hw) + 0x388U);
}

bool matchVideoCompletion(const uint8_t* code) {
    static constexpr uint8_t kPat[48] = {
        0x41, 0x89, 0x96, 0xD0, 0x11, 0x00, 0x00,
        0x48, 0x8B, 0x85, 0x00, 0xFF, 0xFF, 0xFF,
        0x8B, 0x4D, 0x00,
        0x89, 0x08,
        0x41, 0xC7, 0x86, 0x44, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x48, 0x81, 0xC4, 0x00, 0x03, 0x00, 0x00,
        0x5B, 0x41, 0x5C, 0x41, 0x5D, 0x41, 0x5E, 0x41, 0x5F, 0x5D, 0xC3,
    };
    static constexpr uint8_t kMask[48] = {
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
        0xFF, 0xFF, 0xFF, 0x00, 0xFF, 0xFF, 0xFF,
        0xFF, 0xFF, 0x00,
        0xFF, 0xFF,
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
        0xFF, 0xFF, 0xFF, 0x00, 0xFF, 0xFF, 0xFF,
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    };
    for (size_t i = 0; i < sizeof(kPat); ++i) {
        if ((code[i] & kMask[i]) != kPat[i]) {
            return false;
        }
    }
    return true;
}

bool installVideoCommandGuard(KernelPatcher& patcher, size_t id, mach_vm_address_t slide, size_t size,
                              const char* processSym, const char* fetchSym) {
    const mach_vm_address_t process = patcher.solveSymbol(id, processSym, slide, size);
    const mach_vm_address_t fetch   = patcher.solveSymbol(id, fetchSym, slide, size);
    if (process == 0 || fetch == 0) {
        patcher.clearError();
        return false;
    }
    if (process < slide || process - slide >= size) {
        return false;
    }
    const size_t avail  = size - static_cast<size_t>(process - slide);
    const size_t length = avail < 0x580U ? avail : 0x580U;
    auto* code          = reinterpret_cast<uint8_t*>(process);
    if (length < 0x60U) {
        return false;
    }

    static constexpr uint8_t kInitErr[10] = {0xC7, 0x87, 0x44, 0x06, 0x00, 0x00, 0xFA, 0xFF, 0xFF, 0xFF};
    bool hasInitErr                       = false;
    for (size_t i = 0x20U; i + sizeof(kInitErr) <= 0x60U; ++i) {
        if (memcmp(code + i, kInitErr, sizeof(kInitErr)) == 0) {
            hasInitErr = true;
            break;
        }
    }
    if (!hasInitErr) {
        return false;
    }

    size_t success = 0U;
    for (size_t i = 0x180U; i + 48U <= length; ++i) {
        if (matchVideoCompletion(code + i)) {
            if (success != 0U) {
                return false;
            }
            success = i;
        }
    }
    if (success == 0U) {
        return false;
    }
    const size_t failure = success + 30U;

    size_t branch = 0U;
    for (size_t i = 0x48U; i + 16U <= length && i < 0x280U; ++i) {
        if (code[i] != 0xE8U) {
            continue;
        }
        int32_t callRel = 0;
        memcpy(&callRel, code + i + 1U, sizeof(callRel));
        const mach_vm_address_t target = process + i + 5U + static_cast<mach_vm_address_t>(static_cast<int64_t>(callRel));
        if (target != fetch) {
            continue;
        }
        if (code[i + 5U] != 0x8BU || code[i + 6U] != 0x55U || code[i + 8U] != 0x84U || code[i + 9U] != 0xC0U ||
            code[i + 10U] != 0x0FU || code[i + 11U] != 0x84U || branch != 0U) {
            return false;
        }
        branch = i + 10U;
    }
    if (branch == 0U) {
        return false;
    }

    int32_t rel = 0;
    memcpy(&rel, code + branch + 2U, sizeof(rel));
    const int64_t curTarget = static_cast<int64_t>(branch + 6U) + rel;
    if (curTarget == static_cast<int64_t>(failure)) {
        __atomic_fetch_add(&gVideoCmdGuarded, 1U, __ATOMIC_RELAXED);
        return true;
    }
    if (curTarget != static_cast<int64_t>(success)) {
        return false;
    }
    const int32_t newRel = static_cast<int32_t>(static_cast<int64_t>(failure) - static_cast<int64_t>(branch + 6U));
    if (!PatchUtils::patchBytesSafe(code + branch + 2U, reinterpret_cast<const uint8_t*>(&newRel), nullptr,
                                    sizeof(newRel))) {
        return false;
    }
    __atomic_fetch_add(&gVideoCmdGuarded, 1U, __ATOMIC_RELAXED);
    return true;
}

// Never wait inside a native callback. A clear must exclude a reset through
// the last write, even if recovery starts after the initial stamp check.
class VcnReservation {
public:
    enum class Purpose { Recovery, Clear };

    explicit VcnReservation(Purpose purpose) {
        acquired = __atomic_compare_exchange_n(&gReplayOwner, &previous, current_thread(), false,
                                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        if (acquired && purpose == Purpose::Recovery) {
            __atomic_fetch_add(&gVcnRecoveryEpoch, 1U, __ATOMIC_RELEASE);
        }
    }

    ~VcnReservation() {
        if (acquired) {
            __atomic_store_n(&gReplayOwner, static_cast<thread_t>(nullptr), __ATOMIC_RELEASE);
        }
    }

    VcnReservation(const VcnReservation&) = delete;
    VcnReservation& operator=(const VcnReservation&) = delete;
    bool acquired {false};
    thread_t previous {nullptr};
};

bool wrapEngineReset(void* engine, uint32_t ring, uint32_t* mask) {
    if (engine == nullptr || mask == nullptr || gOrgEngineReset == nullptr) {
        return false;
    }
    if (ring >= 3U || !VcnMediaController::isVcnReady() ||
        engine != __atomic_load_n(&gVcn2EngineObj, __ATOMIC_ACQUIRE)) {
        return gOrgEngineReset(engine, ring, mask);
    }
    // Only the group owner may reset between the scheduler pause and replay.
    const VcnReservation reservation(VcnReservation::Purpose::Recovery);
    const bool replay = !reservation.acquired && reservation.previous == current_thread() && gVcnHwObj != nullptr;
    if ((!reservation.acquired && !replay) || __atomic_exchange_n(&gEngineResetting, true, __ATOMIC_ACQUIRE)) {
        *mask = 0U;
        return false;
    }
    if (gVcnInitHardware == nullptr || gVcnReleaseHardware == nullptr) {
        const bool result = gOrgEngineReset(engine, ring, mask);
        __atomic_store_n(&gEngineResetting, false, __ATOMIC_RELEASE);
        return result;
    }
    *mask = 0U;

    const auto engBase = reinterpret_cast<uintptr_t>(engine);
    const VcnQueues users {*reinterpret_cast<const uint32_t*>(engBase + kVcnEngineDecUsersOff),
                           *reinterpret_cast<const uint32_t*>(engBase + kVcnEngineEncUsersOff)};
    void* vmm = replay ? vmmFromHw(gVcnHwObj) : nullptr;
    VmFaultInfo before {};
    const bool hasFault =
        (vmm != nullptr && gFnGetVmFaultInfo != nullptr && gFnGetVmFaultInfo(vmm, 1U, &before));

    const uint32_t active = users.activeRings() | (1U << ring);
    VcnQueues stoppedQueues {};
    uint32_t releasedRings = 0U;
    bool ok = true;
    if (replay) {
        if (users.dec == 1U && gVcnStopQueue(engine, kVcnChannelDec)) {
            stoppedQueues.dec = 1U;
        }
        if (users.enc == 1U && gVcnStopQueue(engine, kVcnChannelEnc)) {
            stoppedQueues.enc = 1U;
        }
        ok = (users.dec != 1U || stoppedQueues.dec) && (users.enc != 1U || stoppedQueues.enc);
        const uint32_t shared = users.sharedRings();
        for (uint32_t q = 0U; ok && q < 3U; ++q) {
            if ((shared & (1U << q)) == 0U) {
                continue;
            }
            ok = gVcnReleaseHardware(engine, kVcnChannelDec + q);
            if (ok) {
                releasedRings |= 1U << q;
            }
        }
    }

    uint32_t combined = 0U;
    for (uint32_t i = 0U; ok && i < 3U; ++i) {
        const uint32_t r   = (ring + i) % 3U;
        const uint32_t bit = 1U << r;
        if ((active & bit) == 0U) {
            continue;
        }
        uint32_t affected = 0U;
        const bool res = gOrgEngineReset(engine, r, &affected);
        if (!res || (affected & combined) != 0U) {
            ok = false;
            break;
        }
        combined |= affected;
        if (affected != 0U && (stoppedQueues.activeRings() & bit) == 0U) {
            releasedRings |= bit;
        }
    }
    if (ok && combined == 0U) {
        ok = false;
    }

    // Restore every successful stop even on a partial reset. The native
    // encoder start initializes both rings. A second start would leak a user.
    for (uint32_t q = 0U; q < 3U; ++q) {
        if ((releasedRings & (1U << q)) != 0U && !gVcnInitHardware(engine, kVcnChannelDec + q)) {
            ok = false;
        }
    }
    if (stoppedQueues.dec && !gVcnStartQueue(engine, kVcnChannelDec)) {
        ok = false;
    }
    if (stoppedQueues.enc && !gVcnStartQueue(engine, kVcnChannelEnc)) {
        ok = false;
    }
    if ((releasedRings || stoppedQueues.activeRings()) && !gVcnEnableTimestampIrq(engine)) {
        ok = false;
    }
    // Keep the original fault available if any queue or IRQ restore fails.
    if (ok && hasFault && gFnClearVmFault != nullptr) {
        VmFaultInfo current {};
        if (gFnGetVmFaultInfo(vmm, 1U, &current) && current.address == before.address &&
            current.status == before.status && current.vmid == before.vmid && current.client == before.client &&
            current.access == before.access) {
            gFnClearVmFault(vmm, 1U);
            __atomic_fetch_add(&gVcnFaultsCleared, 1U, __ATOMIC_RELAXED);
        }
    }
    if (ok) {
        *mask = combined;
    }
    const uint32_t attempt = __atomic_add_fetch(&gVcnEngineResets, 1U, __ATOMIC_RELAXED);
    __atomic_store_n(&gEngineResetting, false, __ATOMIC_RELEASE);
    // The reset can clear the only MMHUB snapshot. Keep the first observation
    // in the kernel log, including the pre-reset channel and queue state.
    if (attempt == 1U || !ok) {
        SYSLOG("TurboAPU", "VCN: reset=%u ring=%u users=%u/%u mask=0x%x ok=%u MMHUB=%u "
               "va=0x%llx vmid=%u client=%u write=%u status=0x%x",
               attempt, ring, users.dec, users.enc, combined, static_cast<unsigned>(ok),
               static_cast<unsigned>(hasFault),
               static_cast<unsigned long long>(before.address),
               before.vmid, before.client, before.access, before.status);
    }
    return ok;
}

uint32_t resetHardwareAndReplayCommon(void* self, ResetAndReplayFn orgFn) {
    if (self == nullptr || !VcnMediaController::isVcnReady()) {
        return orgFn != nullptr ? orgFn(self) : 0U;
    }

    const auto channelBase = reinterpret_cast<uintptr_t>(self);
    void* hwChannel        = *reinterpret_cast<void**>(channelBase + kAccelHwChannelOffset);
    if (!isApuVcnChannel(hwChannel)) {
        return orgFn != nullptr ? orgFn(self) : 0U;
    }

    void* hw = *reinterpret_cast<void**>(channelBase + kAccelHwOffset);
    const auto engine = __atomic_load_n(&gVcn2EngineObj, __ATOMIC_ACQUIRE);
    if (hw == nullptr || *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(hw) + kHwEngineVcn0Offset) != engine) {
        return orgFn != nullptr ? orgFn(self) : 0U;
    }

    const VcnReservation reservation(VcnReservation::Purpose::Recovery);
    if (!reservation.acquired) {
        return orgFn != nullptr ? orgFn(self) : 0U;
    }
    gVcnHwObj = hw;
    const uint32_t result = orgFn != nullptr ? orgFn(self) : 0U;
    gVcnHwObj = nullptr;
    __atomic_fetch_add(&gGroupResets, 1U, __ATOMIC_RELAXED);
    return result;
}

uint32_t wrapResetHardwareAndReplay(void* self) {
    return resetHardwareAndReplayCommon(self, gOrgResetAndReplay);
}

uint32_t wrapX6000ResetHardwareAndReplay(void* self) {
    return resetHardwareAndReplayCommon(self, gOrgX6000ResetAndReplay);
}

uint32_t submitFenceOnlyReplay(void* channel, const SubmitCmdBufInfoHeader* info,
                              const VcnFenceLayout& layout) {
    const auto base     = reinterpret_cast<uintptr_t>(channel);
    void* hwLibs        = *reinterpret_cast<void**>(base + kVcnChannelTtlOffset);
    const uint32_t ch   = *reinterpret_cast<const uint32_t*>(base + kVcnChannelInstanceOffset);
    const uint32_t eng  = *reinterpret_cast<const uint32_t*>(base + kVcnChannelQueueOffset);
    const auto* tmpl    = *reinterpret_cast<const uint8_t* const*>(base + 0x158U);
    const auto nopWords = *reinterpret_cast<const uint32_t*>(base + kVcnChannelNopWordsOffset);
    if (hwLibs == nullptr || tmpl == nullptr || nopWords != layout.nopBytes / sizeof(uint32_t)) {
        return info->timestamp;
    }

    auto* vtable = *reinterpret_cast<uintptr_t**>(hwLibs);
    if (vtable == nullptr) {
        return info->timestamp;
    }

    using GetSlotFn  = uint32_t (*)(void*, uint32_t, uint32_t, uint32_t, void*);
    using PatchFn    = uint32_t (*)(void*, uint32_t, uint32_t, void*, void*);
    using SubmitFn   = uint32_t (*)(void*, uint32_t, uint32_t, void*);

    auto getSlot = reinterpret_cast<GetSlotFn>(vtable[0x90U / sizeof(uintptr_t)]);
    auto patchFn = reinterpret_cast<PatchFn>(vtable[0x98U / sizeof(uintptr_t)]);
    auto submit  = reinterpret_cast<SubmitFn>(vtable[0xA0U / sizeof(uintptr_t)]);
    if (getSlot == nullptr || patchFn == nullptr || submit == nullptr) {
        return info->timestamp;
    }

    // generateNOPs returns the requested word count even when TTL fails.
    // Query and build directly so a failed command never leaves a live IB.
    uint32_t nopInfo[4] {};
    uint32_t fenceInfo[4] {};
    if (getSlot(hwLibs, eng, ch, layout.nopSlot, nopInfo) != 0U ||
        nopInfo[0] != layout.nopId || nopInfo[1] != layout.nopBytes ||
        getSlot(hwLibs, eng, ch, layout.fenceSlot, fenceInfo) != 0U ||
        fenceInfo[0] != layout.fenceId || fenceInfo[1] != layout.fenceBytes) {
        return info->timestamp;
    }

    alignas(8) uint32_t frame[vcnDecodeFence.frameBytes / sizeof(uint32_t)] {};
    memcpy(frame, tmpl, layout.frameBytes);
    auto* ib = frame + layout.ibOffset / sizeof(uint32_t);
    auto* fence = frame + layout.fenceOffset / sizeof(uint32_t);
    auto& stamp = fence[layout.stampOffset / sizeof(uint32_t)];
    // A template can already contain zeros or the requested stamp. Force
    // no-write and short-write callbacks to leave a detectable mismatch.
    for (uint32_t i = 0; i < layout.ibWords(); ++i) {
        ib[i] = UINT32_MAX;
    }
    const uint32_t repeats = (layout.fenceOffset - layout.ibOffset) / layout.nopBytes;
    uint32_t nopDesc[8] {nopInfo[0], 0U, repeats};
    if (patchFn(hwLibs, eng, ch, nopDesc, ib) != 0U) {
        return info->timestamp;
    }
    stamp = ~info->timestamp;
    uint32_t fenceDesc[8] {fenceInfo[0], 0U, 4U, 0U, info->timestamp};
    if (patchFn(hwLibs, eng, ch, fenceDesc, fence) != 0U || stamp != info->timestamp) {
        return info->timestamp;
    }
    for (uint32_t i = 0; i < layout.ibWords(); ++i) {
        const uint32_t expected = layout.nopBytes == 8U && (i & 1U) == 0U ? 0x53FU : 0U;
        if (ib[i] != expected) {
            return info->timestamp;
        }
    }
    // The fence address, start, trap and end packets belong to the template.
    const auto* bytes = reinterpret_cast<const uint8_t*>(frame);
    const auto tail = layout.fenceOffset + layout.stampOffset + sizeof(stamp);
    if (memcmp(bytes, tmpl, layout.ibOffset) != 0 ||
        memcmp(bytes + layout.fenceOffset, tmpl + layout.fenceOffset, layout.stampOffset) != 0 ||
        memcmp(bytes + tail, tmpl + tail, layout.frameBytes - tail) != 0 ||
        submit(hwLibs, eng, ch, frame) != 0U) {
        return info->timestamp;
    }

    __atomic_fetch_add(&gFenceReplays, 1U, __ATOMIC_RELAXED);
    return info->timestamp;
}

uint32_t wrapCommitVcn2Dec(void* self, void* infoPtr) {
    auto* info = static_cast<SubmitCmdBufInfoHeader*>(infoPtr);
    if (info != nullptr && isApuVcnChannel(self)) {
        if ((info->flags & 2U) != 0U || info->ibSize == 0U) {
            return submitFenceOnlyReplay(self, info, vcnDecodeFence);
        }
    }
    return gOrgCommitVcn2Dec != nullptr ? gOrgCommitVcn2Dec(self, infoPtr) : 0U;
}

uint32_t wrapCommitVcn2Enc(void* self, void* infoPtr) {
    auto* info = static_cast<SubmitCmdBufInfoHeader*>(infoPtr);
    if (info != nullptr && ((info->flags & 2U) != 0U || info->ibSize == 0U) && isApuVcnChannel(self)) {
        return submitFenceOnlyReplay(self, info, vcnEncodeFence);
    }
    return gOrgCommitVcn2Enc != nullptr ? gOrgCommitVcn2Enc(self, infoPtr) : 0U;
}

// The X5000HWLibs decode ring is a 256-entry command descriptor ring reused
// across VideoToolbox sessions. Its slot stores the full frame descriptor,
// including the IB GPU address. Clear the ring in two cases:
//  - after a successful init, so slots beyond a short session's write pointer
//    do not keep descriptors from an earlier session;
//  - before a decode queue reset, when the channel is drained. VCN firmware can
//    replay the current session's descriptors after reset; its MMHUB support
//    buffer reads would otherwise outlive the session and hit unmapped pages.
bool clearDecodeRing(void* q, bool afterInit) {
    const auto queueBase = reinterpret_cast<uintptr_t>(q);
    // Native init can return success without resetting the write index.
    if (afterInit && *reinterpret_cast<const uint32_t*>(queueBase + kVcnQueueIndexOffset) != 0U) {
        return false;
    }
    const uint32_t allocated = *reinterpret_cast<const uint32_t*>(queueBase + 0x18U);
    const uint64_t ringBase = *reinterpret_cast<const uint64_t*>(queueBase + 0x38U);
    const uint32_t slots = *reinterpret_cast<const uint32_t*>(queueBase + 0x54U);
    const uint32_t stride = *reinterpret_cast<const uint32_t*>(queueBase + 0x58U);
    if (!canClearVcnRing(ringBase, slots, stride, allocated)) {
        return false;
    }
    memset(reinterpret_cast<void*>(static_cast<uintptr_t>(ringBase)), 0,
           static_cast<size_t>(slots) * stride);
    return true;
}

bool vcnRecoveryActive() {
    return __atomic_load_n(&gEngineResetting, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&gReplayOwner, __ATOMIC_ACQUIRE) != nullptr;
}

bool tryClearDecodeQueue(void* q, bool afterInit, uint32_t epoch) {
    if (q == nullptr || !__atomic_load_n(&gDecodeChannelLayoutVerified, __ATOMIC_ACQUIRE)) {
        return false;
    }
    const VcnReservation reservation(VcnReservation::Purpose::Clear);
    if (!reservation.acquired || epoch != __atomic_load_n(&gVcnRecoveryEpoch, __ATOMIC_ACQUIRE)) {
        return false;
    }
    const auto engine = reinterpret_cast<uintptr_t>(__atomic_load_n(&gVcn2EngineObj, __ATOMIC_ACQUIRE));
    if (engine == 0 || *reinterpret_cast<const uint32_t*>(engine + kVcnEngineInstanceOffset) != 0U) {
        return false;
    }
    // TTL stores handles at +0x978 + 0x20 * queue type + 8 * instance.
    // Only the APU decoder (type 0, VCN0) can authorize a ring clear.
    const auto channel = *reinterpret_cast<const uintptr_t*>(engine + kVcnEngineChannelsOffset);
    if (channel == 0 || (channel & 7U) != 0 ||
        *reinterpret_cast<const uint32_t*>(channel + kVcnChannelQueueOffset) != 0U ||
        *reinterpret_cast<const uint32_t*>(channel + kVcnChannelInstanceOffset) != 0U) {
        return false;
    }
    const auto ttl = *reinterpret_cast<const uintptr_t*>(channel + kVcnChannelTtlOffset);
    if (ttl == 0 || (ttl & 7U) != 0 || ttl != *reinterpret_cast<const uintptr_t*>(engine + kVcnEngineTtlOffset)) {
        return false;
    }
    const auto handle = *reinterpret_cast<const uintptr_t*>(ttl + kTtlDecodeHandleOffset);
    if (handle == 0 || (handle & 7U) != 0 || *reinterpret_cast<const uint32_t*>(handle) != kVcnClient) {
        return false;
    }
    const auto sent = *reinterpret_cast<const uint32_t*>(channel + kHwChannelSentOffset);
    const auto done = *reinterpret_cast<const uint32_t*>(channel + kHwChannelDoneOffset);
    const bool matches = *reinterpret_cast<void* const*>(handle + kVcnHandleQueueOffset) == q;
    const bool resetting = __atomic_load_n(&gEngineResetting, __ATOMIC_ACQUIRE);
    return shouldClearDecodeRing(matches, resetting, sent, done) && clearDecodeRing(q, afterInit);
}

uint32_t wrapHwInitRing(void* q) {
    if (gOrgHwInitRing == nullptr) {
        return 3U;
    }
    // A recovery can start and finish inside the native init call.
    const auto epoch = __atomic_load_n(&gVcnRecoveryEpoch, __ATOMIC_ACQUIRE);
    const bool recovery = vcnRecoveryActive();
    const uint32_t result = gOrgHwInitRing(q);
    if (result == 0U && !recovery && tryClearDecodeQueue(q, true, epoch)) {
        __atomic_fetch_add(&gVcnRingClears, 1U, __ATOMIC_RELAXED);
    }
    return result;
}

uint32_t wrapHwResetRing(void* q) {
    if (gOrgHwResetRing == nullptr) {
        return 0U;
    }
    const auto epoch = __atomic_load_n(&gVcnRecoveryEpoch, __ATOMIC_ACQUIRE);
    if (tryClearDecodeQueue(q, false, epoch)) {
        __atomic_fetch_add(&gVcnResetRingClears, 1U, __ATOMIC_RELAXED);
    }
    return gOrgHwResetRing(q);
}

// Check the loaded image before using the 25G450 queue and channel offsets.
// A matching symbol alone does not guarantee the same object layout.
template <size_t N>
bool matchesVcnCode(KernelPatcher& patcher, size_t id, mach_vm_address_t slide, size_t size,
                    const char* symbol, size_t offset, const char (&bytes)[N]) {
    const auto address = PatchUtils::solveSymbolSafe(patcher, id, symbol);
    if (address == 0 || address < slide || address - slide >= size) {
        return false;
    }
    const size_t available = size - (address - slide);
    return offset <= available && N - 1 <= available - offset &&
           memcmp(reinterpret_cast<const void*>(address + offset), bytes, N - 1) == 0;
}

bool verifyDecodeRingLayout(KernelPatcher& patcher, size_t id, mach_vm_address_t slide, size_t size) {
    // Pin both the queue geometry and the handle indirection used by TTL.
    // The allocator stores slots * stride at +0x18 and the CPU pointer at +0x38.
    return matchesVcnCode(patcher, id, slide, size, "_queue_decode_2_0_init_ring", 0x10,
                          "\x8b\x77\x54\x0f\xaf\x77\x58\x48\x89\x77\x18") &&
           matchesVcnCode(patcher, id, slide, size, "_queue_decode_2_0_init_ring", 0x47,
                          "\x48\x89\x43\x38") &&
           matchesVcnCode(patcher, id, slide, size, "_queue_decode_2_0_hw_init_ring", 0,
                          "\x55\x48\x89\xe5\x41\x57\x41\x56\x41\x54\x53\x48\x8b\x47\x08") &&
           matchesVcnCode(patcher, id, slide, size, "_queue_decode_2_0_hw_init_ring", 0x1e,
                          "\x48\x83\x7f\x38\x00") &&
           matchesVcnCode(patcher, id, slide, size, "_queue_decode_2_0_hw_init_ring", 0x3a,
                          "\x41\x8b\x7e\x54\x41\x0f\xaf\x7e\x58") &&
           matchesVcnCode(patcher, id, slide, size, "_queue_decode_2_0_hw_reset_ring", 0,
                          "\x55\x48\x89\xe5\x41\x56\x53\x48\x89\xfb\x48\x8b\x7f\x08") &&
           matchesVcnCode(patcher, id, slide, size, "_queue_decode_2_0_hw_reset_ring", 0x19,
                          "\xbe\x01\x00\x00\x00\xba\x69\x02\x00\x00") &&
           matchesVcnCode(patcher, id, slide, size, "_queue_decode_2_0_hw_init_ring", 0x34,
                          "\x31\xdb\x41\x89\x5e\x50") &&
           matchesVcnCode(patcher, id, slide, size,
                          "__ZN14AmdTtlServices12notifyEngineE19AMD_SWIP_QUEUE_TYPEj20AMD_TTL_ENGINE_EVENT", 0x22,
                          "\x41\x89\xd6\x41\x89\xf7\x89\xf2\x44\x89\xf6\x48\xc1\xe2\x05\x48\x01\xda\x48\x8b\xb4\xf2\x78\x09\x00\x00") &&
           matchesVcnCode(patcher, id, slide, size,
                          "__ZN14AmdTtlServices11submitFrameE19AMD_SWIP_QUEUE_TYPEjPv", 0x2d,
                          "\x89\xf6\x89\xd2\x48\xc1\xe6\x05\x4c\x01\xf6\x48\x8b\xb4\xd6\x78\x09\x00\x00") &&
           matchesVcnCode(patcher, id, slide, size, "_ipi_vcn_create_queue", 0xf0,
                          "\x48\x89\x74\x1a\x08\xc7\x01\x09\x00\x00\x00\x41\x8b\x56\x04\x89\x51\x04\x49\x89\x0f") &&
           matchesVcnCode(patcher, id, slide, size, "_ipiVcnStartQueue", 0x1c,
                          "\x48\x8b\x76\x08\xff\x54\x08\x48") &&
           matchesVcnCode(patcher, id, slide, size, "_ipiVcnStopQueue", 0x1c,
                          "\x48\x8b\x76\x08\xff\x54\x08\x50") &&
           matchesVcnCode(patcher, id, slide, size, "_ipi_vcn_submit_frame", 0x1c,
                          "\x48\x8b\x76\x08\xff\x54\x08\x38");
}

template <size_t N>
bool matchesVcnCodeNear(KernelPatcher& patcher, size_t id, mach_vm_address_t slide, size_t size,
                        const char* symbol, size_t scanLen, const char (&bytes)[N]) {
    const auto address = PatchUtils::solveSymbolSafe(patcher, id, symbol);
    if (address == 0 || address < slide || address - slide >= size) {
        return false;
    }
    const size_t available = size - (address - slide);
    const size_t limit = scanLen < available ? scanLen : available;
    const size_t patLen = N - 1;
    if (patLen > limit) {
        return false;
    }
    const auto* base = reinterpret_cast<const uint8_t*>(address);
    for (size_t i = 0; i + patLen <= limit; ++i) {
        if (memcmp(base + i, bytes, patLen) == 0) {
            return true;
        }
    }
    return false;
}

template <size_t N>
size_t countUniqueBytes(const uint8_t* base, size_t size, const char (&bytes)[N], size_t& firstOff) {
    const size_t patLen = N - 1;
    size_t count = 0U;
    firstOff = SIZE_MAX;
    if (base == nullptr || patLen == 0U || patLen > size) {
        return 0U;
    }
    for (size_t i = 0; i + patLen <= size; ++i) {
        if (memcmp(base + i, bytes, patLen) == 0) {
            if (firstOff == SIZE_MAX) {
                firstOff = i;
            }
            ++count;
            if (count > 1U) {
                return count;
            }
        }
    }
    return count;
}

// Locate stripped _queue_decode_2_0_hw_init_ring and _queue_decode_2_0_hw_reset_ring
// by their unique paired prologue and immediate-tag signature in X5000HWLibs.
// Verified 1/1 across macOS 13.6.7, 14.3, 14.8.9, and 15.8.1 (VCN 3.0 lacks the
// paired reset routine within +0x200).
bool findStrippedVcn2RingPair(mach_vm_address_t slide, size_t size, mach_vm_address_t& outInit,
                              mach_vm_address_t& outReset) {
    outInit = 0;
    outReset = 0;
    if (slide == 0 || size < 0x300U) {
        return false;
    }
    static constexpr char kInitPrologue[] =
        "\x55\x48\x89\xe5\x41\x57\x41\x56\x41\x54\x53\x48\x8b\x47\x08";
    static constexpr char kResetPrologue[] =
        "\x55\x48\x89\xe5\x41\x56\x53\x48\x89\xfb\x48\x8b\x7f\x08";
    static constexpr char kResetTag[] = "\xbe\x01\x00\x00\x00\xba\x69\x02\x00\x00";
    static constexpr char kInitSize[] = "\x8b\x77\x54\x0f\xaf\x77\x58\x48\x89\x77\x18";
    static constexpr char kInitPtr[] = "\x48\x89\x43\x38";
    constexpr size_t kPairDelta = 0x196U;
    constexpr size_t kResetTagOff = 0x19U;
    constexpr size_t kInitProlLen = sizeof(kInitPrologue) - 1;
    constexpr size_t kResetProlLen = sizeof(kResetPrologue) - 1;
    constexpr size_t kResetTagLen = sizeof(kResetTag) - 1;

    const auto* base = reinterpret_cast<const uint8_t*>(slide);
    size_t pairCount = 0U;
    for (size_t i = 0; i + kPairDelta + kResetTagOff + kResetTagLen <= size; ++i) {
        if (memcmp(base + i, kInitPrologue, kInitProlLen) != 0) {
            continue;
        }
        const size_t rst = i + kPairDelta;
        if (memcmp(base + rst, kResetPrologue, kResetProlLen) != 0 ||
            memcmp(base + rst + kResetTagOff, kResetTag, kResetTagLen) != 0) {
            continue;
        }
        if (i < 0x100U) {
            continue;
        }
        size_t sizeOff = SIZE_MAX;
        size_t ptrOff = SIZE_MAX;
        if (countUniqueBytes(base + i - 0x100U, 0x100U, kInitSize, sizeOff) != 1U ||
            countUniqueBytes(base + i - 0x100U, 0x100U, kInitPtr, ptrOff) != 1U || ptrOff <= sizeOff) {
            continue;
        }
        outInit = slide + i;
        outReset = slide + rst;
        ++pairCount;
    }
    if (pairCount != 1U) {
        outInit = 0;
        outReset = 0;
        return false;
    }
    // Verify TTL/IPI indirections uniquely in the stripped image.
    // submitFrame and ipi_vcn_create_queue have one encoding on 13.6.7/14.3 and
    // another on 14.8.9/15+/26+; both pairs are mutually exclusive and unique.
    size_t dummy = 0;
    const bool hasSubmit =
        countUniqueBytes(base, size,
                         "\x89\xf6\x89\xd2\x48\xc1\xe6\x05\x4c\x01\xf6\x48\x8b\xb4\xd6\x78\x09\x00\x00",
                         dummy) == 1U ||
        countUniqueBytes(base, size,
                         "\x89\xf6\x89\xd2\x48\xc1\xe6\x05\x48\x01\xde\x48\x8b\xb4\xd6\x78\x09\x00\x00",
                         dummy) == 1U;
    const bool hasCreate =
        countUniqueBytes(base, size,
                         "\x48\x89\x74\x1a\x08\xc7\x01\x09\x00\x00\x00\x41\x8b\x56\x04\x89\x51\x04\x49\x89\x0f",
                         dummy) == 1U ||
        countUniqueBytes(base, size,
                         "\xc7\x01\x09\x00\x00\x00\x41\x8b\x57\x04\x89\x51\x04\x48\x8b\x55\xd0\x48\x89\x0a",
                         dummy) == 1U;
    return hasSubmit && hasCreate &&
           countUniqueBytes(base, size,
                            "\x41\x89\xd6\x41\x89\xf7\x89\xf2\x44\x89\xf6\x48\xc1\xe2\x05\x48\x01\xda\x48\x8b\xb4\xf2\x78\x09\x00\x00",
                            dummy) == 1U &&
           countUniqueBytes(base, size, "\x48\x8b\x76\x08\xff\x54\x08\x48", dummy) == 1U &&
           countUniqueBytes(base, size, "\x48\x8b\x76\x08\xff\x54\x08\x50", dummy) == 1U &&
           countUniqueBytes(base, size, "\x48\x8b\x76\x08\xff\x54\x08\x38", dummy) == 1U;
}

bool verifyAllocateChannelsLayout(KernelPatcher& patcher, size_t id, mach_vm_address_t slide, size_t size) {
    // Matches REX+`mov [reg + 0xC0], reg` (13.6.7: r15/r14, 14.x: rbx/r14, 15+/26+: rbx/r15)
    // and REX+`mov [reg + 0x130], rax` within allocateHWChannels().
    const auto address = PatchUtils::solveSymbolSafe(
        patcher, id, "__ZN30AMDRadeonX6000_AMDVCN2HWEngine18allocateHWChannelsEv");
    if (address == 0 || address < slide || address - slide >= size) {
        return false;
    }
    const size_t available = size - (address - slide);
    const size_t limit = available < 0x80U ? available : 0x80U;
    const auto* base = reinterpret_cast<const uint8_t*>(address);
    bool hasC0 = false;
    bool has130 = false;
    for (size_t i = 0; i + 7U <= limit; ++i) {
        if ((base[i] == 0x4CU || base[i] == 0x4DU) && base[i + 1U] == 0x89U &&
            base[i + 3U] == 0xC0U && base[i + 4U] == 0x00U &&
            base[i + 5U] == 0x00U && base[i + 6U] == 0x00U) {
            hasC0 = true;
        }
        if ((base[i] == 0x48U || base[i] == 0x49U) && base[i + 1U] == 0x89U &&
            base[i + 3U] == 0x30U && base[i + 4U] == 0x01U &&
            base[i + 5U] == 0x00U && base[i + 6U] == 0x00U) {
            has130 = true;
        }
    }
    return hasC0 && has130;
}

bool verifyDecodeChannelLayout(KernelPatcher& patcher, size_t id, mach_vm_address_t slide, size_t size) {
    // Verify the engine and channel use the same TTL service and instance fields.
    return verifyAllocateChannelsLayout(patcher, id, slide, size) &&
           matchesVcnCode(patcher, id, slide, size,
                          "__ZN27AMDRadeonX6000_AMDHWChannel19submitCommandBufferEP30AMD_SUBMIT_COMMAND_BUFFER_INFO",
                          0x130, "\x41\x8b\x46\x18\x89\x83\x80\x00\x00\x00") &&
           matchesVcnCode(patcher, id, slide, size,
                          "__ZN27AMDRadeonX6000_AMDHWChannel27getCommandLastReadTimestampEv", 0x4,
                          "\x8b\x87\x84\x00\x00\x00") &&
           matchesVcnCode(patcher, id, slide, size,
                          "__ZN32AMDRadeonX6000_AMDVCN2DecChannel4initEiP30AMDRadeonX6000_IAMDHWInterfaceP27AMDRadeonX6000_IAMDHWEngineP25AMDRadeonX6000_IAMDHWRingPKc", 0x5c,
                          "\x89\x8b\x38\x01\x00\x00\xc7\x83\x50\x01\x00\x00\x00\x00\x00\x00") &&
           matchesVcnCode(patcher, id, slide, size,
                          "__ZN32AMDRadeonX6000_AMDVCN2DecChannel4initEiP30AMDRadeonX6000_IAMDHWInterfaceP27AMDRadeonX6000_IAMDHWEngineP25AMDRadeonX6000_IAMDHWRingPKc", 0x7c,
                          "\xff\x90\xc0\x02\x00\x00\x48\x89\x83\x40\x01\x00\x00") &&
           matchesVcnCode(patcher, id, slide, size,
                          "__ZN30AMDRadeonX6000_AMDVCN2HWEngine12initHardwareE21eAMDAccelVideoChannel", 0xc,
                          "\x48\x8b\x87\x50\x02\x00\x00\x8b\x97\x5c\x02\x00\x00") &&
           matchesVcnCode(patcher, id, slide, size,
                          "__ZN30AMDRadeonX6000_AMDVCN2HWEngine15releaseHardwareE21eAMDAccelVideoChannel", 0xc,
                          "\x48\x8b\x87\x50\x02\x00\x00\x8b\x97\x5c\x02\x00\x00") &&
           matchesVcnCodeNear(patcher, id, slide, size,
                              "__ZN32AMDRadeonX6000_AMDVCN2DecChannel27commitIndirectCommandBufferEP30AMD_SUBMIT_COMMAND_BUFFER_INFO",
                              0x200U,
                              "\x49\x8b\xbe\x40\x01\x00\x00\x41\x8b\xb6\x50\x01\x00\x00\x41\x8b\x96\x38\x01\x00\x00");
}

} // namespace

void VcnMediaController::requestX6000Load() {
    if (!gVcnRequested || gX6000Ready || gX6000LoadAttempted) {
        return;
    }
    gX6000LoadAttempted = true;
    const OSReturn ret = OSKextLoadKextWithIdentifier("com.apple.kext.AMDRadeonX6000");
    DBGLOG("TurboAPU", "VCN: OSKextLoadKextWithIdentifier(AMDRadeonX6000) -> 0x%x (ready=%d)", ret,
           gX6000Ready ? 1 : 0);
}

bool VcnMediaController::isVcnReady() {
    return gVcnRequested && gX5000Ready && gX6000Ready && gVcn2EngineMC != nullptr && gX6000NewVideoContext != nullptr;
}

OSObject* VcnMediaController::allocVcn2Engine() {
    if (!isVcnReady() || gVcn2EngineMC == nullptr) {
        return nullptr;
    }
    OSObject* obj = gVcn2EngineMC->alloc();
    if (obj != nullptr) {
        __atomic_store_n(&gVcn2EngineObj, obj, __ATOMIC_RELEASE);
        __atomic_store_n(&gVcn2Allocated, true, __ATOMIC_RELEASE);
    }
    return obj;
}

void VcnMediaController::processHWLibs(KernelPatcher& patcher, size_t id, mach_vm_address_t slide, size_t size,
                                       const HardwareProfile& profile, bool hasExternalAmdGpu) {
    // Stale decode ring descriptors survive across sessions and can be fetched
    // by firmware after their IB has been unmapped. VCN firmware can also replay
    // the current session's descriptors after a decode queue reset. Install the
    // init and pre-reset ring clears for all supported VCN 2.2 APUs.
    const auto kver = getKernelVersion();
    const bool supportedKernel = kver >= KernelVersion::Ventura && kver <= KernelVersion::Tahoe;
    const bool clearRing = shouldClearDecodeRingOnInit(profile, Config::current(), hasExternalAmdGpu,
                                                       supportedKernel);
    if (!clearRing) {
        return;
    }
    if (verifyDecodeRingLayout(patcher, id, slide, size)) {
        KernelPatcher::RouteRequest initRingRoute {
            "_queue_decode_2_0_hw_init_ring", wrapHwInitRing, gOrgHwInitRing};
        if (!patcher.routeMultiple(id, &initRingRoute, 1, slide, size) || gOrgHwInitRing == nullptr) {
            patcher.clearError();
            SYSLOG("TurboAPU", "VCN: decoder ring init hook unavailable; stale command slots are not cleared");
        }
        KernelPatcher::RouteRequest resetRingRoute {
            "_queue_decode_2_0_hw_reset_ring", wrapHwResetRing, gOrgHwResetRing};
        if (!patcher.routeMultiple(id, &resetRingRoute, 1, slide, size) || gOrgHwResetRing == nullptr) {
            patcher.clearError();
            SYSLOG("TurboAPU", "VCN: decoder ring reset hook unavailable; current-session slots are not cleared");
        }
        return;
    }
    mach_vm_address_t initAddr = 0;
    mach_vm_address_t resetAddr = 0;
    if (findStrippedVcn2RingPair(slide, size, initAddr, resetAddr)) {
        gOrgHwInitRing = reinterpret_cast<HwInitRingFn>(
            patcher.routeFunction(initAddr, reinterpret_cast<mach_vm_address_t>(wrapHwInitRing), true));
        if (gOrgHwInitRing == nullptr) {
            patcher.clearError();
            SYSLOG("TurboAPU", "VCN: stripped decoder ring init hook failed");
        }
        gOrgHwResetRing = reinterpret_cast<HwInitRingFn>(
            patcher.routeFunction(resetAddr, reinterpret_cast<mach_vm_address_t>(wrapHwResetRing), true));
        if (gOrgHwResetRing == nullptr) {
            patcher.clearError();
            SYSLOG("TurboAPU", "VCN: stripped decoder ring reset hook failed");
        }
        DBGLOG("TurboAPU", "VCN: stripped decoder ring hooks installed (init=0x%llx reset=0x%llx)",
               static_cast<unsigned long long>(initAddr - slide),
               static_cast<unsigned long long>(resetAddr - slide));
        return;
    }
    SYSLOG("TurboAPU", "VCN: unrecognized decoder ring layout; skipping ring clears");
}

void VcnMediaController::processX5000(KernelPatcher& patcher, size_t id, mach_vm_address_t slide, size_t size,
                                      const HardwareProfile& profile, bool hasExternalAmdGpu) {
    (void)slide;
    (void)size;
    const uint8_t codecs = selectCodecMask(profile, Config::current(), hasExternalAmdGpu);
    if (codecs == CodecNone) {
        gVcnRequested = false;
        gMediaStatus  = hasExternalAmdGpu ? "disabled-external-gpu" : "disabled";
        DBGLOG("TurboAPU", "VCN/VDA policy: %s", gMediaStatus);
        return;
    }

    gVcnRequested = true;
    gMediaStatus  = "vcn2-pending";

    // Always install MMHUB REQ readback barriers on GFX9 VMM & SDMA0 when VCN2 is active.
    patchMmhubMmioBarrier(patcher, id);

    gX5000NotifyGfxAccess = reinterpret_cast<NotifyGfxAccessFn>(
        patcher.solveSymbol(id, "__ZN30AMDRadeonX5000_AMDGFX9Hardware15notifyGfxAccessEv"));
    gFnGetVmFaultInfo = reinterpret_cast<GetVmFaultInfoFn>(patcher.solveSymbol(
        id, "__ZN25AMDRadeonX5000_AMDGFX9VMM14getVMFaultInfoE16eAMD_VM_HUB_TYPEPN23AMDRadeonX5000_AMDHWVMM13VM_FAULT_INFOE"));
    if (gFnGetVmFaultInfo == nullptr) {
        patcher.clearError();
    }
    gFnClearVmFault = reinterpret_cast<ClearVmFaultFn>(
        patcher.solveSymbol(id, "__ZN25AMDRadeonX5000_AMDGFX9VMM12clearVMFaultE16eAMD_VM_HUB_TYPE"));
    if (gFnClearVmFault == nullptr) {
        patcher.clearError();
    }
    if (!installVideoCommandGuard(
            patcher, id, slide, size, "__ZN35AMDRadeonX5000_AMDAccelVideoContext14processCommandEPj16VideoCommandTypeS0_j",
            "__ZN35AMDRadeonX5000_AMDAccelVideoContext13fetchResourceEP22_AMDVideoResourceParamP21_AMDVideoResourceInfo")) {
        DBGLOG("TurboAPU", "VCN: X5000 VideoCommandGuard skipped");
    }
    gMetaPairs[0].x5000 = reinterpret_cast<const OSMetaClass*>(
        patcher.solveSymbol(id, "__ZN37AMDRadeonX5000_AMDGraphicsAccelerator10gMetaClassE"));
    gMetaPairs[1].x5000 = reinterpret_cast<const OSMetaClass*>(
        patcher.solveSymbol(id, "__ZN35AMDRadeonX5000_AMDAccelVideoContext10gMetaClassE"));
    gMetaPairs[2].x5000 = reinterpret_cast<const OSMetaClass*>(
        patcher.solveSymbol(id, "__ZN30AMDRadeonX5000_AMDAccelChannel10gMetaClassE"));
    gMetaPairs[3].x5000 = reinterpret_cast<const OSMetaClass*>(
        patcher.solveSymbol(id, "__ZN28AMDRadeonX5000_IAMDHWChannel10gMetaClassE"));
    gX5000ClientStart = reinterpret_cast<ClientLifecycleFn>(
        patcher.solveSymbol(id, "__ZN39AMDRadeonX5000_AMDAccelSharedUserClient5startEP9IOService"));
    gX5000ClientStop = reinterpret_cast<ClientStopFn>(
        patcher.solveSymbol(id, "__ZN39AMDRadeonX5000_AMDAccelSharedUserClient4stopEP9IOService"));
    // If either optional X5000 symbol is absent, reject just the profiling
    // method for bridged clients. Never substitute the X6000 hardware layout.
    gX5000ClientMC = reinterpret_cast<const OSMetaClass*>(PatchUtils::solveSymbolSafe(
        patcher, id, "__ZN39AMDRadeonX5000_AMDAccelSharedUserClient10gMetaClassE"));
    gX5000StableClock = reinterpret_cast<StableClockFn>(PatchUtils::solveSymbolSafe(
        patcher, id, "__ZN39AMDRadeonX5000_AMDAccelSharedUserClient18SetStableClockModeEPK31AMDSetStableClockModeCtrlPacketP25AMDSetProfilingModeResult"));
    gX5000SurfaceCopy = reinterpret_cast<SurfaceCopyFn>(
        patcher.solveSymbol(id, "__ZN29AMDRadeonX5000_AMDAccelShared11SurfaceCopyEPjyP12IOAccelEvent"));

    if (gX5000NotifyGfxAccess == nullptr || gMetaPairs[0].x5000 == nullptr || gMetaPairs[1].x5000 == nullptr ||
        gMetaPairs[2].x5000 == nullptr || gMetaPairs[3].x5000 == nullptr || gX5000ClientStart == nullptr ||
        gX5000ClientStop == nullptr || gX5000SurfaceCopy == nullptr) {
        patcher.clearError();
        DBGLOG("TurboAPU", "VCN: required X5000 VCN2 bridge symbols missing, disabling VCN2 bridge");
        gMediaStatus = "x5000-symbol-missing";
        return;
    }

    KernelPatcher::RouteRequest requests[] = {
        {"__ZN33AMDRadeonX5000_AMDGFX9SDMAChannel27initializeVMInvalidateFrameEv", wrapInitializeVMInvalidateFrame,
         gOrgInitVmInvalidate},
        {"__ZN37AMDRadeonX5000_AMDGraphicsAccelerator9newSharedEv", wrapNewShared, gOrgNewShared},
        {"__ZN37AMDRadeonX5000_AMDGraphicsAccelerator19newSharedUserClientEv", wrapNewSharedUserClient,
         gOrgNewClient},
        {"__ZN41AMDRadeonX5000_AMDGFX9GraphicsAccelerator15newVideoContextEv", wrapX5000NewVideoContext,
         gOrgX5000NewVideoContext},
        {"__ZN31AMDRadeonX5000_IAMDSMLInterface18createSMLInterfaceEj", wrapCreateSmlInterface, gOrgCreateSml5000},
        {"__ZN30AMDRadeonX5000_AMDAccelChannel22resetHardwareAndReplayEv", wrapResetHardwareAndReplay,
         gOrgResetAndReplay},
    };
    const bool routed = patcher.routeMultiple(id, requests, arrsize(requests), slide, size);
    KernelPatcher::RouteRequest castReq {"__ZN15OSMetaClassBase12safeMetaCastEPKS_PK11OSMetaClass", wrapSafeMetaCast,
                                         gOrgSafeMetaCast};
    const bool castRouted = routed && patcher.routeMultipleLong(KernelPatcher::KernelID, &castReq, 1);
    if (!routed || !castRouted) {
        patcher.clearError();
        DBGLOG("TurboAPU", "VCN: X5000 VCN2 routeMultiple failed, falling back to graphics-only");
        gMediaStatus = "x5000-route-failed";
        return;
    }

    gX5000Ready = true;
    if (isVcnReady()) {
        gMediaStatus = "vcn2-ready";
    }
    DBGLOG("TurboAPU", "VCN/VDA policy: codecs=0x%x x5000Ready=1 (x6000Ready=%d)", codecs, gX6000Ready ? 1 : 0);
}

void VcnMediaController::processX6000(KernelPatcher& patcher, size_t id, mach_vm_address_t slide, size_t size,
                                      const HardwareProfile& profile, bool hasExternalAmdGpu) {
    const uint8_t codecs = selectCodecMask(profile, Config::current(), hasExternalAmdGpu);
    if (codecs == CodecNone) {
        return;
    }

    const auto mcSym = patcher.solveSymbol(id, "__ZN30AMDRadeonX6000_AMDVCN2HWEngine10gMetaClassE");
    if (mcSym == 0) {
        patcher.clearError();
        gMediaStatus = "x6000-mc-missing";
        DBGLOG("TurboAPU", "VCN: AMDVCN2HWEngine::gMetaClass missing in X6000");
        return;
    }
    gVcn2EngineMC = reinterpret_cast<const OSMetaClass*>(mcSym);
    const auto kver = getKernelVersion();
    const bool supportedKernel = kver >= KernelVersion::Ventura && kver <= KernelVersion::Tahoe;
    if (shouldClearDecodeRingOnInit(profile, Config::current(), hasExternalAmdGpu, supportedKernel)) {
        const bool verified = verifyDecodeChannelLayout(patcher, id, slide, size);
        __atomic_store_n(&gDecodeChannelLayoutVerified, verified, __ATOMIC_RELEASE);
        if (!verified) {
            SYSLOG("TurboAPU", "VCN: unrecognized decoder channel layout; skipping ring clears");
        }
    }

    gMetaPairs[0].x6000 = reinterpret_cast<const OSMetaClass*>(
        patcher.solveSymbol(id, "__ZN37AMDRadeonX6000_AMDGraphicsAccelerator10gMetaClassE"));
    gMetaPairs[1].x6000 = reinterpret_cast<const OSMetaClass*>(
        patcher.solveSymbol(id, "__ZN35AMDRadeonX6000_AMDAccelVideoContext10gMetaClassE"));
    gMetaPairs[2].x6000 = reinterpret_cast<const OSMetaClass*>(
        patcher.solveSymbol(id, "__ZN30AMDRadeonX6000_AMDAccelChannel10gMetaClassE"));
    gMetaPairs[3].x6000 = reinterpret_cast<const OSMetaClass*>(
        patcher.solveSymbol(id, "__ZN28AMDRadeonX6000_IAMDHWChannel10gMetaClassE"));
    gX6000SharedMC = reinterpret_cast<const OSMetaClass*>(
        patcher.solveSymbol(id, "__ZN29AMDRadeonX6000_AMDAccelShared10gMetaClassE"));
    gX6000ClientMC = reinterpret_cast<const OSMetaClass*>(
        patcher.solveSymbol(id, "__ZN39AMDRadeonX6000_AMDAccelSharedUserClient10gMetaClassE"));
    gX6000CreateSml = reinterpret_cast<CreateSmlFn>(
        patcher.solveSymbol(id, "__ZN31AMDRadeonX6000_IAMDSMLInterface18createSMLInterfaceEj"));

    gX6000NewVideoContext = reinterpret_cast<NewVideoContextFn>(
        patcher.solveSymbol(id, "__ZN42AMDRadeonX6000_AMDGFX10GraphicsAccelerator15newVideoContextEv"));
    gVcnStopQueue = reinterpret_cast<VcnQueueOpFn>(
        patcher.solveSymbol(id, "__ZN29AMDRadeonX6000_AMDVCNHWEngine9stopQueueE21eAMDAccelVideoChannel"));
    gVcnStartQueue = reinterpret_cast<VcnQueueOpFn>(
        patcher.solveSymbol(id, "__ZN29AMDRadeonX6000_AMDVCNHWEngine10startQueueE21eAMDAccelVideoChannel"));
    gVcnEnableTimestampIrq = reinterpret_cast<VcnBoolFn>(
        patcher.solveSymbol(id, "__ZN29AMDRadeonX6000_AMDVCNHWEngine24enableTimestampInterruptEv"));
    gVcnInitHardware = reinterpret_cast<VcnQueueOpFn>(
        PatchUtils::solveSymbolSafe(patcher, id, "__ZN30AMDRadeonX6000_AMDVCN2HWEngine12initHardwareE21eAMDAccelVideoChannel"));
    gVcnReleaseHardware = reinterpret_cast<VcnQueueOpFn>(
        PatchUtils::solveSymbolSafe(patcher, id, "__ZN30AMDRadeonX6000_AMDVCN2HWEngine15releaseHardwareE21eAMDAccelVideoChannel"));
    if (gMetaPairs[0].x6000 == nullptr || gMetaPairs[1].x6000 == nullptr || gMetaPairs[2].x6000 == nullptr ||
        gMetaPairs[3].x6000 == nullptr || gX6000SharedMC == nullptr || gX6000ClientMC == nullptr ||
        gX6000CreateSml == nullptr || gX6000NewVideoContext == nullptr || gVcnStopQueue == nullptr ||
        gVcnStartQueue == nullptr || gVcnEnableTimestampIrq == nullptr) {
        patcher.clearError();
        gMediaStatus = "x6000-sym-missing";
        DBGLOG("TurboAPU", "VCN: required X6000 VCN2 symbols missing");
        return;
    }

    // Never allocate X6000 clients on X5000 unless the entry point is guarded.
    const bool clockRouted = PatchUtils::routeSymbolSafe(
        patcher, id,
        "__ZN39AMDRadeonX6000_AMDAccelSharedUserClient18SetStableClockModeEPK31AMDSetStableClockModeCtrlPacketP25AMDSetProfilingModeResult",
        reinterpret_cast<mach_vm_address_t>(wrapSetStableClockMode), gOrgX6000StableClock, slide, size);
    if (!clockRouted || gOrgX6000StableClock == 0) {
        gMediaStatus = "x6000-clock-route-failed";
        return;
    }

    KernelPatcher::RouteRequest requests[] = {
        {"__ZN39AMDRadeonX6000_AMDAccelSharedUserClient5startEP9IOService", wrapClientStart, gOrgX6000ClientStart},
        {"__ZN39AMDRadeonX6000_AMDAccelSharedUserClient4stopEP9IOService", wrapClientStop, gOrgX6000ClientStop},
        {"__ZN29AMDRadeonX6000_AMDAccelShared11SurfaceCopyEPjyP12IOAccelEvent", wrapSurfaceCopy, gOrgX6000SurfaceCopy},
        {"__ZN32AMDRadeonX6000_AMDVCN2DecChannel27commitIndirectCommandBufferEP30AMD_SUBMIT_COMMAND_BUFFER_INFO",
         wrapCommitVcn2Dec, gOrgCommitVcn2Dec},
        {"__ZN32AMDRadeonX6000_AMDVCN2EncChannel27commitIndirectCommandBufferEP30AMD_SUBMIT_COMMAND_BUFFER_INFO",
         wrapCommitVcn2Enc, gOrgCommitVcn2Enc},
        {"__ZN30AMDRadeonX6000_AMDAccelChannel22resetHardwareAndReplayEv", wrapX6000ResetHardwareAndReplay,
         gOrgX6000ResetAndReplay},
        {"__ZN26AMDRadeonX6000_AMDHWEngine5resetE18_eAMD_HW_RING_TYPEPj", wrapEngineReset, gOrgEngineReset},
    };
    if (!patcher.routeMultiple(id, requests, arrsize(requests), slide, size)) {
        patcher.clearError();
        gMediaStatus = "x6000-route-failed";
        DBGLOG("TurboAPU", "VCN: X6000 commitIndirectCommandBuffer routeMultiple failed");
        return;
    }

    if (gX5000NotifyGfxAccess != nullptr) {
        KernelPatcher::RouteRequest sigReq {"__ZN26AMDRadeonX6000_AMDHardware22signalGPUWorkSubmittedEv",
                                            gX5000NotifyGfxAccess};
        if (!patcher.routeMultiple(id, &sigReq, 1, slide, size)) {
            patcher.clearError();
        }
    }

    // Align shifted AMDGFX10Hardware -> AMDGFX9Hardware vtable slots:
    //   0x2A0 (isDeviceValid)  -> 0x298
    //   0x2B0 (getter +0x30E)  -> 0x2A8
    //   0x3B0 (getSWScheduler) -> 0x3B8 (0x3A8 was resetHardware!)
    //   0x3C0 (getter +0x20548)-> 0x3C8
    //   0x3E0 (disableGfxOff)  -> 0x3E8
    //   0x3E8 (enableGfxOff)   -> 0x3F0
    bool vtableOk = true;
    vtableOk &= patchHwVtableSlot(patcher, id, "__ZN30AMDRadeonX6000_AMDVCN2HWEngine6isIdleEv", 0x2A0U, 0x298U);
    vtableOk &= patchHwVtableSlot(patcher, id, "__ZN27AMDRadeonX6000_AMDHWChannel14waitForHwStampEj", 0x2A0U, 0x298U);
    vtableOk &= patchHwVtableSlot(patcher, id, "__ZN27AMDRadeonX6000_AMDHWChannel24enableTimestampInterruptEv", 0x2A0U, 0x298U);
    vtableOk &= patchHwVtableSlot(patcher, id, "__ZN26AMDRadeonX6000_AMDHWEngine5resetE18_eAMD_HW_RING_TYPEPj", 0x2A0U, 0x298U);
    vtableOk &= patchHwVtableSlot(patcher, id,
                                  "__ZN36AMDRadeonX6000_AMDNavi10VideoContext21setSuspendResumeStateEb", 0x2B0U, 0x2A8U,
                                  1U, 0x100U);
    vtableOk &= patchHwVtableSlot(patcher, id,
                                  "__ZN27AMDRadeonX6000_AMDHWChannel4initEiP30AMDRadeonX6000_IAMDHWInterfaceP27AMDRadeonX6000_IAMDHWEngineP25AMDRadeonX6000_IAMDHWRingPKc",
                                  0x3B0U, 0x3B8U, 1U, 0x260U);
    vtableOk &= patchHwVtableSlot(patcher, id,
                                  "__ZN27AMDRadeonX6000_AMDHWChannel4initEiP30AMDRadeonX6000_IAMDHWInterfaceP27AMDRadeonX6000_IAMDHWEngineP25AMDRadeonX6000_IAMDHWRingPKc",
                                  0x3C0U, 0x3C8U, 5U, 0x400U);
    vtableOk &= patchHwVtableSlot(patcher, id, "__ZN27AMDRadeonX6000_AMDHWChannel16timestampUpdatedEv", 0x3B0U, 0x3B8U);
    vtableOk &= patchHwVtableSlot(patcher, id, "__ZN27AMDRadeonX6000_AMDHWChannel5resetEv", 0x3B0U, 0x3B8U);
    vtableOk &= patchHwVtableSlot(patcher, id, "__ZN27AMDRadeonX6000_AMDHWChannel20writeDiagnosisReportERPcRj",
                                  0x3B0U, 0x3B8U, 2U, 0xA00U);
    vtableOk &= patchHwVtableSlot(patcher, id, "__ZN27AMDRadeonX6000_AMDHWChannel20writeDiagnosisReportERPcRj",
                                  0x3C0U, 0x3C8U, 1U, 0xB00U);
    vtableOk &= patchHwVtableSlot(patcher, id, "__ZN27AMDRadeonX6000_AMDHWChannel11waitForIdleEj", 0x3E0U, 0x3E8U);
    vtableOk &= patchHwVtableSlot(patcher, id, "__ZN27AMDRadeonX6000_AMDHWChannel11waitForIdleEj", 0x3E8U, 0x3F0U, 2U);
    vtableOk &= patchHwVtableSlot(patcher, id, "__ZN26AMDRadeonX6000_AMDHWEngine11waitForIdleEj", 0x3E0U, 0x3E8U);
    vtableOk &= patchHwVtableSlot(patcher, id, "__ZN26AMDRadeonX6000_AMDHWEngine11waitForIdleEj", 0x3E8U, 0x3F0U, 2U);

    // Replace `call qword ptr [rax + 0x230]` in AMDHWChannel::submitCommandBuffer with a direct
    // call to X6000::signalGPUWorkSubmitted (already routed to X5000::notifyGfxAccess).
    const mach_vm_address_t sigFn =
        patcher.solveSymbol(id, "__ZN26AMDRadeonX6000_AMDHardware22signalGPUWorkSubmittedEv");
    const mach_vm_address_t subFn =
        patcher.solveSymbol(id, "__ZN27AMDRadeonX6000_AMDHWChannel19submitCommandBufferEP30AMD_SUBMIT_COMMAND_BUFFER_INFO");
    if (sigFn == 0 || subFn == 0) {
        patcher.clearError();
        vtableOk = false;
    } else {
        auto* subBytes = reinterpret_cast<uint8_t*>(subFn);
        size_t hitOff  = SIZE_MAX;
        for (size_t i = 2; i + sizeof(uint32_t) <= 0x200U; ++i) {
            if (subBytes[i - 2U] == 0xFFU && subBytes[i - 1U] == 0x90U) {
                uint32_t disp = 0U;
                memcpy(&disp, subBytes + i, sizeof(disp));
                if (disp == 0x230U) {
                    hitOff = i - 2U;
                    break;
                }
            }
        }
        if (hitOff == SIZE_MAX) {
            vtableOk = false;
        } else {
            const int64_t rel = static_cast<int64_t>(sigFn) - static_cast<int64_t>(subFn + hitOff + 5U);
            if (rel < INT32_MIN || rel > INT32_MAX ||
                MachInfo::setKernelWriting(true, KernelPatcher::kernelWriteLock) != KERN_SUCCESS) {
                vtableOk = false;
            } else {
                const int32_t rel32 = static_cast<int32_t>(rel);
                subBytes[hitOff]      = 0xE8U;
                memcpy(subBytes + hitOff + 1U, &rel32, sizeof(rel32));
                subBytes[hitOff + 5U] = 0x90U;
                MachInfo::setKernelWriting(false, KernelPatcher::kernelWriteLock);
                __atomic_fetch_add(&gX6000VtableFixed, 1U, __ATOMIC_RELAXED);
            }
        }
    }
    if (!vtableOk) {
        gMediaStatus = "x6000-vt-failed";
        DBGLOG("TurboAPU", "VCN: X6000->X5000 hardware vtable alignment failed, keeping VCN2 disabled");
        return;
    }

    if (!installVideoCommandGuard(
            patcher, id, slide, size, "__ZN35AMDRadeonX6000_AMDAccelVideoContext14processCommandEPj16VideoCommandTypeS0_j",
            "__ZN35AMDRadeonX6000_AMDAccelVideoContext13fetchResourceEP22_AMDVideoResourceParamP21_AMDVideoResourceInfo")) {
        DBGLOG("TurboAPU", "VCN: X6000 VideoCommandGuard skipped");
    }

    gX6000Ready = true;
    if (isVcnReady()) {
        gMediaStatus = "vcn2-ready";
    }
    DBGLOG("TurboAPU", "VCN: X6000 VCN2 bridge prepared (ready=%d)", isVcnReady() ? 1 : 0);
}

void VcnMediaController::publishAcceleratorProperties(IORegistryEntry* accelService) {
    if (accelService == nullptr || !isVcnReady()) {
        return;
    }

    registerRecoveryCounters();
    accelService->setProperty("IODVDBundleName", "AMDRadeonVADriver2");
    accelService->setProperty("IOGVACodec", "AMDVCN2");

    auto setInt = [](OSDictionary* d, const char* k, uint32_t v) {
        if (auto* n = OSNumber::withNumber(v, 32)) {
            d->setObject(k, n);
            n->release();
        }
    };

    if (auto* h264Enc = OSDictionary::withCapacity(2)) {
        setInt(h264Enc, "VTQualityRating", 50U);
        setInt(h264Enc, "VTRating", 350U);
        accelService->setProperty("IOGVAH264EncodeCapabilities", h264Enc);
        h264Enc->release();
    }

    const auto& cfg = Config::current();
    if (!cfg.disableHevc) {
        accelService->setProperty("IOGVAHEVCDecode", "1");
        accelService->setProperty("IOGVAHEVCEncode", "1");

        if (auto* hevcDec = OSDictionary::withCapacity(2)) {
            if (auto* profiles = OSDictionary::withCapacity(3)) {
                const char* keys[3] = {"1", "2", "3"};
                for (const char* k : keys) {
                    if (auto* det = OSDictionary::withCapacity(1)) {
                        setInt(det, "VTMaxDecodeLevel", 153U);
                        profiles->setObject(k, det);
                        det->release();
                    }
                }
                hevcDec->setObject("VTPerProfileDetails", profiles);
                profiles->release();
            }
            if (auto* arr = OSArray::withCapacity(3)) {
                for (uint32_t p = 1U; p <= 3U; ++p) {
                    if (auto* n = OSNumber::withNumber(p, 32)) {
                        arr->setObject(n);
                        n->release();
                    }
                }
                hevcDec->setObject("VTSupportedProfileArray", arr);
                arr->release();
            }
            accelService->setProperty("IOGVAHEVCDecodeCapabilities", hevcDec);
            hevcDec->release();
        }

        if (auto* hevcEnc = OSDictionary::withCapacity(4)) {
            if (auto* profiles = OSDictionary::withCapacity(1)) {
                if (auto* det = OSDictionary::withCapacity(1)) {
                    setInt(det, "VTMaxEncodeLevel", 153U);
                    profiles->setObject("1", det);
                    det->release();
                }
                hevcEnc->setObject("VTPerProfileDetails", profiles);
                profiles->release();
            }
            setInt(hevcEnc, "VTQualityRating", 50U);
            setInt(hevcEnc, "VTRating", 350U);
            if (auto* arr = OSArray::withCapacity(1)) {
                if (auto* n = OSNumber::withNumber(1U, 32)) {
                    arr->setObject(n);
                    n->release();
                }
                hevcEnc->setObject("VTSupportedProfileArray", arr);
                arr->release();
            }
            accelService->setProperty("IOGVAHEVCEncodeCapabilities", hevcEnc);
            hevcEnc->release();
        }
    }
    DBGLOG("TurboAPU", "VCN: published IODVDBundleName/IOGVA capabilities on accelerator");
}

void VcnMediaController::publishDiagnostics(IORegistryEntry* target) {
    if (target == nullptr) {
        return;
    }
    target->setProperty("turboapu-sub-media", gMediaStatus);
    target->setProperty("turboapu-vcn-clock-guard", gOrgX6000StableClock != 0 ? 1ULL : 0ULL, 32);
    target->setProperty("turboapu-vcn-ready", isVcnReady() ? 1ULL : 0ULL, 32);
    target->setProperty("turboapu-vcn-mmhub-mmio", static_cast<uint64_t>(gMmhubMmioApplied), 32);
    target->setProperty("turboapu-vcn-mmhub-sdma", static_cast<uint64_t>(gMmhubSdmaApplied), 32);
    target->setProperty("turboapu-vcn-group-resets", static_cast<uint64_t>(gGroupResets), 32);
    target->setProperty("turboapu-vcn-fence-replays", static_cast<uint64_t>(gFenceReplays), 32);
    target->setProperty("turboapu-vcn-vtable-fixed", static_cast<uint64_t>(gX6000VtableFixed), 32);
    target->setProperty("turboapu-vcn-cmd-guarded", static_cast<uint64_t>(gVideoCmdGuarded), 32);
    target->setProperty("turboapu-vcn-faults-cleared", static_cast<uint64_t>(gVcnFaultsCleared), 32);
    target->setProperty("turboapu-vcn-engine-resets", static_cast<uint64_t>(gVcnEngineResets), 32);
}

} // namespace TurboAPU::Subsystems::Media
