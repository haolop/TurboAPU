# VCN2 Hardware Media Bridge (`Subsystems/Media/VcnMediaController`)

## 1. Architecture Overview
Apple's `AMDRadeonX5000` (GFX9) lacks native VCN2 support, whereas `AMDRadeonX6000` (Navi10) ships `AMDVCN2HWEngine`, `AMDVCN2DecChannel`, and `AMDVCN2EncChannel`. `VcnMediaController` bridges X5000's accelerator/shared-memory lifecycle to X6000's VCN2 engine:

1. **Engine & Context Bridging**:
   - `AccelX5000::wrapAllocateHWEngines` attaches `AMDRadeonX6000_AMDVCN2HWEngine` at hardware engine slot 8 (`0x3F8`) and advertises `hasVCN0` (`0xB7`).
   - `OSMetaClassBase::safeMetaCast` bridges `AMDGraphicsAccelerator`, `AMDAccelVideoContext`, `AMDAccelChannel`, and `IAMDHWChannel` between X5000 and X6000.
   - `createSMLInterface`, `newVideoContext`, `newShared`, `newSharedUserClient`, and `SurfaceCopy` route VCN2 sessions to X6000's VCN2 implementation.
2. **X6000 -> X5000 Vtable Alignment**:
   - `patchHwVtableSlot()` dynamically realigns shifted `AMDGFX10Hardware` -> `AMDGFX9Hardware` vtable offsets (`0x2A0->0x298`, `0x2B0->0x2A8`, `0x3B0->0x3B8`, `0x3C0->0x3C8`, `0x3E0->0x3E8`, `0x3E8->0x3F0`) and patches `AMDHWChannel::submitCommandBuffer` (`+0x230` -> `signalGPUWorkSubmitted` -> `AMDGFX9Hardware::notifyGfxAccess`).
3. **MMHUB Posted-Write Barriers**:
   - `patchMmhubMmioBarrier` enables MMIO REQ readback in `AMDGFX9VMM::programAndInvalidateVM` for `hubType != 0` (MMHUB).
   - `wrapInitializeVMInvalidateFrame` copies the GFXHUB `POLL_REG_MEM` REQ barrier template into the MMHUB slot in `AMDGFX9SDMAChannel::initializeVMInvalidateFrame`.
4. **Reset, Fence-Only Replay & Command Guard**:
   - `wrapResetHardwareAndReplay` checks the APU hardware, engine and channel table. The channel's ring index selects decode, encode or low-latency encode (LLQ). Scheduler IDs and queue selectors have different meanings. JPEG and foreign channels keep the native path.
   - `wrapEngineReset` restores queues and timestamp interrupts while the scheduler is paused. Starting a queue after replay can erase newly submitted descriptors. With one user, the driver stops and starts the encoder once for both encode rings. With multiple users, it releases and initializes each active hardware ring directly to preserve reference counts.
   - Even on partial failure the driver attempts to restore every queue it stopped. It clears the MMHUB fault only after successful restoration and a second matching read of address, status, VMID, client and access. If either hardware helper is unavailable, the original reset handles the requested ring.
   - `wrapCommitVcn2Dec` and `wrapCommitVcn2Enc` use the TTL command builders for skipped (`flags & 2`) or empty indirect buffers. They verify command IDs and sizes, the generated NOPs, the fence stamp and all remaining template bytes before submission. The callback returns the requested timestamp even on failure. Only successful submissions increment `fence_replays`. Completion requires independent evidence.
   - `installVideoCommandGuard` redirects failed `fetchResource` branches in `AMDAccelVideoContext::processCommand` to the error completion path.

### Shared-client stable clocks

During a profiling request on macOS 26.7.5, the X6000 client's first clock query dispatched
to the X5000 hardware method that changes clock state. The two methods have different arguments.
The resulting page fault occurred in `requestStablePState`. The discrepancy is independent of
the chosen SMU12 minimum clock and the UMA cache size.

| Hardware method | X5000 Vega10 virtual offset | X6000 GFX10 virtual offset |
| --- | ---: | ---: |
| `getStableClockMode` | `0x408` | `0x400` |
| `requestStablePState` | `0x400` | `0x3f8` |

`wrapSetStableClockMode` uses the retained parent of the client in the IOService plane.
The original metaclass cast distinguishes the two providers even when the media bridge aliases
their classes. X5000 providers use the complete X5000 client method, including its access checks,
all three queries, both requests and cleanup. Native X6000 providers use their saved original.
The table above is used only in offline tests. The running driver resolves both method symbols.

If provider identity is missing or ambiguous, the X5000 target is unavailable, or the client
sizes disagree, the mixed request returns `kIOReturnUnsupported`. If the X6000 entry cannot
be guarded, the bridge remains disabled. See [diagnostics](TESTING_AND_DEBUGGING.md#stable-clock-routing).

### Decode ring reuse on Tahoe

On a Ryzen 7 PRO 4750U with macOS 26.7.5 (25G450), repeated short hardware
decode sessions alongside H.264 encoding could stall VCN0Dec within seconds.
The X5000HWLibs ring on this system has 256 slots of 256 bytes. Each slot
holds a frame descriptor with a GPU address.

Two observations explain why both clears are needed.

- A session that submitted two frames left the previous session's third
  descriptor intact. The MMHUB client 29 read fault matched the old indirect
  buffer address in that slot. Clear the ring after successful initialization.
- With only the initialization clear, a reset could still replay the current
  session's first descriptor. The hardware writeback stamp moved backwards
  and the fault matched a support buffer released at teardown. Clear before
  the native reset when the submitted and completed stamps match. Skip this
  clear during engine or group recovery.

Both clears require Tahoe, VCN 2.2, enabled hardware video and matching
HWLibs and X6000 layouts. The APU engine and first decode channel must share
the TTL service and instance zero. Its VCN decode handle must point to the
callback queue. Only matching submitted and completed stamps permit a clear,
including across 32-bit wraparound. The driver also checks the kernel pointer,
alignment, slot count, stride and allocation length before writing.

Clearing and recovery use the same nonblocking reservation. The clear holds
it through the last write. Init also requires a zero write index and skips a
clear if recovery was active on entry or started during the native call.
These checks protect replayed descriptors even when the native init returns
success. The test unit reports PCI `0x1636` revision `0xD1`, classified as
Lucienne by TurboAPU.

The [isolated test procedure](TESTING_AND_DEBUGGING.md#vcn2-decode-ring-regression)
checks both live clear counters. These checks cover the two observed read
faults. Other fault types and recovery after a fault need separate validation.

## 2. User-Space `AMDRadeonVADriver2` & `AppleGVA` Patches (`DisplayPatches`)
- `AppleGVA` accelerator check (`VT_slotted` / `AppleGVA_accelerators`) and `AMDRadeonVADriver`/`VADriver2` family checks (`0x8D` -> `0x8E`, `Addr::Lib::Create` non-destructive `cmp reg, reg`).
- VCN2 Encode command/feedback stride fixes: `Vcn2EncCommand::getFeedbackSize` (`0x28 -> 0x30`), `Vcn2EncCommand::C2Ev` (`+0xDC -> +0x80`, `0x4E8 -> 0x544`), `ProcessEncodeStatus` stride (`0x28/0xA4 -> 0x30`), and `Vcn2Encoder::setEncodeParams` source pitch.
- `IOGVACodec` is published as `"AMDVCN2"`.

## 3. Known Status (macOS 13 & 14 Encode)
- **macOS 15.8.3 / 26.x**: VCN2 H.264 & HEVC hardware decode and encode work.
- **macOS 13.6.7 & 14.6.1**: VCN2 hardware decode works; hardware encode fails (`-12704`).
  - Live `lldb` + kernel diagnostics on Sonoma `14.6.1` confirmed all `AMDRadeonVADriver2` patches are active in `VTEncoderXPCService`, `MMHUB` reports zero VM faults (`mmFault=0`), and Enc Ring fences retire in 3–8 ms, yet VCN2 does not overwrite `fb[3]` (`0x10000001` `NOT_READY`).
  - Next investigation step: dump and compare the `ibSize=0xD` (session init) and `ibSize=0x1AE` (frame encode) IBs on `14.6.1` vs `15.8.3`, and inspect `AMDRadeonX6000HWLibs` `initHardware(9/10)` differences.
