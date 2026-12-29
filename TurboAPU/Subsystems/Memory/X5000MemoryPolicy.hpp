//
//  X5000MemoryPolicy.hpp
//  TurboAPU
//
//  Copyright (c) 2026 weachy.
//  SPDX-License-Identifier: BSD-3-Clause
//
//  X5000 Unified Memory placement, residency and budget rules. Free of kernel
//  headers so host tests can exercise the policy directly.
//

#pragma once

#include <stdint.h>
#include <stddef.h>

namespace TurboAPU::VegaGfx9::X5000Memory
{

    constexpr uint64_t MiB                 = 1ULL << 20;
    constexpr uint64_t nativeSmallMaxBytes = 64 * MiB;

    // Fixed buckets keep the sysctl surface small while preserving the long tail that averages hide.
    constexpr size_t   latencyBucketCount = 9;
    constexpr uint64_t latencyBucketLimits[latencyBucketCount] = {
        100000, 250000, 500000, 1000000, 2000000, 4000000, 8000000, 16000000, UINT64_MAX,
    };
    constexpr size_t   sizeBucketCount = 9;
    constexpr uint64_t sizeBucketLimits[sizeBucketCount] = {
        64ULL << 10, 256ULL << 10, 1 * MiB, 4 * MiB, 16 * MiB, 64 * MiB, 256 * MiB, 1024 * MiB, UINT64_MAX,
    };
    constexpr size_t   lifetimeBucketCount = 8;
    constexpr uint64_t lifetimeBucketLimits[lifetimeBucketCount] = {
        1000000, 10000000, 100000000, 1000000000, 10000000000ULL, 60000000000ULL, 600000000000ULL, UINT64_MAX,
    };
    constexpr size_t   batchBucketCount = 9;
    constexpr uint64_t batchBucketLimits[batchBucketCount] = {1, 3, 7, 15, 31, 63, 127, 255, 256};

    constexpr size_t bucketFor(const uint64_t value, const uint64_t* const limits, const size_t count)
    {
        for (size_t bucket = 0; bucket < count; bucket++) {
            if (value <= limits[bucket]) { return bucket; }
        }
        return count - 1;
    }

    constexpr size_t latencyBucket(const uint64_t ns)
    {
        return bucketFor(ns, latencyBucketLimits, latencyBucketCount);
    }

    constexpr size_t sizeBucket(const uint64_t bytes)
    {
        return bucketFor(bytes, sizeBucketLimits, sizeBucketCount);
    }

    constexpr size_t lifetimeBucket(const uint64_t ns)
    {
        return bucketFor(ns, lifetimeBucketLimits, lifetimeBucketCount);
    }

    constexpr size_t batchBucket(const uint64_t count)
    {
        return bucketFor(count, batchBucketLimits, batchBucketCount);
    }

    // IOAccel objects can be zone-aligned. Mix in the page number so objects at
    // the same offset in successive pages do not form a single long chain.
    constexpr size_t registryHash(const uintptr_t address)
    {
        return (address >> 4) ^ (address >> 12) ^ (address >> 20);
    }

    struct ContiguousGroups
    {
        uint32_t runs{0};
        uint32_t pages{0};
    };

    // Only a 128-byte-aligned run of 16 PTEs can cover a complete 64 KiB group.
    // This counts potential groups for diagnostics. PTEs remain 4 KiB.
    inline ContiguousGroups contiguousGroups(const uint64_t firstEntry, const uint64_t* addresses,
                                              const uint32_t count)
    {
        ContiguousGroups groups{};
        const uint32_t first = (0U - static_cast<uint32_t>(firstEntry >> 3)) & 15U;
        for (uint32_t i = first; i + 16 <= count;) {
            const auto base = addresses[i];
            if ((base & 0xFFFF) != 0 || addresses[i + 15] != base + 15 * 4096) {
                i += 16;
                continue;
            }
            uint32_t end = i + 1;
            while (end < count && addresses[end] == base + uint64_t{4096} * (end - i)) { ++end; }
            const auto pages = (end - i) & ~15U;
            if (pages != 0) {
                ++groups.runs;
                groups.pages += pages;
            }
            i += pages != 0 ? pages : 16;
        }
        return groups;
    }

    // A VA only identifies a mapping within its page table. Native allocations in
    // another address space can have exactly the same base and length.
    struct UnmapRange
    {
        const void* context{nullptr};
        uint64_t    address{0};
        uint64_t    size{0};

        // Keep the address after release for same-VA recommit accounting.
        constexpr bool committed() const { return context != nullptr; }

        constexpr bool contains(const void* vm, const uint64_t va, const uint64_t length) const
        {
            return committed() && context == vm && address != 0 && va >= address && length != 0
                   && length <= size && va - address <= size - length && size - 1 <= UINT64_MAX - address;
        }
    };

    struct TaskMapping
    {
        void*        object{nullptr};
        const void*  task{nullptr};
        TaskMapping* next{nullptr};
        UnmapRange   range{};
        uint64_t     releasedAt{0};
    };

    // Accessed under the backing lock or after detaching the entire backing.
    // Most backings have only one mapping. Keep that slot in the backing and
    // allocate additional records only for simultaneous mappings.
    struct MappingList
    {
        TaskMapping* head{nullptr};
        TaskMapping  local{};

        TaskMapping* find(const void* object) const
        {
            auto* item = head;
            while (item && item->object != object) { item = item->next; }
            return item;
        }

        bool add(void* object, const void* task, TaskMapping* extra = nullptr)
        {
            if (!extra && local.object) { return false; }
            auto* const item = extra ? extra : &local;
            *item = {object, task, head};
            head  = item;
            return true;
        }

        // Only a separately allocated record can escape the lock for IOFree.
        bool remove(const void* object, TaskMapping*& toFree)
        {
            toFree = nullptr;
            auto** link = &head;
            while (*link && (*link)->object != object) { link = &(*link)->next; }
            auto* const item = *link;
            if (!item) { return false; }
            *link = item->next;
            if (item == &local) { local = {}; }
            else { toFree = item; }
            return true;
        }
    };

    // Only the owning thread can read or change the mapping during the synchronous
    // release. A competing thread simply runs the native writer. Nesting on the
    // owner temporarily hides the outer mapping, even for an unmanaged release.
    template<typename Thread>
    class ReleaseScope
    {
        Thread owner{nullptr};
        void*  mapping{nullptr};

    public:
        void* current(Thread thread) const
        {
            return thread != nullptr && __atomic_load_n(&owner, __ATOMIC_ACQUIRE) == thread ? mapping : nullptr;
        }

        template<typename Release>
        bool run(Thread thread, void* object, Release release)
        {
            if (thread == nullptr) { return release(object); }
            Thread expected = nullptr;
            const bool outer = __atomic_compare_exchange_n(&owner, &expected, thread, false, __ATOMIC_ACQ_REL,
                                                           __ATOMIC_ACQUIRE);
            if (!outer && expected != thread) { return release(object); }
            auto* const previous = mapping;
            mapping              = object;
            const bool result    = release(object);
            mapping              = previous;
            if (outer) { __atomic_store_n(&owner, static_cast<Thread>(nullptr), __ATOMIC_RELEASE); }
            return result;
        }
    };

    enum class ResourceKind : uint8_t
    {
        DataBuffer   = 0x0A,
        Texture      = 0x40,
        SurfaceAlias = 0x82,
        Surface      = 0xC0,
    };

    enum class BackingKind : uint8_t
    {
        Native,
        Buffer,
        Texture,
        Surface,
    };

    // The cache consumes the reference that the caller is releasing. A mapped
    // texture may have exactly one other reference, held by an idle orphan.
    // Never infer that ownership from a retain count alone.
    struct HotTextureState
    {
        uint32_t retains;
        int32_t  mappings;
        uint32_t wires;
        bool     tracked;
        bool     uniqueOrphan;
        bool     sameAddressSpace;
    };

    constexpr bool reusableTexture(const HotTextureState& state)
    {
        if (state.retains == 1) {
            return state.mappings == 0 && state.wires == 0 && !state.tracked;
        }
        return state.retains == 2 && state.mappings == 1 && state.wires == 1 && state.tracked
               && state.uniqueOrphan && state.sameAddressSpace;
    }

    constexpr uint64_t nativePoolLimit = 24 * MiB;
    constexpr uint64_t maxCachedTexture = 96 * MiB;
    // Three common render sizes can coexist within the former two-entry byte limit.
    constexpr size_t   mediumMappedSlots  = 3;
    constexpr uint64_t mediumMappedBudget = 2 * nativePoolLimit;

    // Only applies to a texture with one retained mapping. The single-reference
    // path and the native-small placement decision are independent of this rule.
    constexpr bool cacheableMappingSize(uint64_t size)
    {
        return size > 4 * MiB && size <= maxCachedTexture;
    }

    struct CacheSlot
    {
        size_t index;
        bool   duplicate;
    };

    // Called under the cache lock. Count is the no-slot sentinel. A medium
    // mapped texture may replace only another such texture and only if that
    // one eviction suffices. Other requests reclaim these slots first.
    template<typename Entry, size_t Count>
    inline CacheSlot chooseCacheSlot(const Entry (&entries)[Count], const void* memory, uint64_t size,
                                     bool medium, uint64_t used, uint64_t budget)
    {
        if (used > budget || size > budget) { return {Count, false}; }
        auto available = budget - used;
        if (medium) {
            // Apply both limits to empty slots and to victim selection. Read the
            // eight entries here so lookup and flush need no extra bookkeeping.
            auto remaining = mediumMappedBudget;
            for (const auto& item : entries) {
                if (!item.memory || !item.medium) { continue; }
                if (item.size > remaining) { return {Count, false}; }
                remaining -= item.size;
            }
            if (remaining < available) { available = remaining; }
        }
        size_t empty = Count, oldest = Count, oldestMedium = Count, mediums = 0;
        for (size_t i = 0; i < Count; ++i) {
            const auto& item = entries[i];
            if (item.memory == memory) { return {Count, true}; }
            if (!item.memory) {
                empty = i;
                continue;
            }
            if (item.medium) {
                ++mediums;
                if (medium && size > available && item.size < size - available) { continue; }
                if (oldestMedium == Count || item.stamp < entries[oldestMedium].stamp) { oldestMedium = i; }
            }
            else if (!medium && (oldest == Count || item.stamp < entries[oldest].stamp)) { oldest = i; }
        }
        if (empty != Count && size <= available && (!medium || mediums < mediumMappedSlots)) {
            return {empty, false};
        }
        return {oldestMedium != Count ? oldestMedium : oldest, false};
    }

    enum class Residency : uint8_t
    {
        Cold,
        Wired,
        Evicted,
    };

    struct ResidencyChange
    {
        Residency state;
        bool      wired;
        bool      evicted;
        bool      rewired;
    };

    constexpr ResidencyChange updateResidency(const Residency state, const bool wired)
    {
        if (wired && state != Residency::Wired) { return {Residency::Wired, true, false, state == Residency::Evicted}; }
        if (!wired && state == Residency::Wired) { return {Residency::Evicted, false, true, false}; }
        return {state, false, false, false};
    }

    struct Requirements
    {
        ResourceKind kind;
        bool         existingAllocation;
        bool         specialAddress;
        bool         auxiliaryStorage;
        bool         importsSurface;
        bool         directDisplay;
        bool         hasSurfaceCache;
        bool         hasLinearClientBuffer;
        bool         usesTaskVM;
        uint64_t     size{0};
    };

    constexpr BackingKind choosePrimaryBacking(const Requirements& usage)
    {
        if (!usage.usesTaskVM || usage.existingAllocation || usage.specialAddress || usage.auxiliaryStorage
            || usage.directDisplay)
        {
            return BackingKind::Native;
        }

        switch (usage.kind) {
            case ResourceKind::DataBuffer: return BackingKind::Buffer;
            case ResourceKind::Texture   : return usage.importsSurface ? BackingKind::Native : BackingKind::Texture;
            case ResourceKind::Surface:
                if (usage.hasSurfaceCache) { return BackingKind::Surface; }
                if (usage.hasLinearClientBuffer && !usage.importsSurface) { return BackingKind::Buffer; }
                return BackingKind::Native;
            case ResourceKind::SurfaceAlias: return BackingKind::Native;
        }
        return BackingKind::Native;
    }

    constexpr bool nativeSmallEligible(const Requirements& usage, const uint64_t budgetBytes, const uint64_t usedBytes)
    {
        if (choosePrimaryBacking(usage) == BackingKind::Native || usage.kind != ResourceKind::Texture || usage.size == 0
            || usage.size > nativeSmallMaxBytes || budgetBytes == 0 || usedBytes > budgetBytes)
        {
            return false;
        }
        return usage.size <= budgetBytes - usedBytes;
    }

    constexpr bool validAlignment(const uint64_t alignment, const uint64_t pageSize)
    {
        return alignment >= pageSize && alignment <= UINT32_MAX && (alignment & (alignment - 1)) == 0;
    }

    constexpr uint64_t wiredBudget(const uint64_t native, const uint32_t requestedMiB)
    {
        const auto requested = static_cast<uint64_t>(requestedMiB) * MiB;
        return requestedMiB != 0 && requested < native ? requested : native;
    }

    constexpr uint64_t singleAllocationBudget(const uint64_t native, const uint64_t wired, const uint64_t pageSize)
    {
        const auto limit = (wired - (wired / 4 + (wired % 4 != 0))) & ~(pageSize - 1);
        return native < limit ? native : limit;
    }

    constexpr uint64_t recommendedWorkingSet(const uint64_t wired, const uint64_t pageSize)
    {
        return singleAllocationBudget(UINT64_MAX, wired, pageSize * 2);
    }

    // The large pool buckets keep up to about 200 MiB wired (the pool refills each bucket to 24 descriptors and keeps
    // returned ones up to its capacity). They are used on 16 GB machines and larger, unless the residency budget was
    // lowered below 4 GiB. The threshold sits at 12 GiB because firmware may report RAM minus the carve-out; an
    // unknown RAM size keeps the native buckets.
    constexpr uint64_t largeBucketMinimumRAM       = 12ULL << 30;
    constexpr uint32_t largeBucketMinimumBudgetMiB = 4096;
    constexpr bool     largePoolBuckets(const uint64_t physicalBytes, const uint32_t requestedBudgetMiB)
    {
        return physicalBytes >= largeBucketMinimumRAM
               && (requestedBudgetMiB == 0 || requestedBudgetMiB >= largeBucketMinimumBudgetMiB);
    }

    constexpr uint32_t glCommandBudgetKiB(const uint64_t wired, const uint64_t pageSize)
    {
        const auto kib = recommendedWorkingSet(wired, pageSize) / (2 * 1024);
        return kib <= UINT32_MAX ? static_cast<uint32_t>(kib) : UINT32_MAX;
    }

    // Carve-out aware variants. A machine with a large BIOS UMA carve-out (3 GiB and more) but little RAM can have a
    // native budget that is already larger than what unified memory would publish; then 0 is returned and the driver
    // keeps its native budget (the budget bits stay unset in the device configuration).
    constexpr uint64_t recommendedWorkingSetForUMA(const uint64_t wired, const uint64_t nativeVramBytes,
                                                   const uint64_t pageSize)
    {
        const auto budget = recommendedWorkingSet(wired, pageSize);
        return budget > nativeVramBytes ? budget : 0;
    }

    // The native OpenGL resource list budget: max(totalKiB - 512 MiB, totalKiB / 2).
    constexpr uint64_t nativeGLCommandBudgetKiB(const uint64_t nativeVramBytes)
    {
        const uint64_t vramKiB = nativeVramBytes / 1024;
        const uint64_t half    = vramKiB / 2;
        return vramKiB > 512ULL * 1024 && vramKiB - 512ULL * 1024 > half ? vramKiB - 512ULL * 1024 : half;
    }

    constexpr uint32_t glCommandBudgetKiBForUMA(const uint64_t wired, const uint64_t nativeVramBytes,
                                                const uint64_t pageSize)
    {
        const auto kib = glCommandBudgetKiB(wired, pageSize);
        return kib > nativeGLCommandBudgetKiB(nativeVramBytes) ? kib : 0;
    }

} // namespace TurboAPU::VegaGfx9::X5000Memory
