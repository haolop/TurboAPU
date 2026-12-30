// Copyright (c) 2026 cwr31.
// SPDX-License-Identifier: BSD-3-Clause
#include <Subsystems/Media/VcnMediaController.hpp>
#include <cassert>
#include <cstddef>
#include <cstdio>
#include <cstring>

using namespace TurboAPU::Subsystems::Media;
using thread_t = void*;
thread_t current_thread() { static thread_local int token; return &token; }
void checkReservation();

// The production address check requires a kernel pointer. Translate just the
// write to a guarded user-space buffer, leaving the validation code intact.
constexpr uint64_t ringAddress = 0xffffff8000010000ULL;
constexpr uint32_t ringBytes = 256U * 256U;
uint8_t storage[ringBytes + 2];
void clearKernelBytes(void* address, int value, size_t length) {
    assert(reinterpret_cast<uintptr_t>(address) == ringAddress);
    assert(value == 0 && length == ringBytes);
    checkReservation();
    std::memset(storage + 1, value, length);
}

#define memset clearKernelBytes
#include "ring.inc"
#undef memset

void checkReservation() {
    // A recovery must not take ownership in the middle of a clear.
    const VcnReservation attempt(VcnReservation::Purpose::Recovery);
    assert(!attempt.acquired);
}

// Model the 25G450 object layouts independently of the driver's constants.
struct Queue {
    uint8_t prefix[0x18];
    uint32_t allocated;
    uint8_t padding[0x38 - 0x1C];
    uint64_t base;
    uint8_t reserved[0x50 - 0x40];
    uint32_t index;
    uint32_t slots;
    uint32_t stride;
};
static_assert(offsetof(Queue, allocated) == 0x18 && offsetof(Queue, base) == 0x38);
static_assert(offsetof(Queue, index) == 0x50);
static_assert(offsetof(Queue, slots) == 0x54 && offsetof(Queue, stride) == 0x58);

struct Handle {
    uint32_t client;
    uint32_t reserved;
    void* queue;
};
struct Ttl {
    uint8_t prefix[0x978];
    void* decodeHandle;
};
static_assert(offsetof(Handle, queue) == 8 && offsetof(Ttl, decodeHandle) == 0x978);

struct Channel {
    uint8_t prefix[0x80];
    uint32_t sent;
    uint32_t done;
    uint8_t padding[0x138 - 0x88];
    uint32_t instance;
    uint32_t reserved;
    void* ttl;
    uint8_t tail[0x150 - 0x148];
    uint32_t queueType;
};
static_assert(offsetof(Channel, sent) == 0x80 && offsetof(Channel, done) == 0x84);
static_assert(offsetof(Channel, instance) == 0x138 && offsetof(Channel, ttl) == 0x140);
static_assert(offsetof(Channel, queueType) == 0x150);
struct Engine {
    uint8_t prefix[0xC0];
    void* channel;
    uint8_t padding[0x250 - 0xC8];
    void* ttl;
    uint32_t reserved;
    uint32_t instance;
};
static_assert(offsetof(Engine, channel) == 0xC0 && offsetof(Engine, ttl) == 0x250);
static_assert(offsetof(Engine, instance) == 0x25C);

Queue queue {{}, ringBytes, {}, ringAddress, {}, 0, 256, 256};
Handle handle {9, 0xA5A5A5A5, &queue};
Ttl ttl {{}, &handle};
Channel channel {{}, 7, 7, {}, 0, 0, &ttl, {}, 0};
Engine engine {{}, &channel, {}, &ttl, 0, 0};
void* expectedQueue;
void (*duringNative)();
uint32_t nativeResult;
bool expectClearBeforeCall;
unsigned calls, cases;

void checkBytes(bool cleared) {
    assert(storage[0] == 0xA5 && storage[ringBytes + 1] == 0xA5);
    for (size_t i = 1; i <= ringBytes; ++i) {
        assert(storage[i] == (cleared ? 0 : 0xA5));
    }
}

uint32_t nativeRing(void* q) {
    assert(q == expectedQueue);
    checkBytes(expectClearBeforeCall);
    if (duringNative) {
        duringNative();
    }
    ++calls;
    return nativeResult;
}

enum class Hook { Init, Reset };

void checkHook(Hook hook, bool clears, uint32_t result = 0, void* q = &queue, void (*callback)() = nullptr) {
    ++cases;
    const bool init = hook == Hook::Init;
    std::memset(storage, 0xA5, sizeof(storage));
    const uint32_t initCount = gVcnRingClears;
    const uint32_t resetCount = gVcnResetRingClears;
    nativeResult = result;
    expectedQueue = q;
    duringNative = callback;
    expectClearBeforeCall = !init && clears;
    calls = 0;
    assert((init ? wrapHwInitRing(q) : wrapHwResetRing(q)) == result);
    assert(calls == 1);
    checkBytes(clears);
    assert(gVcnRingClears == initCount + (init && clears));
    assert(gVcnResetRingClears == resetCount + (!init && clears));
}

void checkSkipped(void* q = &queue) {
    checkHook(Hook::Init, false, 0, q);
    checkHook(Hook::Reset, false, 0, q);
}

void checkOwnership() {
    gDecodeChannelLayoutVerified = false;
    checkSkipped();
    gDecodeChannelLayoutVerified = true;
    gVcn2EngineObj = nullptr;
    checkSkipped();
    gVcn2EngineObj = &engine;
    engine.channel = nullptr;
    checkSkipped();
    engine.channel = &channel;

    // A different TTL with the very same handle must not authorize either hook.
    Ttl otherTtl = ttl;
    engine.ttl = &otherTtl;
    checkSkipped();
    engine.ttl = nullptr;
    channel.ttl = nullptr;
    checkSkipped();
    engine.ttl = &ttl;
    checkSkipped();
    channel.ttl = &ttl;
    engine.instance = 1;
    checkSkipped();
    channel.instance = 1;
    checkSkipped();
    engine.instance = 0;
    checkSkipped();
    channel.instance = 0;
    channel.queueType = 1;
    checkSkipped();
    channel.queueType = 0;
    ttl.decodeHandle = nullptr;
    checkSkipped();
    ttl.decodeHandle = &handle;
    handle.client = 15; // JPEG
    checkSkipped();
    handle.client = 9;

    // The first channel is drained. Its stamps do not authorize an unrelated
    // queue, even when the two objects have identical geometry and ring base.
    Queue otherQueue = queue;
    checkSkipped(&otherQueue);
    otherQueue.base += ringBytes;
    checkSkipped(&otherQueue);
    handle.queue = &otherQueue;
    checkSkipped();
    handle.queue = nullptr;
    checkSkipped();
    handle.queue = &queue;

    // A successful callback alone cannot authorize a clear if the channel
    // acquired work or lost its binding before the wrapper regained control.
    checkHook(Hook::Init, false, 0, &queue, [] { handle.queue = nullptr; });
    handle.queue = &queue;
    checkHook(Hook::Init, false, 0, &queue, [] { ++channel.sent; });
    channel.done = channel.sent;
}

void checkRecovery() {
    // Neither endpoint of a successful native init may be in recovery.
    gEngineResetting = true;
    checkSkipped();
    checkHook(Hook::Init, false, 0, &queue, [] { gEngineResetting = false; });
    checkHook(Hook::Init, false, 0, &queue, [] { gEngineResetting = true; });
    gEngineResetting = false;
    gReplayOwner = &engine;
    checkSkipped();
    checkHook(Hook::Init, false, 0, &queue, [] { gReplayOwner = nullptr; });
    checkHook(Hook::Init, false, 0, &queue, [] { gReplayOwner = &engine; });
    gReplayOwner = nullptr;
    checkHook(Hook::Init, false, 0, &queue, [] {
        // Neither entry nor exit sees an active owner in this interleaving.
        const VcnReservation recovery(VcnReservation::Purpose::Recovery);
        assert(recovery.acquired);
    });
}

int main() {
    gOrgHwInitRing = nativeRing;
    gOrgHwResetRing = nativeRing;
    gVcn2EngineObj = &engine;
    gDecodeChannelLayoutVerified = true;

    checkHook(Hook::Init, true);
    checkHook(Hook::Init, false, 3);
    checkHook(Hook::Reset, true);
    checkHook(Hook::Reset, true, 3); // The clear precedes even a failed native reset.
    checkSkipped(nullptr);
    checkOwnership();
    checkRecovery();

    // A successful native init may skip resetting the write index. Check
    // its post-call value. A drained reset may still have a nonzero index.
    queue.index = 4;
    checkHook(Hook::Init, false);
    checkHook(Hook::Reset, true);
    checkHook(Hook::Init, true, 0, &queue, [] { queue.index = 0; });
    checkHook(Hook::Init, false, 0, &queue, [] { queue.index = 1; });
    queue.index = 0;

    channel.done = 6;
    checkSkipped();
    channel.sent = 0;
    channel.done = UINT32_MAX;
    checkSkipped();
    channel.sent = UINT32_MAX;
    checkHook(Hook::Init, true);
    checkHook(Hook::Reset, true);

    const Queue valid = queue;
    const auto rejectLayout = [&valid] {
        checkSkipped();
        queue = valid;
    };
    queue.base = 0x1000;
    rejectLayout();
    queue.base += 1;
    rejectLayout();
    queue.base = UINT64_MAX - 7;
    rejectLayout();
    queue.allocated -= 1;
    rejectLayout();
    queue.slots = 0;
    queue.allocated = 0;
    rejectLayout();
    queue.slots = 4097;
    queue.allocated = queue.slots * queue.stride;
    rejectLayout();
    queue.stride = 16;
    queue.allocated = queue.slots * queue.stride;
    rejectLayout();
    queue.stride = 4097;
    queue.slots = 4;
    queue.allocated = queue.slots * queue.stride;
    rejectLayout();
    queue.stride = 4096;
    queue.slots = 257;
    queue.allocated = queue.slots * queue.stride;
    rejectLayout();

    gOrgHwInitRing = nullptr;
    gOrgHwResetRing = nullptr;
    assert(wrapHwInitRing(&queue) == 3 && wrapHwResetRing(&queue) == 0);
    checkBytes(false);
    assert(gVcnRingClears == 3 && gVcnResetRingClears == 4);
    std::printf("VCN2 decode ring: %u callback cases passed (ownership, recovery and geometry)\n", cases);
}
