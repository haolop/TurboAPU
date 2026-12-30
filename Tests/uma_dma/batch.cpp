// Copyright (c) 2026 cwr31.
// SPDX-License-Identifier: BSD-3-Clause
// Exercise the real PTE callbacks without a GPU. Each pool records the entries
// written by the batched path and the native fallback in submission order.
#include <Subsystems/Memory/X5000MemoryPolicy.hpp>
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <tuple>
#include <vector>

using namespace TurboAPU::VegaGfx9;
using UInt64 = uint64_t;
using UInt32 = uint32_t;
using mach_vm_address_t = uintptr_t;
using thread_t = void*;
constexpr UInt64 PAGE_SIZE = 4096;
int owner, other;
thread_t current = &owner;
thread_t current_thread() { return current; }
void increment(UInt64& value) { ++value; }
void updateMaximum(UInt64& value, UInt64 next) { value = std::max(value, next); }
struct StageTimer { template<class... T> StageTimer(T&...) {} };
struct Pool {
    UInt32 words[516];
    unsigned reserved;
    bool fail;
};
struct Context { Pool* pool; };
Pool first{}, second{};
Context a{&first}, b{&second}, shared{&first};
template<class T> T getMember(void* ptr, unsigned offset) {
    assert(offset == 0x30);
    return static_cast<Context*>(ptr)->pool;
}
bool isManaged(void*) { return true; }
bool unmapPTEReady = true;
bool managedUnmapRange(void*, UInt64, UInt64) { return true; }
#define FunctionCast(fn, addr) reinterpret_cast<decltype(&fn)>(addr)
#include "hooks.inc"

using Entry = std::tuple<Pool*, UInt64, UInt64>;
std::vector<Entry> expected, written;
bool submitFlag;
unsigned nativeEnds, cases;

void write(void* context, UInt64 dest, UInt64 count, UInt64 addr, UInt64 flags, UInt64 step) {
    auto* pool = getMember<Pool*>(context, 0x30);
    for (unsigned i = 0; i < count; ++i) {
        written.emplace_back(pool, dest + i * 8, (addr + i * step) | flags);
    }
}
UInt32* reserve(void* pool, UInt32 count) {
    auto* p = static_cast<Pool*>(pool);
    assert(count <= 516);
    if (p->fail) {
        return nullptr;
    }
    p->reserved = count;
    return p->words;
}
void commit(void* pool, UInt32* end) {
    auto* p = static_cast<Pool*>(pool);
    const auto* words = p->words;
    assert(end == words + p->reserved && words[0] == 2 && p->reserved == 5 + words[3]);
    const UInt64 dest = words[1] | (UInt64(words[2]) << 32);
    for (unsigned i = 0; i < (words[3] + 1) / 2; ++i) {
        const UInt64 value = words[4 + 2 * i] | (UInt64(words[5 + 2 * i]) << 32);
        written.emplace_back(p, dest + 8 * i, value);
    }
}
void submit(void* pool, UInt64) {
    assert(!pteBatch.count || pteBatch.pool != pool);
}
void end(void* context, bool submit) {
    ++nativeEnds;
    assert(submit == submitFlag);
    if (context == &a && current == &owner && pteBatchUnmap) {
        assert(!pteBatch.count && written == expected);
    }
}
void add(Context& ctx, unsigned index, unsigned count = 1) {
    const UInt64 dest = 0x123400000000ULL + index * 8ULL;
    const UInt64 addr = 0x543200000000ULL + index * PAGE_SIZE;
    for (unsigned i = 0; i < count; ++i) {
        expected.emplace_back(ctx.pool, dest + i * 8, (addr + i * PAGE_SIZE) | 7);
    }
    updatePTEs(&ctx, dest, count, addr, 7, PAGE_SIZE);
}
void begin(bool unmap, bool fail) {
    first.fail = second.fail = fail;
    pteOwner = &owner;
    pteDepth = 1;
    pteBatchUnmap = unmap;
    expected.clear();
    written.clear();
    nativeEnds = 0;
}
void finish() {
    flushPTEBatch();
    flushPTEBatch();
    assert(!pteBatch.count && written == expected);
    ++cases;
}
UInt64 nativeMapVMPT(void* ctx, void*, UInt32, UInt32, UInt64, UInt64, UInt64) {
    add(*static_cast<Context*>(ctx), 0);
    return 1;
}
UInt64 nativeUnmap(void* ctx, UInt64, UInt64) {
    if (ctx == &a) {
        add(a, 0);
        unmapVA(&b, 0, PAGE_SIZE);
        assert(pteBatch.count == 1 && written.empty());
        add(a, 1);
    }
    endDMAUpdatesHook(ctx, submitFlag);
    return 0;
}
UInt64 nativeMap(void* ctx, UInt64, void*, UInt64, UInt64, UInt32) {
    mapVMPT(ctx, nullptr, 0, 0, 0, 0, 0);
    assert(!pteBatch.count && written == expected);
    endDMAUpdatesHook(ctx, submitFlag);
    return 0;
}

void checkBoundaries(bool unmap, bool fail) {
    for (Context* ctx : {&a, &b, &shared}) {
        begin(unmap, fail);
        add(a, 0);
        endDMAUpdatesHook(ctx, submitFlag);
        assert(nativeEnds == 1);
        assert((pteBatch.count == 0) == (unmap && ctx == &a));
        finish();
    }
    begin(unmap, fail);
    add(a, 0);
    current = &other;
    endDMAUpdatesHook(&a, submitFlag);
    current = &owner;
    assert(pteBatch.count == 1 && written.empty() && nativeEnds == 1);
    finish();

    begin(unmap, fail);
    endDMAUpdatesHook(&a, submitFlag);
    assert(nativeEnds == 1 && written.empty());
    finish();
    begin(unmap, fail);
    add(a, 0);
    submitPoolHook(&second, 0);
    assert(pteBatch.count == 1);
    submitPoolHook(&first, 0);
    assert(!pteBatch.count);
    finish();
    for (Context* ctx : {&b, &shared}) {
        begin(unmap, fail);
        add(a, 0);
        add(*ctx, 1);
        assert(pteBatch.count == 1 && pteBatch.context == ctx && written.size() == 1);
        submitPoolHook(ctx->pool, 0);
        finish();
    }
    begin(unmap, fail);
    add(a, 0);
    add(a, 1, 2);
    assert(!pteBatch.count);
    finish();
    begin(unmap, fail);
    pteDepth = 0;
    mapVMPT(&a, nullptr, 0, 0, 0, 0, 0);
    assert(!pteBatch.count && written == expected);
    endDMAUpdatesHook(&a, submitFlag);
    finish();
    for (unsigned n : {1U, 255U, 256U, 257U, 512U}) {
        begin(unmap, fail);
        const auto batchesBefore = pteBatches;
        const auto fallbacksBefore = pteFallbacks;
        const unsigned runs = (n + 255) / 256;
        for (unsigned i = 0; i < n; ++i) {
            add(a, i);
        }
        assert(pteBatch.count == (n - 1) % 256 + 1);
        submitPoolHook(&first, 0);
        assert(pteBatches - batchesBefore == (fail ? 0U : runs));
        assert(pteFallbacks - fallbacksBefore == (fail ? runs : 0U));
        assert(written == expected);
        finish();
    }
}

int main() {
    originalPTEUpdate = uintptr_t(write);
    originalPoolReserve = uintptr_t(reserve);
    originalPoolSubmit = uintptr_t(submit);
    originalEndDMAUpdate = uintptr_t(end);
    originalMapVMPT = uintptr_t(nativeMapVMPT);
    originalUnmapVA = uintptr_t(nativeUnmap);
    originalMapVA = uintptr_t(nativeMap);
    poolCommit = commit;
    // Two submit flags, two reserve outcomes, 15 map and 15 unmap cases plus two outer calls.
    for (bool flag : {false, true}) {
        submitFlag = flag;
        for (bool fail : {false, true}) {
            checkBoundaries(false, fail);
            checkBoundaries(true, fail);
            begin(true, fail);
            pteOwner = nullptr;
            pteDepth = 0;
            unmapVA(&a, 0, PAGE_SIZE);
            assert(!pteOwner && !pteDepth && !pteBatch.count && nativeEnds == 2);
            finish();
            begin(false, fail);
            pteOwner = nullptr;
            pteDepth = 0;
            mapVA(&a, 0, &a, 0, PAGE_SIZE, 0);
            assert(!pteOwner && !pteDepth && !pteBatch.count && nativeEnds == 1);
            finish();
        }
    }
    assert(cases == 128);
    std::printf("UMA DMA replay: %u cases passed\n", cases);
}
