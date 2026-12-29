//
//  test_memory_policy.cpp
//  TurboAPU
//
//  Copyright (c) 2026 weachy.
//  SPDX-License-Identifier: BSD-3-Clause
//

#include <Subsystems/Memory/GLResourceBudgetPatch.hpp>
#include <Subsystems/Memory/X5000MemoryPolicy.hpp>

#include <cassert>
#include <cstdio>
#include <initializer_list>

using namespace TurboAPU::VegaGfx9::X5000Memory;

namespace {

constexpr uint64_t GiB = 1024 * MiB;
constexpr uint64_t page = 4096;

Requirements usable(ResourceKind kind)
{
    return {kind, false, false, false, false, false, false, false, true};
}

void testPlacement()
{
    auto buffer = usable(ResourceKind::DataBuffer);
    assert(choosePrimaryBacking(buffer) == BackingKind::Buffer);
    auto texture = usable(ResourceKind::Texture);
    assert(choosePrimaryBacking(texture) == BackingKind::Texture);
    texture.importsSurface = true;
    assert(choosePrimaryBacking(texture) == BackingKind::Native);

    auto surface = usable(ResourceKind::Surface);
    assert(choosePrimaryBacking(surface) == BackingKind::Native);
    surface.hasLinearClientBuffer = true;
    assert(choosePrimaryBacking(surface) == BackingKind::Buffer);
    surface.importsSurface = true;
    assert(choosePrimaryBacking(surface) == BackingKind::Native);
    surface.hasSurfaceCache = true;
    assert(choosePrimaryBacking(surface) == BackingKind::Surface);
    assert(choosePrimaryBacking(usable(ResourceKind::SurfaceAlias)) == BackingKind::Native);

    for (const auto kind : {ResourceKind::DataBuffer, ResourceKind::Texture, ResourceKind::Surface}) {
        for (int reason = 0; reason < 5; ++reason) {
            auto usage = usable(kind);
            usage.hasSurfaceCache = true;
            (reason == 0 ? usage.existingAllocation : reason == 1 ? usage.specialAddress
                : reason == 2 ? usage.auxiliaryStorage : reason == 3 ? usage.directDisplay
                : usage.usesTaskVM) = reason != 4;
            assert(choosePrimaryBacking(usage) == BackingKind::Native);
        }
    }
}

void testNativeSmall()
{
    auto texture = usable(ResourceKind::Texture);
    texture.size = 64 * MiB;
    assert(nativeSmallEligible(texture, 96 * MiB, 0));
    assert(nativeSmallEligible(texture, 96 * MiB, 32 * MiB));
    assert(!nativeSmallEligible(texture, 96 * MiB, 64 * MiB));
    assert(!nativeSmallEligible(texture, 0, 0));

    texture.size = 64 * MiB + 1;
    assert(!nativeSmallEligible(texture, 96 * MiB, 0));
    texture.size = 64 * MiB;
    texture.importsSurface = true;
    assert(!nativeSmallEligible(texture, 96 * MiB, 0));
    texture.importsSurface = false;
    texture.directDisplay = true;
    assert(!nativeSmallEligible(texture, 96 * MiB, 0));

    auto buffer = usable(ResourceKind::DataBuffer);
    buffer.size = 16 * MiB;
    assert(!nativeSmallEligible(buffer, 96 * MiB, 0));
}

void testResidency()
{
    auto change = updateResidency(Residency::Cold, true);
    assert(change.state == Residency::Wired && change.wired && !change.evicted && !change.rewired);
    change = updateResidency(Residency::Wired, false);
    assert(change.state == Residency::Evicted && !change.wired && change.evicted && !change.rewired);
    change = updateResidency(Residency::Evicted, true);
    assert(change.state == Residency::Wired && change.wired && !change.evicted && change.rewired);
    for (const auto state : {Residency::Cold, Residency::Wired, Residency::Evicted}) {
        change = updateResidency(state, state == Residency::Wired);
        assert(change.state == state && !change.wired && !change.evicted && !change.rewired);
    }
    assert(updateResidency(Residency::Cold, false).state == Residency::Cold);
    assert(updateResidency(Residency::Evicted, false).state == Residency::Evicted);
}

void testRegistryHash()
{
    // Page-aligned objects and objects at the same offset within each page
    // must not all land in one chain.
    for (uintptr_t offset : {0U, 0x200U, 0x800U}) {
        bool seen[256]{};
        for (uintptr_t i = 0; i < 256; ++i) {
            const auto bucket = registryHash(0x100000 + i * page + offset) % 256;
            assert(!seen[bucket]);
            seen[bucket] = true;
        }
    }
}

void testUnmapRange()
{
    int a{}, b{};
    UnmapRange range{&a, 2 * page, 4 * page};
    assert(range.committed() && range.contains(&a, 2 * page, 4 * page));
    assert(range.contains(&a, 5 * page, page));
    assert(!range.contains(&b, 2 * page, 4 * page));
    assert(!range.contains(nullptr, 2 * page, page));
    assert(!range.contains(&a, 2 * page, 0));
    assert(!range.contains(&a, page, page));
    assert(!range.contains(&a, 5 * page, page + 1));
    assert(!range.contains(&a, 6 * page, 1));
    assert(!range.contains(&a, 2 * page, UINT64_MAX));
    assert(!range.contains(&a, UINT64_MAX, 2));
    range.context = nullptr;
    assert(!range.committed() && !range.contains(&a, 2 * page, page));
    assert(range.address == 2 * page);
    range = {&b, 0, page};
    assert(!range.contains(&b, 0, page));
    range = {&a, UINT64_MAX - page + 1, page};
    assert(range.contains(&a, UINT64_MAX, 1));
    range.size++;
    assert(!range.contains(&a, UINT64_MAX, 1));
}

void testMappingList()
{
    int a{}, b{}, c{}, first{}, second{};
    MappingList list;
    TaskMapping extra1, extra2;
    TaskMapping* released = nullptr;
    assert(!list.find(&a) && !list.remove(&a, released) && !released);
    assert(list.add(&a, &first));
    assert(list.head == &list.local && list.find(&a)->task == &first);
    list.head->range = {&first, page, 2 * page};
    list.head->releasedAt = 9;
    assert(!list.add(&b, &second) && !list.find(&b));
    assert(list.add(&b, &second, &extra1));
    assert(list.add(&c, &first, &extra2));
    assert(list.find(&b) == &extra1 && list.find(&c) == &extra2);
    assert(list.remove(&a, released) && !released && !list.find(&a));
    assert(list.add(&a, &second));
    assert(list.find(&a) == &list.local && list.local.task == &second);
    assert(!list.local.range.committed() && !list.local.range.address && list.local.releasedAt == 0);
    assert(list.remove(&c, released) && released == &extra2);
    assert(list.remove(&a, released) && !released);
    assert(list.remove(&b, released) && released == &extra1);
    assert(!list.remove(&b, released) && !released && !list.head);

    // Free the backing with both kinds of records still present.
    assert(list.add(&a, &first) && list.add(&b, &second, &extra1));
    unsigned removed = 0, heap = 0;
    while (auto* item = list.head) {
        assert(list.remove(item->object, released));
        ++removed;
        if (released) { ++heap; }
    }
    assert(removed == 2 && heap == 1 && !list.local.object);
}

void testHotTextureOwnership()
{
    // Enumerate inconsistent native counts, missing tracking, active mappings
    // and mismatched tasks. There are only two usable ownership states.
    for (uint32_t retains = 0; retains <= 3; ++retains) {
        for (int32_t maps = -1; maps <= 2; ++maps) {
            for (uint32_t wires = 0; wires <= 2; ++wires) {
                for (int bits = 0; bits < 8; ++bits) {
                    HotTextureState state{retains, maps, wires, bool(bits & 1), bool(bits & 2), bool(bits & 4)};
                    const bool idle = retains == 1 && maps == 0 && wires == 0 && !state.tracked;
                    const bool orphan = retains == 2 && maps == 1 && wires == 1 && bits == 7;
                    assert(reusableTexture(state) == (idle || orphan));
                }
            }
        }
    }
}

void testMappedCacheAdmission()
{
    assert(!cacheableMappingSize(4 * MiB));
    assert(cacheableMappingSize(4 * MiB + page));
    assert(cacheableMappingSize(1920 * 1080 * 4));
    assert(cacheableMappingSize(2560 * 1440 * 4));
    assert(cacheableMappingSize(nativePoolLimit));
    assert(cacheableMappingSize(nativePoolLimit + page));
    assert(cacheableMappingSize(96 * MiB));
    assert(!cacheableMappingSize(96 * MiB + page));

    struct Entry {
        void*    memory;
        uint64_t size;
        uint64_t stamp;
        bool     medium;
    };
    int keys[9]{};
    Entry items[8]{};
    const auto select = [&](uint64_t size, bool medium) {
        uint64_t used = 0;
        for (const auto& item : items) { used += item.size; }
        return chooseCacheSlot(items, &keys[8], size, medium, used, 256 * MiB);
    };
    // A full cache of 4K entries cannot be displaced by a smaller fallback.
    for (size_t i = 0; i < 8; ++i) { items[i] = {&keys[i], 32 * MiB, i, false}; }
    assert(select(16 * MiB, true).index == 8);
    assert(select(32 * MiB, false).index == 0);
    assert(chooseCacheSlot(items, &keys[3], 32 * MiB, false, 256 * MiB, 256 * MiB).duplicate);
    items[7] = {};
    assert(select(16 * MiB, true).index == 7);
    items[7] = {&keys[7], 16 * MiB, 9, true};
    items[6] = {&keys[6], 8 * MiB, 8, true};
    items[5] = {};
    // The third slot can use the last byte of the 48 MiB class budget.
    assert(select(24 * MiB, true).index == 5);
    assert(select(32 * MiB, false).index == 5);
    items[5] = {&keys[5], 24 * MiB, 10, true};
    items[4] = {};
    // There is an empty slot and global headroom. A single victim still
    // has to free enough class bytes. Prefer the oldest sufficient victim.
    assert(select(8 * MiB, true).index == 6);
    assert(select(8 * MiB + page, true).index == 7);
    assert(select(24 * MiB, true).index == 5);
    items[5].size = 8 * MiB;
    assert(select(8 * MiB, true).index == 6); // no fourth slot, even at 40 MiB
    items[5].size = 16 * MiB;
    items[6].size = 16 * MiB;
    assert(select(24 * MiB, true).index == 8); // would need two victims
    items[6].size = 8 * MiB;
    items[4] = {&keys[4], 32 * MiB, 4, false};
    items[5] = {&keys[5], 72 * MiB, 10, false};
    // At 256 MiB, only the larger medium entry can make room for 16 MiB.
    assert(select(16 * MiB, true).index == 7);
    assert(select(24 * MiB, true).index == 8);
    assert(select(64 * MiB, false).index == 6);
    assert(!select(64 * MiB, false).duplicate);
}

void testMixedTextureRotation()
{
    // Request sizes measured by the Metal probe, including driver padding.
    constexpr uint64_t sizes[] = {8847360, 15728640, 24576000, 33423360};
    constexpr unsigned order[] = {0, 1, 3, 2, 0, 3, 1, 2, 3};
    static_assert(sizes[0] + sizes[1] + sizes[2] <= mediumMappedBudget);
    struct Entry {
        void*    memory;
        uint64_t size, stamp;
        bool     medium;
    };
    int keys[4]{};
    Entry items[8]{};
    uint64_t used = 0, tick = 0;
    unsigned misses[4]{};
    for (unsigned round = 0; round < 60; ++round) {
        for (auto id : order) {
            bool hit = false;
            for (auto& item : items) {
                if (item.memory == &keys[id]) {
                    used -= item.size;
                    item = {};
                    hit = true;
                    break;
                }
            }
            if (!hit) { ++misses[id]; }
            const bool medium = sizes[id] <= nativePoolLimit;
            const auto slot = chooseCacheSlot(items, &keys[id], sizes[id], medium, used, 256 * MiB);
            assert(!slot.duplicate && slot.index < 8 && !items[slot.index].memory);
            items[slot.index] = {&keys[id], sizes[id], ++tick, medium};
            used += sizes[id];
        }
    }
    for (auto count : misses) { assert(count == 1); }
}

void testReleaseScope()
{
    ReleaseScope<int*> scope;
    int thread{}, peer{}, first{}, second{};
    assert(scope.current(&thread) == nullptr);
    unsigned calls = 0;
    const auto ok = scope.run(&thread, &first, [&](void* object) {
        ++calls;
        assert(object == &first && scope.current(&thread) == &first);
        assert(scope.current(&peer) == nullptr);
        assert(!scope.run(&peer, &second, [&](void* nested) {
            ++calls;
            assert(nested == &second && scope.current(&peer) == nullptr);
            return false;
        }));
        assert(scope.run(&thread, &second, [&](void* nested) {
            ++calls;
            return nested == &second && scope.current(&thread) == &second;
        }));
        assert(scope.current(&thread) == &first);
        return false;
    });
    assert(!ok && calls == 3 && scope.current(&thread) == nullptr);
    assert(scope.run(&peer, &second, [&](void*) { return scope.current(&peer) == &second; }));
    assert(scope.current(&peer) == nullptr);
}

void testContiguousGroups()
{
    uint64_t addresses[256]{};
    for (size_t i = 0; i < 256; ++i) { addresses[i] = MiB + i * page; }
    auto groups = contiguousGroups(0, addresses, 256);
    assert(groups.runs == 1 && groups.pages == 256);
    assert(contiguousGroups(0, addresses, 15).pages == 0);
    assert(contiguousGroups(0, addresses, 31).pages == 16);
    assert(contiguousGroups(8, addresses, 32).pages == 0);
    assert(contiguousGroups(8, addresses + 1, 31).pages == 16);
    addresses[19] += page;
    groups = contiguousGroups(0, addresses, 64);
    assert(groups.runs == 2 && groups.pages == 48);
    for (size_t i = 0; i < 256; ++i) { addresses[i] = 2 * MiB - i * page; }
    assert(contiguousGroups(0, addresses, 256).runs == 0);
}

void testBudgets()
{
    assert(validAlignment(page, page) && validAlignment(2 * page, page));
    assert(validAlignment(UINT32_MAX / 2 + 1, page));
    assert(!validAlignment(page / 2, page) && !validAlignment(3 * page, page) && !validAlignment(0, page));
    assert(!validAlignment(UINT64_C(1) << 32, page));

    assert(wiredBudget(22 * GiB, 0) == 22 * GiB);
    assert(wiredBudget(22 * GiB, 768) == 768 * MiB);
    assert(wiredBudget(22 * GiB, 22 * 1024) == 22 * GiB);
    assert(wiredBudget(22 * GiB, UINT32_MAX) == 22 * GiB);

    assert(singleAllocationBudget(2 * GiB, 22 * GiB, page) == 2 * GiB);
    assert(singleAllocationBudget(UINT64_MAX, 22 * GiB, page) == 16 * GiB + 512 * MiB);
    assert(singleAllocationBudget(UINT64_MAX, 4 * page + 1, page) == 3 * page);
    assert(singleAllocationBudget(UINT64_MAX, 3, page) == 0);

    assert(recommendedWorkingSet(22 * GiB, page) == 16 * GiB + 512 * MiB);
    assert(recommendedWorkingSet(8 * page + 2 * page - 1, page) % (2 * page) == 0);
    assert(glCommandBudgetKiB(22 * GiB, page) == 8650752);
    assert(glCommandBudgetKiB(UINT64_MAX, page) == UINT32_MAX);
}

void testCarveOuts()
{
    for (const uint64_t ram : {8 * GiB, 16 * GiB, 32 * GiB, 64 * GiB}) {
        for (const uint64_t uma : {512 * MiB, 1 * GiB, 2 * GiB, 3 * GiB, 4 * GiB, 8 * GiB}) {
            if (uma >= ram / 2) { continue; }
            const auto wired = (ram - uma) * 3 / 4;
            const auto ws    = recommendedWorkingSetForUMA(wired, uma, page);
            const auto gl    = glCommandBudgetKiBForUMA(wired, uma, page);
            assert(ws == 0 || ws > uma);
            assert(gl == 0 || gl > nativeGLCommandBudgetKiB(uma));
            if (ram >= 16 * GiB && uma <= 2 * GiB) {
                assert(ws > uma && gl != 0);
            }
        }
    }
    assert(recommendedWorkingSetForUMA((8 * GiB - 4 * GiB) * 3 / 4, 4 * GiB, page) == 0);
    assert(glCommandBudgetKiBForUMA((8 * GiB - 4 * GiB) * 3 / 4, 4 * GiB, page) == 0);
    assert(nativeGLCommandBudgetKiB(512 * MiB) == 256 * 1024);
    assert(nativeGLCommandBudgetKiB(2 * GiB) == 1536 * 1024);
    assert(nativeGLCommandBudgetKiB(0) == 0);
}

void testPoolBuckets()
{
    // Model OS-visible physical memory after a firmware carve-out, including
    // configurations just below and exactly on the 12 GiB / 4 GiB gates.
    for (const unsigned ram : {0U, 4U, 8U, 12U, 16U, 24U, 32U, 48U, 64U, 96U, 128U}) {
        for (const unsigned reserved : {0U, 512U, 1024U, 2048U, 3072U, 4096U, 8192U}) {
            if (reserved > ram * 1024) { continue; }
            const auto visible = (ram * 1024 - reserved) * MiB;
            for (const unsigned budget : {0U, 2048U, 4095U, 4096U, 8192U, 32768U}) {
                const bool expected = visible >= 12 * GiB && (budget == 0 || budget >= 4096);
                assert(largePoolBuckets(visible, budget) == expected);
            }
        }
    }
    assert(!largePoolBuckets(12 * GiB - page, 0));
    assert(largePoolBuckets(12 * GiB, 4096));
    assert(!largePoolBuckets(0, 0));
    assert(!largePoolBuckets(8 * GiB, 0));
    assert(!largePoolBuckets(8 * GiB - 512 * MiB, 0));
    assert(largePoolBuckets(16 * GiB - 512 * MiB, 0));
    assert(largePoolBuckets(64 * GiB, 0));
    assert(largePoolBuckets(64 * GiB, 4096));
    assert(!largePoolBuckets(64 * GiB, 4095));
    assert(!largePoolBuckets(64 * GiB, 768));
}

void testTelemetryBuckets()
{
    assert(latencyBucket(0) == 0 && latencyBucket(100000) == 0);
    assert(latencyBucket(100001) == 1 && latencyBucket(250000) == 1);
    assert(latencyBucket(16000000) == 7 && latencyBucket(16000001) == 8);
    assert(latencyBucket(UINT64_MAX) == latencyBucketCount - 1);

    assert(sizeBucket(1) == 0 && sizeBucket(64 * 1024) == 0);
    assert(sizeBucket(64 * 1024 + 1) == 1 && sizeBucket(64 * MiB) == 5);
    assert(sizeBucket(1024 * MiB) == 7 && sizeBucket(1024 * MiB + 1) == 8);

    assert(lifetimeBucket(1000000) == 0 && lifetimeBucket(1000001) == 1);
    assert(lifetimeBucket(600000000000ULL) == 6 && lifetimeBucket(600000000001ULL) == 7);

    assert(batchBucket(0) == 0 && batchBucket(1) == 0);
    assert(batchBucket(2) == 1 && batchBucket(255) == 7 && batchBucket(256) == 8);
    assert(batchBucket(257) == batchBucketCount - 1);
}

void testGLResourceBudgetPatch()
{
    uint8_t pageData[4096] {};
    constexpr size_t offset = 137;
    for (size_t i = 0; i < sizeof(GLResourceBudgetPatch::Find); ++i) {
        pageData[offset + i] = GLResourceBudgetPatch::Find[i];
    }

    size_t found = 0;
    assert(GLResourceBudgetPatch::find(pageData, sizeof(pageData), found));
    assert(found == offset);
    for (size_t i = 0; i < sizeof(GLResourceBudgetPatch::Find); ++i) {
        pageData[offset + 50 + i] = GLResourceBudgetPatch::Find[i];
    }
    assert(!GLResourceBudgetPatch::find(pageData, sizeof(pageData), found));
}

} // namespace

int main()
{
    testPlacement();
    testNativeSmall();
    testResidency();
    testRegistryHash();
    testUnmapRange();
    testMappingList();
    testHotTextureOwnership();
    testMappedCacheAdmission();
    testMixedTextureRotation();
    testReleaseScope();
    testContiguousGroups();
    testBudgets();
    testCarveOuts();
    testPoolBuckets();
    testTelemetryBuckets();
    testGLResourceBudgetPatch();
    std::puts("test_memory_policy: PASS");
    return 0;
}
