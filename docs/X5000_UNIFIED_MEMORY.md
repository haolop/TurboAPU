# X5000 Unified Memory (`-tauma`)

## Overview

`-tauma` enables the opt-in unified-memory path for the X5000 GPU driver. Instead of
leaving resources that are not used for scanout in the native BIOS UMA carve-out, it
routes eligible allocations to pageable system-memory backings while keeping scanout,
special, and auxiliary allocations native.

`-tauma` is the only switch. The complete path is enabled together:

- pageable system-memory backing for eligible resources
- native-small placement: up to 96 MiB of the native carve-out is reserved for small
  (<= 64 MiB) textures to keep create/use/release latency low
- hot backing cache for up to eight same-task pooled textures within 256 MiB
- PTE mapping and release coalescing, including unmap coalescing
- pooled backing hand-back with large buffer-pool buckets on machines with enough RAM
- dynamic Metal working-set/segment budgets and OpenGL command budgets through the
  existing `UserPatchEngine` UBC page cache
- runtime residency tracking and telemetry under `debug.turboapu_uma`

The path is inactive unless `-tauma` is present and the hardware profile has
`supportsUnifiedMemory` (Renoir / Lucienne / Cezanne / Barcelo). Before installing
kernel routes, `X5000Memory` verifies the IOAcceleratorFamily2 and AMDRadeonX5000
binary ABIs. IOAccelerator routes are not installed on unsupported profiles, and the
Metal/OpenGL budget sites are only exposed to `UserPatchEngine` after both ABI checks
install successfully. APFS verification restores the original page bytes through the
same page cache.

## Repeated frame allocations

A 3840 × 2160 BGRA target uses about 32 MiB. Creating a new one every frame can
require thousands of 4 KiB PTEs even when the descriptor pool serves every request.
The cache can keep the caller's last reference to a pooled, wired texture with no
remaining resource, preparation or unfinished GPU events. It requires the shared
release and pool hand-back routes so teardown can drain the cache.

For requests over 4 MiB through 96 MiB, the pool can also reuse a texture
with one idle mapping. This path requires extra IOAccelerator ABI checks. The
only additional reference must belong to a single orphan in the native mapping
array. Its task, committed page table and one outstanding wire must agree with
the registry. Cache lookup matches the shared object, task, size, options and
alignment. It rechecks live state before attaching the new resource and leaves
the native wire count and flags intact. If the collector has invalidated a cached
backing, the request falls back to the factory. Scanout, imported surfaces and
live video decoder buffers are excluded.

At most three of the existing eight slots can hold mapped textures over 4 MiB
through 24 MiB, with a combined limit of 48 MiB. This fits the measured
1080p, 1440p and 1800p allocations (46.875 MiB including padding). They only
use spare capacity or replace a member of that class when one eviction satisfies
both byte limits. For example, three 16 MiB entries prevent caching a new
24 MiB mapped texture until some other operation frees space. Large textures and the original
unmapped path can reclaim these slots first. Selection and detachment use the
same lock, with native release outside the lock. The overall 256 MiB limit and
native-small placement priority are unchanged.

Cache insertion verifies the `AMDAccelSysMemory` type before reading the
alignment field, including requests with no explicit alignment. The idle
mapping check reuses the native mapping count read under the registry lock.

On release, the synchronous `releaseFromGPUPageTable` call identifies the
mapping for `unmapVA`. Only its backing, task, page table and covered range can
qualify for coalescing. This avoids scanning all tasks under the registry lock
and prevents equal virtual addresses in different address spaces from matching.
Untracked releases and competing threads use the native writer.
The owner flushes its final pending page-table clears before
`endDMAUpdates` submits the native update. If the driver cannot verify the
call from `unmapVA` or install both hooks, unmaps use the native writer.

Each backing contains one reusable mapping record. Its first mapping can be
tracked during the registry lookup without a separate kernel allocation.
Concurrent mappings beyond the first use separately allocated records.
Removing the embedded record clears its task, VA, context and eviction
history before the next use. Only managed backings trigger fixed-VA pruning.

## Telemetry

- `sysctl debug.turboapu_uma` — placement, residency, pool, hot cache, PTE, budget,
  latency and size histograms, and failure counters
- IORegistry on the GPU: `TurboAPUUnifiedMemory` (`active` or an `off: ...` reason),
  `TurboAPUUnifiedMemoryPoolBuckets`, `TurboAPUUnifiedMemoryHandBack`,
  `TurboAPUUnifiedMemoryPTECoalescing`, `TurboAPUUnifiedMemoryNativeSmall`,
  `TurboAPUUnifiedMemoryNativeSmallBudgetMiB`, `TurboAPUUnifiedMemoryUnmapCoalescing`,
  `TurboAPUUnifiedMemoryHotCache`, `TurboAPUUnifiedMemoryHotCacheBudgetMiB`,
  `TurboAPUUnifiedMemoryMappedCache` (extra ABI checks and large pool available)

In telemetry version 2, `hot_cache_mapped_hits` counts the subset of `hot_cache_hits` that still had
a committed orphan at reuse. Check it alongside `pool_large_requests`,
`mapping_orphaned`, `map_va_ns` and `unmap_va_ns` over the same workload.
`unmap_va_managed_calls` now excludes unrelated tasks with overlapping VAs.
The counters are system-wide and may include other applications.
Compare the increase in `mapping_inline` with `mapping_tracked_total` to
measure how many mapping records avoided a separate kernel allocation.

The failure counters should remain zero:

`allocation_failures`, `mapping_tracking_failures`, `mapping_va_changes`,
`native_small_tracking_failures`, `pte_fallbacks`, `pte_map_fallbacks`,
`pte_unmap_fallbacks`, and `scanout_denials`. `pool_return_skips` counts dying
backings that the hand-back checks declined and freed through the native path; it is
not an allocation failure.

## Test Coverage

Host tests in `Tests/test_memory_policy.cpp` are run by `make test`. They cover:

- primary-backing placement rules and native-small eligibility/budget checks
- residency state transitions
- mapping scope nesting, task isolation, VA range overflow, hot texture ownership,
  medium entry limits, victim selection, registry distribution and 64 KiB group accounting
- alignment, wired budget, single-allocation, recommended working-set, and native/UMA
  OpenGL command budget calculations
- large pool-bucket selection and carve-out edge cases
- telemetry latency/size/lifetime/batch buckets
- unique in-page matching for the OpenGL resource-budget signature

The host tests do not exercise kernel route installation, kernel ABI checks, or live
UMA behavior. Those require on-hardware validation using the Metal/OpenGL budget probes,
resource churn/leak checks, and pressure workloads. Diagnostic logs should be checked
for `TurboAPU` messages from the `UnifiedMemory` subsystem.

For optional GPU timing and application-level checks, see the [UMA benchmark guide](UMA_BENCHMARK.md).

### Host lookup benchmark

Run `python3 Tests/bench_uma_lookup.py` with the local `v0.7.4` tag available.
The script compiles the old and current unmap predicates with mock objects and
an uncontended host lock. It writes `build/uma-lookup/lookup.csv`. These timings
isolate CPU lookup cost. They cannot predict end-to-end graphics performance.

## Validation Log

Earlier hardware validation of the original UMA path used one machine.

- Renoir `0x1636`, 64 GiB RAM, 512 MiB BIOS UMA carve-out
- macOS 26.7.4 (`25G429`), Darwin 25.6.0, x86_64

Observed on that configuration:

- `debug.turboapu_uma.active = 1`, `feature_flags = 511`
- `metal_budget_pages = 2`, `gl_budget_sites = 3`
- Metal private buffers/render targets/IOSurfaces, 4x MSAA, managed and purgeable
  probes pass, including a 36-group pressure case (> 1 GiB) and a 736-group run
  (27,686 MiB managed primary growth, 4,911 evictions, 1,472 rewires)
- OpenGL texture, MSAA/depth-stencil and 576 MiB VBO readbacks pass; the full texture
  case grows managed primary backing by ~800 MiB, beyond the 512 MiB carve-out
- resident texture read rates stay around 31-36 GiB/s from 256 MiB through 3 GiB
- concurrent GPU/CPU/memory pressure, 4K export/HEVC, and mixed UI animation stress
  completed with no new GPU resets or panics and all failure counters at zero

## Limitations

- The path remains opt-in and experimental. Only the configuration above has been
  validated end-to-end; other Renoir-family IDs and macOS versions need per-machine
  testing even though the ABI checks are implemented for macOS 13-26.
- External display hotplug, system sleep/wake, and long-duration soak tests have not
  been validated with this implementation.
- The single-orphan cache, inline mapping records and scoped unmap logic
  still need post-boot validation. Hot-cache hit rates depend on the workload. Resources
  released only at process teardown have no opportunity for reuse.
- Unified-memory PTEs are 4 KiB, so dependent-load latency can be higher than native
  large-page carve-out mappings.
- See [PROVENANCE.md](PROVENANCE.md) for binary provenance.
