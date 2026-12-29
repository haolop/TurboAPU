#!/usr/bin/env python3
# Copyright (c) 2026 weachy.
# SPDX-License-Identifier: BSD-3-Clause
"""Host-only, single-thread comparison of the actual v0.7.4 and checkout unmap predicates."""

from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[1]
SRC = "TurboAPU/Subsystems/Memory/X5000Memory.cpp"
OUT = ROOT / "build/uma-lookup"


def extract(source, old):
    def part(start, end):
        pos = source.index(start)
        return source[pos:source.index(end, pos)]
    types = part("    struct TaskMapping" if old else "    using X5000Memory::TaskMapping;",
                 "    struct NativeSmallEntry")
    buckets = re.search(r"Backing\*\s+backingBuckets\[\d+\]\{\};", source).group()
    lookup = part("    Backing*& bucketFor", "    TaskMapping** findMapping" if old else "    void mappingAdded")
    check = part("    bool managedUnmapRange(", "    NativeSmallEntry*& nativeSmallBucket")
    return types + buckets + "\n" + lookup + check


PRELUDE = r"""
#include <Subsystems/Memory/X5000MemoryPolicy.hpp>
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <random>
#include <vector>
using namespace TurboAPU::VegaGfx9;
using X5000Memory::BackingKind;
using X5000Memory::Residency;
using UInt64 = uint64_t;
#define arrsize(x) (sizeof(x) / sizeof((x)[0]))
std::atomic_flag lock = ATOMIC_FLAG_INIT;
auto* backingLock = &lock;
void IOSimpleLockLock(std::atomic_flag* l) { while(l->test_and_set(std::memory_order_acquire)) {} }
void IOSimpleLockUnlock(std::atomic_flag* l) { l->clear(std::memory_order_release); }
int owner;
int* current_thread() {return &owner;}
X5000Memory::ReleaseScope<int*> releaseScope;
struct MockMap { void* memory; void* task; };
constexpr size_t mappingMemory = offsetof(MockMap, memory);
constexpr size_t mappingTask = offsetof(MockMap, task);
template<class T> T getMember(void* record, size_t offset) {
    T value;
    std::memcpy(&value, static_cast<char*>(record) + offset, sizeof(value));
    return value;
}
"""

HARNESS = r"""
constexpr size_t attempts = 32768;
constexpr UInt64 length = 32 * 1024 * 1024;
constexpr UInt64 va(size_t i) { return length * (i + 1); }
int task, context, other;
struct Key { alignas(16) unsigned char bytes[144]; };

[[gnu::noinline]] bool before(MockMap*, UInt64 address) {
    return old::managedUnmapRange(address, length);
}
[[gnu::noinline]] bool after(MockMap* map, UInt64 address) {
    // Include the cost of claiming and releasing the new scope each time.
    return releaseScope.run(current_thread(), map, [address](void*) {
        return updated::managedUnmapRange(&context, address, length);
    });
}

void test(size_t size) {
    std::fill_n(old::backingBuckets, arrsize(old::backingBuckets), nullptr);
    std::fill_n(updated::backingBuckets, arrsize(updated::backingBuckets), nullptr);
    std::vector<Key> keys(size * 2);
    std::vector<MockMap> maps(size * 2);
    std::vector<old::Backing> a(size);
    std::vector<old::TaskMapping> nodes(size);
    std::vector<updated::Backing> b(size);
    for (size_t i = 0; i < size * 2; ++i) {
        maps[i] = {&keys[i], &task};
        if (i >= size) {continue;}
        auto& headA = old::bucketFor(&keys[i]);
        nodes[i] = {&maps[i], &task, nullptr, va(i), length, 0, true};
        a[i].memory = &keys[i]; a[i].next = headA; a[i].mappings = &nodes[i];
        headA = &a[i];
        auto& headB = updated::bucketFor(&keys[i]);
        b[i].memory = &keys[i]; b[i].next = headB;
        bool added = b[i].mappings.add(&maps[i], &task);
        assert(added);
        b[i].mappings.head->range = {&context, va(i), length};
        headB = &b[i];
    }
    // Equal VA, wrong VM. The old function has no VM argument.
    assert(before(&maps[0], va(0)));
    assert(!releaseScope.run(current_thread(), &maps[0], [](void*) {
        return updated::managedUnmapRange(&other, va(0), length);
    }));
    std::mt19937 rng(4750);
    std::vector<size_t> order(attempts);
    for (auto& i : order) { i = rng() % size; }
    for (bool miss : {false, true}) {
        auto timeOne = [&](bool next) {
            const auto query = next ? after : before;
            size_t hits = 0;
            const auto start = std::chrono::steady_clock::now();
            for (auto id : order) {
                size_t i = id + (miss ? size : 0);
                hits += query(&maps[i], va(i));
            }
            const auto end = std::chrono::steady_clock::now();
            assert(hits == (miss ? 0 : attempts));
            return std::chrono::duration<double, std::nano>(end - start).count() / attempts;
        };
        timeOne(false); timeOne(true);
        for (int r = 0; r < 8; ++r) {
            double first = timeOne(r % 2), second = timeOne(!(r % 2));
            std::printf("%zu,%s,%d,%zu,%.3f,%.3f\n", size, miss ? "miss" : "hit", r + 1, attempts,
                        r % 2 ? second : first, r % 2 ? first : second);
        }
    }
}

int main() {
    std::puts("records,query,trial,queries,old_ns_per_query,new_ns_per_query");
    for (size_t size : {128U, 512U, 1536U}) { test(size); }
}
"""


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    original = subprocess.check_output(["git", "show", "v0.7.4:" + SRC], cwd=ROOT, text=True)
    current = (ROOT / SRC).read_text()
    code = (PRELUDE + "namespace old {\n" + extract(original, True) + "}\nnamespace updated {\n"
            + extract(current, False) + "}\n" + HARNESS)
    path = OUT / "lookup.cpp"
    path.write_text(code)
    exe = OUT / "lookup"
    subprocess.run(["clang++", "-std=c++17", "-O2", "-Wall", "-Werror", "-ITurboAPU",
                    str(path), "-o", str(exe)], check=True, cwd=ROOT)
    result = subprocess.check_output([str(exe)], text=True)
    (OUT / "lookup.csv").write_text(result)
    print(result, end="")


if __name__ == "__main__":
    main()
