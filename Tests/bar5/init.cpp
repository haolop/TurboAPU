// Copyright (c) 2026 cwr31.
// SPDX-License-Identifier: BSD-3-Clause
// Exercise the startup and conversion paths with simulated PCI, backend and native callbacks.
#include <Core/HardwareProfile.hpp>
#include <cassert>
#include <cstdio>
#include <string_view>

namespace TurboAPU {
constexpr uint32_t fb = 0x296b, good = 0x1010;
constexpr size_t required = (fb + 1) * sizeof(uint32_t);
constexpr unsigned kIOMapInhibitCache = 1, kIOMapAnywhere = 2;
unsigned elapsedMs;
void IOSleep(unsigned delay) {
    assert(delay > 0 && delay <= 128 && elapsedMs + delay <= 255);
    elapsedMs += delay;
}
struct IOMemoryMap {
    uint32_t words[fb + 2] {};
    size_t bytes = required;
    bool missingAddress = false;
    unsigned releases = 0, checks = 0, offsetReadyMs = 0;
    uintptr_t getVirtualAddress() { return missingAddress ? 0 : reinterpret_cast<uintptr_t>(words); }
    size_t getLength() {
        ++checks;
        if (offsetReadyMs != 0) words[fb] = elapsedMs < offsetReadyMs ? UINT32_MAX : good;
        return bytes;
    }
    void release() { ++releases; assert(releases == 1); }
};
struct IORegistryEntry {
    std::string_view status;
    std::string_view offsetStatus;
    bool retried = false;
    unsigned waitMs = UINT32_MAX;
    void setProperty(std::string_view key, std::string_view value) {
        if (key == "turboapu-status") status = value;
        if (key == "turboapu-bar5-retry") retried = value == "1";
        if (key == "turboapu-bar5-offset") offsetStatus = value;
    }
    void setProperty(std::string_view key, unsigned value, unsigned bits) {
        if (key == "turboapu-bar5-wait-ms") {
            assert(bits == 32);
            waitMs = value;
        }
    }
    struct OSBool {};
    void setProperty(std::string_view, OSBool) {}
};
constexpr IORegistryEntry::OSBool kOSBooleanTrue {};
struct IOPCIDevice : IORegistryEntry {
    IOMemoryMap map;
    unsigned failures = 0, attempts = 0, memory = 0, master = 0;
    unsigned descriptorMs = 0, mappingMs = 0;
    bool acquired = false;
    void setMemoryEnable(bool on) { assert(on); ++memory; }
    void setBusMasterEnable(bool on) { assert(on); ++master; }
    IOMemoryMap* getDeviceMemoryWithRegister(unsigned bar) {
        assert(bar == 0x24);
        return elapsedMs < descriptorMs ? nullptr : &map;
    }
    IOMemoryMap* mapDeviceMemoryWithRegister(unsigned bar, unsigned options) {
        assert(memory == 1 && master == 1 && bar == 0x24 && options == 3);
        assert(!acquired && attempts < 9);
        ++attempts;
        acquired = getDeviceMemoryWithRegister(bar) && attempts > failures && elapsedMs >= mappingMs;
        return acquired ? &map : nullptr;
    }
};
#include "device.inc"
bool PciDevice::probe() { return true; }
struct KernelPatcher {};
struct Config {
    bool forceIgpu = false;
    bool disableRdna2 = false;
    bool hybridGpu = false;
    static Config current() { return {}; }
};
struct Backend {
    virtual ~Backend() = default;
    virtual void processPatcher(KernelPatcher&) = 0;
};
namespace Rdna2Gfx103 {
constexpr uint32_t kGcBase0 = 0x2000U;
constexpr uint32_t kGcmcVmFbLocationOffset = 0x096BU;
enum class HybridPolicy : uint8_t { SingleIgpu = 0, YieldToDgpu, HybridActive, ConflictNavi23Refused };
constexpr HybridPolicy evaluateRdna2HybridPolicy(ExternalDgpuKind dgpuKind, uint16_t extAmdDeviceId, bool forceIgpu,
                                                 bool hybridGpu) {
    if (dgpuKind == ExternalDgpuKind::None || dgpuKind == ExternalDgpuKind::NvidiaInactive) {
        return HybridPolicy::SingleIgpu;
    }
    if (hybridGpu) {
        return (dgpuKind == ExternalDgpuKind::AmdX6000 && extAmdDeviceId == 0x73FFU)
                   ? HybridPolicy::ConflictNavi23Refused
                   : HybridPolicy::HybridActive;
    }
    return forceIgpu ? HybridPolicy::SingleIgpu : HybridPolicy::YieldToDgpu;
}
struct Rdna2Gfx103Backend : Backend {
    static Rdna2Gfx103Backend& singleton() { static Rdna2Gfx103Backend backend; return backend; }
    void configure(const PciDevice&) {}
    bool init() { return false; }
    void processPatcher(KernelPatcher&) override {}
};
}
namespace VegaGfx9 {
struct VegaGfx9Backend : Backend {
    unsigned configured = 0, initialized = 0, patched = 0;
    static VegaGfx9Backend& singleton() { static VegaGfx9Backend backend; return backend; }
    void configure(const PciDevice& device) { assert(device.isMmioReady()); ++configured; }
    bool init() { ++initialized; return true; }
    void processPatcher(KernelPatcher&) override { ++patched; }
};
}
struct Controller {
    PciDevice pciDevice;
    HardwareProfile hwProfile;
    Backend* activeBackend = nullptr;
    static Controller& singleton() { static Controller c; return c; }
    const PciDevice& pci() const { return pciDevice; }
    void onPatcherLoad(KernelPatcher&);
};
constexpr uint64_t base = 0xf400000000ULL;
uint64_t adjust(void*, uint64_t addr) {
    return addr >= base && addr < base + 0x20000000 ? addr - base : addr;
}
uintptr_t gOrgAdjustVRAMAddress = reinterpret_cast<uintptr_t>(&adjust);
#define SYSLOG(...) ((void)0)
#define DBGLOG(...) ((void)0)
#define xStringify(x) #x
#include "hooks.inc"

struct Boot {
    IOPCIDevice pci;
    Controller& ctrl = Controller::singleton();
    PciDevice& dev = ctrl.pciDevice;
    VegaGfx9::VegaGfx9Backend& backend = VegaGfx9::VegaGfx9Backend::singleton();
    Boot() {
        elapsedMs = 0;
        ctrl = {};
        backend = {};
        dev.igpuEntry = dev.pciDev = &pci;
        dev.igpuDeviceId = 0x1636;
        dev.igpuRevision = 0xd1;
        pci.map.words[fb] = good;
    }
    ~Boot() {
        dev.unmapMmio();
        assert(pci.map.releases == pci.acquired);
    }
    void start(unsigned attempts, std::string_view status = "vega-gfx9-mmio-unavailable") {
        KernelPatcher patcher;
        ctrl.onPatcherLoad(patcher);
        assert(pci.status == status && pci.attempts == attempts && pci.retried == (attempts > 1));
        assert(pci.waitMs == (elapsedMs ? elapsedMs : UINT32_MAX));
        assert((pci.retried || !pci.offsetStatus.empty()) == (elapsedMs != 0));
        assert(pci.memory == (attempts != 0) && pci.master == pci.memory);
        const bool active = status == "vega-gfx9-active";
        assert(dev.isMmioReady() == active && ctrl.activeBackend == (active ? &backend : nullptr));
        assert(backend.configured == active && backend.initialized == active && backend.patched == active);
        assert(pci.map.releases == (!active && pci.acquired));
        if (!active) assert(!dev.mmioMap && !dev.mmioPtr && !dev.cachedFbOffset);
    }
};
} // namespace TurboAPU

int main() {
    using namespace TurboAPU;
    { Boot b; b.dev.pciDev = nullptr; b.start(0); }
    { Boot b; b.pci.failures = 9; b.start(9); assert(elapsedMs == 255); }
    { Boot b; b.pci.map.missingAddress = true; b.start(1); }
    { Boot b; b.dev.extAmdX6000Gpu = true; b.start(0, "yielded-to-x6000-dgpu"); }
    { Boot b; b.dev.extNvidiaActive = true; b.start(0, "yielded-to-nvidia-dgpu"); }
    // A descriptor can be present before the first successful map. Exercise
    // that gap independently of delayed descriptor publication.
    for (unsigned ms = 1; ms <= 256; ++ms) {
        for (unsigned published : {0U, ms / 2, ms}) {
            Boot b;
            b.pci.descriptorMs = published;
            b.pci.mappingMs = ms;
            unsigned attempts = 1;
            for (unsigned at : {1U, 3U, 7U, 15U, 31U, 63U, 127U, 255U}) {
                ++attempts;
                if (at >= ms) break;
            }
            if (ms <= 255) {
                b.start(attempts, "vega-gfx9-active");
                assert(elapsedMs >= ms && elapsedMs <= 2 * ms - 1);
                assert(wrapAdjustVRAMAddress(nullptr, base + 0x1b707800) == 0x102b707800ULL);
            } else {
                b.start(9);
                assert(elapsedMs == 255);
            }
        }
    }
    { Boot b; b.pci.failures = 2; b.pci.map.missingAddress = true; b.start(3); }
    { Boot b; b.pci.failures = 3; --b.pci.map.bytes; b.start(4); }
    for (unsigned missing = 1; missing <= 4; ++missing) {
        Boot b;
        b.pci.map.bytes -= missing;
        b.start(1);
    }
    for (unsigned failures : {0U, 1U}) {
        Boot b;
        b.pci.failures = failures;
        b.start(failures + 1, "vega-gfx9-active");
        auto& map = b.pci.map;
        assert(b.dev.mapMmio() && !b.dev.mapMmio(fb + 1) && b.pci.attempts == failures + 1);
        const auto checks = map.checks;
        for (auto raw : {0U, UINT32_MAX}) {
            map.words[fb] = raw;
            assert(wrapAdjustVRAMAddress(nullptr, base + 0x1b707800) == 0x102b707800ULL);
            assert(wrapAdjustVRAMAddress(nullptr, 0x1b707800) == 0x1b707800);
        }
        assert(map.checks == checks); // The nonzero cache avoids all later MMIO.
        for (unsigned extra = 0; extra <= 4; ++extra) {
            map.bytes = required + extra;
            map.words[fb + 1] = 7;
            const bool complete = extra == 4;
            assert(b.dev.readReg32(fb + 1) == (complete ? 7U : UINT32_MAX));
            b.dev.writeReg32(fb + 1, 9);
            assert(map.words[fb + 1] == (complete ? 9U : 7U));
        }
    }
    // A successful map can precede the first readable offset. Keep that map
    // and use the remaining delays from the same startup budget.
    for (unsigned failures = 0; failures <= 8; ++failures) {
        for (unsigned ready : {128U, 255U, 256U}) {
            Boot b;
            b.pci.failures = failures;
            b.pci.map.offsetReadyMs = ready;
            const bool recovered = ready <= 255;
            b.start(failures + 1, recovered ? "vega-gfx9-active" : "vega-gfx9-mmio-unavailable");
            assert(elapsedMs == 255);
            const bool initiallyUnreadable = ready > (1U << failures) - 1;
            assert(b.pci.offsetStatus == (initiallyUnreadable ? (recovered ? "recovered" : "unreadable") : ""));
            if (recovered) {
                assert(wrapAdjustVRAMAddress(nullptr, base + 0x1b707800) == 0x102b707800ULL);
            }
        }
    }
    {
        Boot b;
        b.pci.map.offsetReadyMs = 2;
        b.start(1, "vega-gfx9-active");
        assert(b.pci.offsetStatus == "recovered" && elapsedMs == 3);
        b.pci.map.offsetReadyMs = 0;
        b.pci.map.words[fb] = UINT32_MAX;
        assert(wrapAdjustVRAMAddress(nullptr, base) == 0x1010000000ULL);
    }
    {
        Boot b;
        b.pci.map.words[fb] = UINT32_MAX;
        b.start(1);
        assert(b.pci.offsetStatus == "unreadable" && elapsedMs == 255);
    }
    {
        Boot b;
        b.pci.map.words[fb] = 0;
        b.start(1, "vega-gfx9-active");
        assert(b.pci.offsetStatus.empty() && elapsedMs == 0);
        assert(wrapAdjustVRAMAddress(nullptr, base + 0x1b707800) == 0x1b707800);
        const auto checks = b.pci.map.checks;
        b.pci.map.words[fb] = good;
        assert(wrapAdjustVRAMAddress(nullptr, 0x1b707800) == 0x1b707800);
        assert(b.pci.map.checks == checks); // No offset read for an unchanged native address.
        assert(wrapAdjustVRAMAddress(nullptr, base) == 0x1010000000ULL);
        assert(b.pci.map.checks == checks + 1 && b.pci.attempts == 1);
    }
    std::puts("BAR5 startup, mapping bounds and framebuffer offset checks passed");
}
