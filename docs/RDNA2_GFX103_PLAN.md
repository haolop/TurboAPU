# RDNA 2 / GFX10.3 (`v0.8.0`) Development Plan

> **Branch**: `feat/rdna2-gfx103` (branched from `main` at `8f06af4`; will rebase onto `main` after pre-RDNA2 shared-infrastructure hardening lands)  
> **Status**: Planning & Architecture Review Settled — **no implementation code yet**  
> **Active `v0.8.0` Scope**: **Rembrandt** (`1002:1681`, `1002:164d` — Ryzen 6000 / 7x35 series, Radeon 660M / 680M) **only**.  
> **Lowest Priority / Deferred (`v0.8.x+`)**: **Radeon 610M** dual silicon families — **Raphael / Dragon Range** (`1002:164e`) and **Mendocino** (`1002:1506`) — plus **Granite Ridge** (`1002:13c0`) and **Van Gogh** (`1002:163f`). All technical analysis for 610M is preserved in full in Sections 2–3 to avoid repeating research later.  
> **OS Target**: macOS 13 (Ventura) – macOS 26 (Tahoe) (`Darwin 22–25+`).

---

## 1. Settled Design Decisions

| Decision | Choice | Rationale |
|---|---|---|
| Hardware scope (`v0.8.0`) | **Rembrandt (`1681`/`164d`, Radeon 660M / 680M) only**; 610M (`164e`/`1506`), Granite Ridge (`13c0`), and Van Gogh (`163f`) demoted to lowest priority (`v0.8.x+`) | Implementing 610M alongside Rembrandt introduces two extra silicon paths (`GC 10.3.6 / SMU 13.0.5` SMN + `GC 10.3.7 / PSP 13.0.8` `SETUP_TMR` + 2-CU `GE_PC_ALLOC`). Focusing `v0.8.0` on 660M/680M keeps bring-up tractable while preserving `Rdna2*` naming and fine-grained IP descriptors so future expansion stays clean. |
| Display / Framebuffer architecture | **Patch native `AMDRadeonX6000Framebuffer`** (DCN 3.0.2 → 3.1.2 remap + DMUB init + runtime ACPI `VFCT` VBIOS augmentation) | Keeps TurboAPU as a single Lilu plugin in `EFI/OC/Kexts/` (no `/Library/Extensions/` or aux KC rebuild) and delivers native HDMI/DP/USB-C/backlight/clamshell/desktop support. An optional linear UEFI GOPFB fallback (`-tagopfb`) is deferred out of `v0.8.0` and only reconsidered if Mendocino (`DCN 3.1.6`) is pursued later. |
| Dual-GPU & hybrid laptop policy | **Default yield** to active AMD X6000 or NVIDIA dGPU; add explicit hybrid mode (`-tahybrid`: mark iGPU `isLowPower=1` for internal eDP + opt-in `displaypolicyd` GMUX bypass); **strict `IOPCIDevice*` instance isolation** across all X6000 hooks (warn and refuse coexistence if a real Navi 23 dGPU conflicts with non-isolatable global FW descriptors) | Supports hybrid laptops without breaking desktop/hybrid default safety or corrupting native AMD X6000 dGPUs. |
| Milestone phasing | **Pre-requisite on `main` (`0.7.x`)** for zero-behavior-change shared-infrastructure hardening (tracked separately in `TurboAPU_Main_PreRdna2_Refactor_Plan.md`) → rebase `feat/rdna2-gfx103` → **M0** (Offline Audit) → **M1** (Rembrandt Core, FW/SMU/GC, Metal & `alloclow`) → **M2** (DCN 3.1.2 Display & Multi-Form-Factor) → **M3** (VCN 3.1 Decode/Encode, Audio, Clocks & S3) | Lands safe architectural cleanups on `main` immediately without touching Vega behavior, keeps the RDNA 2 branch focused strictly on Rembrandt bring-up, promotes `alloclow` into M1 for 512 MB–1 GB UMA stability, and evaluates VCN 3.1 decode + encode together in M3. |
| Cross-macOS strategy & sample tracking | **macOS 13–26 from day one** (static verification via local `macos-samples/`; dynamic symbol lookup + structural pattern scan; zero hardcoded RVAs/UUIDs); transparently track missing `AMDRadeonX6000GLDriver` (macOS 13–26) and `26.7.4` `METAL.text.bin`, with graceful fallback on unverified builds; first live boot targets macOS 15 / 26 | Prevents single-build lock-in while acknowledging sample gaps explicitly and never panicking on unknown minor versions. |
| Firmware packaging & compliance | **Single universal `TurboAPU.kext`** embedding DEFLATE-compressed, SHA-256-pinned `linux-firmware` blobs for **Vega + Rembrandt (`yellow_carp_*.bin`)** (~2.1–2.4 MB Release, lazy per-blob runtime inflate); no Raphael/Mendocino blobs bundled in `v0.8.0`; zero firmware binaries committed to Git; BSD-3-Clause clean-room implementation | Preserves one-kext simplicity and keeps binary growth minimal (~0.5–0.8 MB packed for Rembrandt). Reference repos are audited solely for technical evaluation and hardware facts, then independently verified against Apple KC / `dyld_shared_cache` and public AMD/Linux specifications. |
| Scope & companion patch boundary | **GPU core scope**: include opt-in USB4 NHI S3 handoff and opt-in `displaypolicyd` GMUX bypass; evaluate `PAT WC + Metal IBWB` separately; **explicitly exclude** `AppleUSBXHCI` single-MSI fix, NullMoth `nvcopy`, About This Mac UI patch, and CPU CPPC (`MendocinoPowerManagement`) | Keeps TurboAPU focused, maintainable, and free of unrelated platform/third-party-driver hacks that belong in dedicated kexts or SSDTs. |
| Module naming & shared layer | Use architecture-neutral **`Rdna2*.{hpp,cpp}`** naming under `Backends/Rdna2Gfx103/`; promote shared `FirmwareStore`, `AgdpPolicy`, `DisplayTopology`, and `Backlight` out of `Backends/VegaGfx9/` on `main` first | Eliminates Rembrandt-only naming drift and avoids cross-backend coupling or duplicated display/firmware infrastructure. |

---

## 2. RDNA 2 APU Silicon Matrix (Rembrandt Active vs. 610M Preserved Reference)

All RDNA 2 APU targets normalize to Apple's Navi 23 (`0x73ff`, `GC 10.3.4` / `DCN 3.0.2` / `SDMA 5.2.3`) driver path while preserving true hardware IP revisions for chip-specific tables. **Only the Rembrandt column is active in `v0.8.0`; the 610M columns are preserved for future reference at lowest priority.**

| Attribute | Rembrandt (`660M` / `680M`) — **Active (`v0.8.0`)** | Raphael / Dragon Range (`610M`) — *(Deferred / Lowest Priority — Analysis Preserved)* | Mendocino (`610M`) — *(Deferred / Lowest Priority — Analysis Preserved)* | Reserved (`v0.8.x+`) |
|---|---|---|---|---|
| **PCI Device IDs** | `1002:1681`, `1002:164d` | `1002:164e` | `1002:1506` | `1002:13c0` (Granite Ridge), `1002:163f` (Van Gogh) |
| **Form Factors** | Laptops, Mini-PCs, Handhelds | AM5 Desktops, Hybrid dGPU Laptops (`7045HX`/`8945HX`) | Entry Laptops (`7320U`/`7520U`) | AM5 Desktops / Handhelds |
| **Compute Units (CUs)** | 6 CU (`660M`) / 12 CU (`680M`) | **2 CU** (`1 SE / 1 SA / 1 RB`) | **2 CU** (`1 SE / 1 SA / 1 RB`) | 2 CU (`13c0`) / 8 CU (`163f`) |
| **IP Versions** | GC `10.3.3`, SDMA `5.2.3`, DCN `3.1.2`, PSP `13.0.3`, SMU `13.0.1`, VCN `3.1.0`, MMHUB `2.3.0`, NBIO `7.2.0` | GC `10.3.6`, SDMA `5.2.6`, DCN `3.1.5`, PSP `13.0.5`, SMU `13.0.5`, VCN `3.1.2`, MMHUB `2.4.0`, ATHUB `2.4.1`, NBIO `7.3.0`, SMUIO `13.0.10`, UMC `9.5.0` | GC `10.3.7`, SDMA `5.2.7`, DCN `3.1.6`, PSP `13.0.8`, SMU `13.0.8`, VCN `3.1.1`, MMHUB `2.4.0`, SMUIO `13.0.9`, PCIE `6.0.1`, UMC `10.0.1` | TBD during `v0.8.x+` |
| **`linux-firmware` Set** | `yellow_carp_{me,pfp,ce,mec,mec2,rlc,sdma,toc,dmcub,vcn}.bin` | `gc_10_3_6_{me,pfp,ce,mec,mec2,rlc}.bin`, `sdma_5_2_6.bin`, `psp_13_0_5_toc.bin`, `dcn_3_1_5_dmcub.bin`, `vcn_3_1_2.bin` | `gc_10_3_7_{me,pfp,ce,mec,mec2,rlc}.bin`, `sdma_5_2_7.bin`, `psp_13_0_8_toc.bin`, `dcn_3_1_6_dmcub.bin`, `yellow_carp_vcn.bin` (identical to `vcn_3_1_2.bin`) | — |
| **SMU MP1 Mailbox** | **Direct MMIO** (`0x16282` Msg / `0x16292` Arg / `0x1629a` Resp) | **SMN via `PCIE_INDEX2/DATA2`** (`0x0e/0x0f` → `0x03b10508` Msg / `0x03b10984` Resp / `0x03b10988` Arg) | **Direct MMIO** (`0x16282` / `0x16292` / `0x1629a`) | — |
| **Key PPSMC Msg IDs** | `DisallowGfxOff=0x1A`, `Mode2=0x11`, `VcnUp/Dn=0x07/0x06`, `JpegUp/Dn=0x22/0x21` | `DisallowGfxOff=0x17`, `Mode2=0x0A`, VCN/JPEG IDs per `smu_v13_0_5_ppsmc.h` | `DisallowGfxOff=0x1A`, `Mode2=0x11`, `VcnUp/Dn=0x07/0x06`, `JpegUp/Dn=0x22/0x21` | — |
| **VBIOSSMC Mailbox** | Direct MMIO (`0x16283`/`0x16293`/`0x1629b`) | SMN (`0x03b1050c`/`0x03b10994`/`0x03b10998`); **skip** `DisallowZstatesEntry (0x16)` & `SetPhyclkVoltage (0x9)` | Direct MMIO (`0x16283`/`0x16293`/`0x1629b`) | — |
| **PSP Quirks** | Skip FW types `30–32`; TOC inject; front-door flag clear | Skip FW types `9/10/22/30–32` + retarget `AutoLoadFwIndex (psp+0x3590)` | Same skips + `AutoLoadFwIndex` + **`SETUP_TMR` `virt_phy_addr=1` & `system_phy_addr`** (`_psp_cmd_km_buf_prep`) + **skip `_psp_asd_load`/`_unload`** + **skip `_gc_check_grbm_cam_remap_10_3`** | — |
| **GC Golden Deltas** | `GB_ADDR_CONFIG=0x242`, `GL2A/C_MASK=0xfffffff3`, `PIPE_STEER=0xe4`; mirror `0x100f → 0x1010` for 660M | `GB_ADDR_CONFIG=0x42`, `GL2A/C_MASK=0xfffffff3`, **`PIPE_STEER=0x44`**, `SQG_CONFIG`/`SX_DEBUG_1` | **`GB_ADDR_CONFIG=0x41`**, **`GL2A/C_MASK=0xffffffff`**, `PIPE_STEER=0xe4`, `PA_CL_ENHANCE` mask `0xf000003f`, `SQG_CONFIG`/`SX_DEBUG_1` | — |
| **GART / UTCL2 / 2-CU** | Native CP DMA & UTCL2 bypass | **CPU GART clear/copy** (PIO `CP_DMA` hangs `CP_STAT=0x80404000`), **skip `_gc_10_3_1_initialize_utcl2_bypass_groups`**, **skip `collect_stb`** (40 s deadlock), **`GE_PC_ALLOC 0x3ff→0x7e`** (MTL + GL) | **CPU GART clear/copy**, **skip `_gc_10_3_1_initialize_utcl2_bypass_groups`**, **`GE_PC_ALLOC 0x3ff→0x7e`** (MTL + GL) | — |
| **DCN Remap & CRB/DET** | DCN 3.0.2 → 3.1.2 (299 regs); CRB `28` / DET `6` segs | Same 299-reg remap table; CRB `16` (1024 KB) / DET `3` segs | Same 299-reg remap table (100% identical to 3.1.2; `gPhyValid` differs by 1 bit `word[1]: 0x777fff→0x7f7fff`) | — |
| **HDA Audio PCI ID** | `1002:1640` | `1002:1640` | `1002:1640` | — |

---

## 3. Evaluation of All 6 Reference Projects

Six public RDNA 2 macOS driver repositories were audited at the source level (cloned into isolated directories outside the main repository). **Key lineage finding**: these 6 projects represent **two independent architectures**, not six:

- **Route A — Native `AMDRadeonX6000Framebuffer` (DAL) / `0x73ff` Navi 23 Spoof (5 repos sharing one upstream)**:
  1. **`caoshiyuan0211-blip/winmax2-2022-6800u-hackintosh`** (`src/RembrandtGfx`, **GPL-2.0**) — *Common upstream ancestor*.
  2. **`rthh21/660m-Metal`** (**GPL-2.0**) — Direct fork of `winmax2` targeting Tahoe `25G229` + VCN 3.1 decode.
  3. **`SaKongA/AMDRadeonRembrandtHook`** (**No `LICENSE`**) — Refactored/renamed derivative of GPL-2.0 `winmax2` with `LICENSE` stripped and 12 firmware `.bin` blobs committed.
  4. **`Yangcheng811/raphael-610m-gfx`** (**GPL-2.0**) — Direct fork of `winmax2` adding Raphael/Dragon Range 610M (`1002:164e`) with full Apple DAL + DCN 3.1.5 + hybrid RTX dGPU coexistence *(reference preserved for lowest-priority `v0.8.x+`)*.
  5. **`RLuf/hackintosh-radeon-610m-sequoia`** (**GPL-2.0**) — 60-patch `git am` series on `winmax2` adding Mendocino 610M (`1002:1506`) with UEFI GOPFB bypass + full VCN 3.1.1 decode & encode *(reference preserved for lowest-priority `v0.8.x+`)*.
- **Route B — Custom Framebuffer / Native ID (`0x1681` → Navi 21 `0x73A2`) (1 repo)**:
  6. **`FranciumOS-org/Radeonized`** (**MIT**) — Independent rewrite using `/L/E` `RBAMDFramebuffer` + Navi 21 accelerator path.

### 3.1 Compliance & Architecture Matrix

| Dimension | `winmax2` (`RembrandtGfx`) | `660m-Metal` | `AMDRadeonRembrandtHook` | `raphael-610m-gfx` | `hackintosh-radeon-610m-sequoia` | `Radeonized` |
|---|---|---|---|---|---|---|
| **License** | GPL-2.0 | GPL-2.0 | None (**GPL-2.0 stripped from `winmax2`**) | GPL-2.0 | GPL-2.0-only | MIT |
| **AMD FW in Git** | No (build-time extract) | Source clean; **`dist/` embeds FW** | **Yes** (12 `yellow_carp_*.bin`, ~2.6 MB) | No (local build-time extract) | No (build-time fetch from `linux-firmware`) | No (build-time fetch + runtime slice) |
| **Code reuse policy** | **Do not copy code** (GPL-2.0); re-verify HW facts | **Do not copy code** (GPL-2.0) | **Do not copy code or binaries** | **Do not copy code** (GPL-2.0) | **Do not copy code** (GPL-2.0) | Ideas/HW facts only (re-verify) |
| **Bundle layout** | Single Lilu kext (`~12.4k` LOC) + 8 SSDTs + input/FP helpers | `Rembrandt660M.kext` + `RmbPanel660M.kext` + SSDTs + `s3guard` | Single Lilu kext | Single Lilu kext + 8 SSDTs + input/backlight kexts | Single Lilu kext + Python installer + optional `MendocinoPowerManagement` | `RembrandtGPU.kext` (~30k LOC) + `/L/E` `RBAMDFramebuffer.kext` + app |
| **Install friction** | Low–Medium (offline VFCT script) | Medium | Low | Low–Medium (offline VFCT script) | Low (automated installer) | High (`/L/E` + aux KC rebuild) |
| **Safety guards** | 40+ `-rmb*` flags, `hook-safe.py` | `s3guard`, fail-closed UUID/hash | One-time NVRAM latch | `-rmb*` opt-out flags | `rmbstage=1\|2\|3`, dual backup, 3 min VCN rollback daemon | 60 s NVRAM boot sentinel, Recovery bypass |

### 3.2 Detailed Patch Summary Matrix

| Subsystem | `winmax2` (Route A Base) | `660m-Metal` | `AMDRadeonRembrandtHook` | `raphael-610m-gfx` | `hackintosh-radeon-610m-sequoia` | `Radeonized` (Route B) |
|---|---|---|---|---|---|---|
| **PCI match / spoof** | `1681→73ff`, rev `02→c7`; `populateDeviceInfo`/`XGmiConfig`; `intRev=0` | `1681` only; **locks Lenovo 82TL** (`17aa:3b1e`, rev `3`) | `IOCatalogue::addDrivers` `1681`/`164d`; rev `02/0b/c8→c7` (`1681` only) | `164e`/`1681→73ff`; **any rev→`c7`**; IP Discovery norm (`GC 10.3.6`, `SDMA 5.2.6`, `DCN 3.1.5`, `NBIO 7.3`, `ATHUB 2.4.1`, `UMC 9.5`, `SMUIO 13.0.10`) | `1506→73ff` only; rev `C2→C1` / `02→C7`; IP Discovery norm (`GC 10.3.7`, `SDMA 5.2.7`, `DCN 3.1.6`, `PCIE 6.0.1`, `SMUIO 13.0.9`, `UMC 10.0.1`) | Native `1681` (no `73ff` spoof); clones Navi 21 `0x73A2` in `DeviceCapabilityTbl`; C++ hardcodes `1681` |
| **VBIOS / VFCT** | Offline Linux `vfct-rom.py` + `augment-rom.py` (`$PSP` + `vram_info` v2.6) | Runtime ACPI `VFCT` (**mandatory on Tahoe 25G229**), fail-closed on Lenovo `0xAE00` hash | Runtime `IOACPIPlatformExpert::getACPITableData("VFCT")` — **bug**: `readMemoryWidth` rejects non-LPDDR5 (`type != 34`) | Offline scripts (`vfct-rom.py` still checks `1681`) | Automated Python installer extracts/augments VFCT into `ATY,bin_image` | Runtime `VFCT` via `getACPITableData` (or plist) |
| **Firmware & PSP** | 11 `_gc_10_3_4_*` descriptors, `_psp_tmr_init` TOC, blocks types `30–32`, `dmubResetForLoad`, `_dmcub_load_fw` | Adds production-fused front-door flag clears (`gc+802..804`, `sdma+638..641`) | Same as `winmax2` (with committed `.bin` blobs) | Adds `_sdma_5_2_3_ucode` copy (`sdma_5_2_6`) + **`AutoLoadFwIndex (psp+0x3590)`** retarget after skipping `9/10/22/30–32` | `gc_10_3_7`/`sdma_5_2_7`/`psp_13_0_8_toc`; `AutoLoadFwIndex`; **`SETUP_TMR` `virt_phy_addr=1` + phys addr**; skips `_psp_asd_load`/`_unload` & `grbm_cam_remap` | Whole `yellow_carp_*.bin` via `getFirmware`; brittle `_gc_set_fw_entry_info +0x63`; autoload bypass |
| **SMU / PowerPlay** | 21 stubs + direct MP1 `0x16282/292/29a` (`0x02`, `0x11` MODE2, `0x1A`); `_PEM_ExcuteEventChain` | Allowlisted MP1 + 100 ms GFXCLK/FCLK boost (**discovered VDD limiter cliff**; FCLK 1200→1600 MHz = +18% Metal) | Same as `winmax2` (`0x02`, `0x11`, `0x1A`) | **SMN indirect SMU `13.0.5`** (`0x03b10508/984/988`: `Mode2=0x0A`, `DisallowGfxOff=0x17`) + SMN VBIOSSMC (`0x03b1050c`, skips `0x16`/`0x9`) | Direct MMIO SMU `13.0.8`; sends **`DisallowGfxOff` before `psp_hw_init`**; `THM_TCON_CUR_TMP` (`0x16600`) sensors | `_smu_init_function_pointer_list` + SMU13 mailbox helper |
| **GC Golden & SDMA** | 18 `gc_10_3_3` regs + SDMA `GB_ADDR_CONFIG` sync | Adds `0x100f → 0x1010` CU mask mirror (660M 6 CU) | Same as `winmax2` | `gc_10_3_6` golden (`0x42`, `PIPE_STEER=0x44`), **CPU `_gc_10_1_cp_dma_copy`**, skips `utcl2_bypass_groups` | `gc_10_3_7` golden (`0x41`, `GL2_MASK=0xffffffff`), **CPU `_vm_clean_primary_page_table`**, skips `utcl2_bypass_groups` | GC helpers + RLC safe-mode poll bypass |
| **Accelerator (`X6000`)** | `startKIQ` (GART/HQD reset), `adjustVRAMAddress`, `vm+0xc\|=8`, `updateHWInfoClocks`, `getHWChannel`→SDMA0, `shouldAllocScanoutDcc=0`, IH MMIO wptr + `clflush`, 20 s `messageAccelerator` wait | Adds `vtrim` (`IOAcceleratorFamily2` UUID-locked) | Same core hooks as `winmax2` | Adds **`alloclow`** (`allocateLargeBlocks`→`allocateNonContiguous`), **`collect_stb` deadlock skip**, **`createFbStubs >= 2`**, `isLowPower=1` for hybrid dGPU | Adds staged `4a` init; **fixed IRQ watchdog bug** (patch `0060`: burst load falsely killed IH ring 0) | `stop()`→`RET`, `waitForActiveValue`; **3 ms HWLibs async race**; v2.0 adds **PAT WC + Metal IBWB (`0x400→0x000`)** (2–7× perf gain) |
| **Display / Framebuffer** | Full DAL DCN 3.0.2→3.1.2 (297 regs), ODM/HUBPRET bitfields, `gPhyValid`, 5→4 pipe cap, DAL SMU `0x16274→0xFF`, `DP_DTO` 600/730, USB-C Fixed VS/PE retimer (`0xF004F`), `AppleBacklight` `F<uid>T<pid>`, `location=="0"` & 16:10 mode filter, blind `AGDC+0x6914=1` | Adds `extbind` (`initializeFixedDisplayBinding`) + `edidfix` AUX DisplayID repair | Refactored copy of `winmax2` DCN 3.0.2→3.1.2 + blind `AGDC+0x6914=1` | Full DAL on **DCN 3.1.5** (`CrbSegs=16`, `DetSegs=3`), **240 Hz eDP DSC + ProMotion** (`cmpl $0x20`→`testb $0xa0`), `presSelfEnable` | **Bypasses DAL via UEFI GOPFB + `HUBP0` flip + `ADDR_SW_LINEAR`** (no backlight/HDMI/DP/modes/sleep); proved `dcnremap-302-to-316` == `3.1.2` | Custom `/L/E` `RBAMDFramebuffer` (USB-C/DP ≤1080p100, **no HDMI**, no clamshell/HiDPI) |
| **VCN 3.1 Media** | **Stripped** (`IOGVA*` removed for 180 s) | **H.264/HEVC decode working** (`_mmhub_2_3_0_initialize_registers` + 214-reg `AMDMMHub_2_1_1`→`0x1A000` + PMFW `0x06/07/21/22`); encode off | **Stripped** (`IOGVA*` removed) | **Stripped** unless `-rmbvcn` (no VCN implementation) | **H.264/HEVC decode + encode 20/20 working** (`yellow_carp_vcn.bin`, 214-reg `AMDMMHub_2_1_1`→`0x1A000`, `PowerUpVcn`/`Jpeg`, auto `IOGVA*` publish) | Experimental `-rbgpuhevc` + `-rbgpummhub` (`AMDMMHub_2_1_0`) + `-rbgpuvcnpower` (Tahoe `25G342`) |
| **User-space (MTL/GL/VA)** | `_cs_validate_page/range` `HwlComputePipeBankXor=0` (4K page-split safe) | `_cs_validate_page` exact `0x134` B body check (**25G229 only**); all 5 shared-cache AMD images | Hardcoded `.03` shard & `0x1125cedc` | `pipeBankXor=0` + **2-CU `GE_PC_ALLOC 0x3ff→0x7e` (MTL 18 B + GL 19 B)** + `displaypolicyd` GMUX + About UI (25G422) | `pipeBankXor=0` + **2-CU `GE_PC_ALLOC 0x3ff→0x7e` (MTL + GL)** on Sequoia 15.8.x | Per-process `vm_map_write_user` code cave (weakens CS); proved `_cs_validate_page` on non-cache bundles breaks `codesign -v` (`-67061`) |
| **Sleep / Wake** | Full S3 (`_vbs_post`, GART restore, USB4 NHI `1022:162f` `SLP`, `IONDRVFramebuffer` veto drop) | Same S3 + `SSDT-S3`; USB-C hubs cause spurious PME wake | S3/S0ix incomplete | Upstream S3 + `-rmbnosleep` block for S0ix-only BIOS | Not supported in stage 3 | S0ix broken (lit freeze) |
| **Non-GPU extras** | `AppleUSBXHCI` 15.8.1, `nvcopy` 2.6.3, `vmwatch`, `vramcrc` | `wlanfix`, `xhci` 25G229 | `xhci` 15.8.1 + 25G229/332 | `nvcopy` 3.1, `displaypolicyd`, About UI | `MendocinoPowerManagement` (CPU CPPC) | `Radeonize` app |

### 3.3 Hardware & Cross-macOS Compatibility Comparison

| Dimension | `winmax2` | `660m-Metal` | `AMDRadeonRembrandtHook` | `raphael-610m-gfx` | `610m-sequoia` | `Radeonized` |
|---|---|---|---|---|---|---|
| **Tested SKUs** | `1681` (6800U / 680M) | `1681` Lenovo 82TL (6600HS / 660M) | `1681` (6800HS); `164d` unbooted | `164e` (8945HX / 610M) | `1506` (7520U / 7320U / 610M) | `1681` (7735HS / 680M) |
| **Desktop / Mini-PC** | 16:10 + `FB0` biased | Laptop-only | `location=="0"` biased | 16:10 + eDP biased | Laptop eDP-only | Untested |
| **Hybrid dGPU** | First `0x1002` `break` + NullMoth eGPU | Single `gGpuPci` (82TL) | First `0x1002` `break` | **Working** (610M eDP + RTX 5060 NullMoth) | Stripped | Requires BIOS iGPU-only |
| **macOS 13 / 14** | Untested | Not supported | Declared, unverified | Untested | Not supported | Declared, **0 artifacts** |
| **macOS 15 (Sequoia)** | **15.8.1** | Not supported | Hardcoded 15.8.1 offsets | Partial (15.8.1 guarded) | **15.8.1 – 15.8.5** | Measured (Darwin 24) |
| **macOS 26 (Tahoe)** | Needs `-lilubetaall` | **Only `25G229`** | Mentions `25G332` | **26.7.4 (`25G422`)** | In testing | Active (`25G342`) |

### 3.4 Critical Pitfalls & Codebase Gaps to Avoid in TurboAPU

1. **Centralize Lilu Kext Registration & Protect `AMDRadeonX6000` from `VegaGfx9`** *(addressed on `main` first)*: `Controller::init()` currently calls `VegaGfx9Backend::init()` unconditionally (registering 11 kexts including `AMDRadeonX6000Framebuffer` and `AMDRadeonX6000`), and `VcnMediaController::processX6000()` rewrites `AMDGFX10Hardware` vtable offsets for GFX9 bridging. `Controller` must own one unified `KextInfo` list (adding `AMDRadeonX6000HWLibs` and `AMDRadeonX6000HWServices`) and route strictly to `activeBackend`; `VcnMediaController` must **never** execute on RDNA 2.
2. **Upgrade `UserPatchEngine` Before Relying on It for GFX10.3** *(addressed on `main` first)*:
   - Current `UserPatchEngine` scans **strictly within single 4096-byte pages** (it does *not* support cross-page matching), whereas `HwlComputePipeBankXor` straddles a 4 KB page boundary on macOS 15 (`0xbfc`).
   - `isGlDriverPath()` hardcodes `"AMDRadeonX5000GLDriver"` and misses `"AMDRadeonX6000GLDriver"`.
   - `verify_dyld_signatures.py` only checks the single byte at `patch_off` instead of the full `[off, off + pat_len)` span against 4 KB boundaries.
3. **Zero Static RVAs / `LC_UUID` Locks / Exact Function-Body Hashes**: Use `solveSymbol` + structural byte-pattern matching + `KernelVersion` dispatch with `patcher.clearError()` graceful fallback.
4. **Generic Runtime ACPI `VFCT` (Mandatory on Tahoe+)**: OpenCore `DeviceProperties` `ATY,bin_image` is dropped on Tahoe `25G229`. Extract `VFCT` at runtime via `IOACPIPlatformExpert::getACPITableData("VFCT", 0)` and synthesize `$PSP` + `vram_info` v2.6 dynamically using live `RCC_CONFIG_MEMSIZE` (`0xde3`) and ATOM memory width supporting **LPDDR5, DDR5, and LPDDR4X** (never reject non-LPDDR5 `type != 34` or lock OEM VBIOS hashes).
5. **Preserve Clean Extension Points Without Hardcoding `0x1681` Only**: Drive Rembrandt matching, rev normalization (`02/03/0b/c1/c2/c8` → `0xC7` + `intRev=0`), and VFCT discovery from unified `HardwareProfile` predicates covering both `0x1681` and `0x164d`. Send `DisallowGfxOff` **before** `ttl_hw_init`/`psp_hw_init`.
6. **Strict Multi-GPU & PCI Spoof Isolation**: Bind every hook to the exact probed `IOPCIDevice*` instance (never `break` on the first `0x1002` GPU). Account for `extendedConfigRead*` (`→0x73ff`) visibility to other components, and refuse dual-active coexistence if a real Navi 23 dGPU shares an un-isolatable global FW descriptor.
7. **Essential Bare-Metal Stability Guards in M1**: Include explicit `HWLibs`↔`Accelerator` synchronization, OSSSYS 5 `IH_RB_WPTR` MMIO read + `clflush`/`mfence` (with **measure-only** IRQ diagnostics — never kill IH ring 0 on normal burst load), `createFbStubs >= 2` (1-connector VBIOS AGDP fix), and `alloclow` (`allocateLargeBlocks`→`allocateNonContiguous`) for 512 MB–1 GB UMA systems.
8. **No `location == "0"` or 16:10 Panel Hardcoding**: Detect real eDP connectors dynamically, support headless/external-only desktops and mini-PCs, and never filter out non-16:10 modes or blind-write `AGDC+0x6914`.
9. **Promote Shared Infrastructure Out of `VegaGfx9/`** *(addressed on `main` first)*: Move `FirmwareStore` (single-TU `.incbin` owner), `AgdpPolicy`, `DisplayTopology`, and `Backlight` (decoupled from `DisplayX6000.hpp`) into shared layers before adding `Rdna2Gfx103`.
10. **Clean-Room Licensing & Scope Discipline**: Never copy source code from GPL-2.0 or unlicensed repositories, never commit AMD firmware binaries to Git, and keep `xHCI`, NullMoth `nvcopy`, About UI, and CPU CPPC out of TurboAPU.

---

## 4. Implementation Difficulty Assessment (Rembrandt `v0.8.0`)

| Subsystem | Difficulty | Risk | Key Engineering Challenge |
|---|---|---|---|
| `HardwareProfile` / PCI Spoof / Runtime `VFCT` | **Low** | Low | Unified `1681`/`164d` predicate, rev normalization, LPDDR5/DDR5/LPDDR4X `vram_info` v2.6 |
| `yellow_carp_*.bin` Manifest + Runtime Slicing | **Low** | Low | Pinning SHA-256 in `manifest.json` (~0.5–0.8 MB DEFLATE added → ~2.1–2.4 MB Release) + Linux FW header slicing |
| User-space `pipeBankXor = 0` (`Specs/user_patches_gfx103.json`) | **Low–Medium** | Low | Verifying `HwlComputePipeBankXor` across macOS 13–26 `dyld_shared_cache` slices (`X6000MTL`, `X5000MTL`, `BronzeMTL`, `VA1`, `VA2`) |
| `AMDRadeonX6000HWLibs` (FW Descriptors, PSP `13.0.3`, GC `10.3.3`, SDMA) | **Medium** | Medium | Cross-version symbol stability across Darwin 22–25; explicit `HWLibs`↔`Accelerator` readiness barrier; `0x100f → 0x1010` 660M 6-CU mask mirror |
| SMU `13.0.1` (Direct MMIO `0x16282/292/29a`) | **Medium–High** | Medium | Early `DisallowGfxOff`, safe PowerPlay event-chain guard, conservative GFXCLK/FCLK without tripping PMFW VDD current limiter |
| `AMDRadeonX6000` Accelerator (`startKIQ`, `alloclow`, IH `clflush`) | **Medium–High** | High | Reliable command submission, 512 MB UMA stability, `IOPCIDevice*` instance isolation, zero UUID-locked private calls |
| `AMDRadeonX6000Framebuffer` (DCN 3.0.2 → 3.1.2, DMUB, HDMI/DP/USB-C, Backlight, Clamshell) | **Very High** | High | Largest surface area across laptops, mini-PCs, and multi-port hotplug across macOS 13–26 |
| VCN 3.1 Decode & Encode + `AudioDcn` (`1002:1640`) | **Medium–High** | Medium | `ativvaxy_vcn3_1.dat` + `_mmhub_2_3_0_initialize_registers` + 214-reg `AMDMMHub_2_1_1` (`0x1A000`) + PMFW `0x06/07/21/22`; DCN 3.1 audio MMIO offsets |
| S3 Sleep/Wake (`_vbs_post`, GART, opt-in USB4 NHI) & S0ix | **Very High** | High | OEM BIOS differences (Modern Standby `_S3` hiding, USB4 NHI `1022:162f`, USB-C PME spurious wakes) |

---

## 5. Target Architecture Inside TurboAPU

> **Note**: Shared-layer items (`Controller`, `PciDevice`, `FirmwareStore`, `Subsystems/Display/`, `UserPatchEngine`, `Tests/verify_*.py`) are planned to land first on `main` (`0.7.x`) with zero Vega behavior change before rebasing `feat/rdna2-gfx103`.

```text
TurboAPU/
├── Specs/
│   ├── user_patches_gfx9.json
│   └── user_patches_gfx103.json              # New: GFX10.3 pipeBankXor=0 rules (single source of truth)
├── TurboAPU/
│   ├── Core/
│   │   ├── HardwareProfile.{hpp,cpp}         # Enable Rembrandt 1681/164d; keep 164e/1506/13c0/163f reserved
│   │   ├── PciDevice.{hpp,cpp}               # (main) Expose IOPCIDevice*, decouple Vega MMIO offsets
│   │   ├── Controller.{hpp,cpp}              # (main) Unified KextInfo + onKextLoadForce router -> activeBackend
│   │   └── Config.{hpp,cpp}                  # Add -tahybrid, opt-in USB4/displaypolicyd/PAT-WC flags
│   ├── Firmware/
│   │   ├── manifest.json                     # Extend pinned SHA-256 with yellow_carp_*.bin (Rembrandt only in v0.8.0)
│   │   ├── fetch_firmware.py                 # Deduplicated DEFLATE pack into single FirmwareBundle.inc
│   │   └── FirmwareStore.{hpp,cpp}           # (main) Promoted from VegaGfx9: shared inflater, Toc/Vcn roles, header slicer
│   ├── Subsystems/
│   │   ├── Display/                          # (main) Promoted from VegaGfx9: AgdpPolicy, DisplayTopology, Backlight
│   │   ├── Media/                            # Vega VcnMediaController (strictly VegaGfx9-gated) + shared VcnQuotaTracker
│   │   ├── Memory/                           # Vega X5000Memory (strictly VegaGfx9-gated)
│   │   └── UserSpace/                        # (main) Upgraded UserPatchEngine: 4 KB cross-page match, arch dispatch, X5000/X6000GLDriver
│   └── Backends/
│       ├── VegaGfx9/                         # Unchanged Vega runtime behavior
│       └── Rdna2Gfx103/                      # New modular, architecture-neutral backend
│           ├── Rdna2Gfx103Backend.{hpp,cpp}  # IApuBackend lifecycle, boot-arg gating, HWLibs<->Accel barrier, instance filter
│           ├── Rdna2Vbios.{hpp,cpp}          # Runtime ACPI VFCT reader + $PSP / vram_info v2.6 (LPDDR5/DDR5/LPDDR4X) + rev norm
│           ├── Rdna2Firmware.{hpp,cpp}       # HWLibs FW descriptors, TOC inject, front-door flag clears, FW 30-32 skip, DMCUB
│           ├── Rdna2Smu.{hpp,cpp}            # SMU 13.0.1 direct MMIO mailbox, early DisallowGfxOff, PowerPlay event-chain guard
│           ├── Rdna2Gfx.{hpp,cpp}            # GC 10.3.3 golden regs, 0x100f->0x1010 CU mask mirror, SDMA GB_ADDR_CONFIG sync
│           ├── Rdna2Accel.{hpp,cpp}          # AMDRadeonX6000 KIQ, UMA PA, alloclow, IH clflush, createFbStubs>=2, hybrid isLowPower
│           ├── Rdna2Display.{hpp,cpp}        # X6000Framebuffer DCN 3.0.2->3.1.2 remap, DMUB, hotplug, retimer, PWM, clamshell
│           └── Rdna2Vcn31.{hpp,cpp}          # VCN 3.1 decode/encode, ativvaxy_vcn3_1.dat, MMHUB 2.3 (0x1A000), PMFW VCN/JPEG
├── Tests/
│   ├── verify_kc_symbols.py                  # (main) Add 26.7.4-kc + X6000/X6000HWLibs/X6000HWServices/X6000Framebuffer
│   └── verify_dyld_signatures.py             # (main) Add 26.7.4-dyld + multi-arch spec + full-pattern 4 KB boundary check
└── docs/
    ├── RDNA2_GFX103_PLAN.md                  # This document
    └── PROVENANCE.md                         # Record every verified Apple KC/dyld symbol & AMD/Linux spec basis
```

---

## 6. Staged Milestone Roadmap

### Pre-Requisite (`main` branch, `0.7.x`)
- Execute the zero-behavior-change shared-infrastructure & test-script hardening plan (`TurboAPU_Main_PreRdna2_Refactor_Plan.md`) on `main` (`Controller` unified routing, `UserPatchEngine` 4 KB cross-page + arch dispatch + `X6000GLDriver`, `verify_*.py` full-span boundary check, `FirmwareStore` / `Subsystems/Display/` promotion, `PciDevice` decoupling, reserved PCI IDs in `HardwareProfile`).
- Rebase `feat/rdna2-gfx103` onto the updated `main` before starting M0.

### M0 — Offline Cross-Version Audit (Rembrandt Focus)
- **Goal**: Confirm symbol, signature, and `yellow_carp` firmware coverage across macOS 13–26 *before* writing runtime hooks.
- **Tasks**:
  1. Audit `AMDRadeonX6000HWLibs`, `AMDRadeonX6000`, `AMDRadeonX6000HWServices`, and `AMDRadeonX6000Framebuffer` symbols across all local KC samples (`13.6.7`, `14.3`, `14.8.9`, `15.8.1`, `26.7.1`, `26.7.4`).
  2. Audit `HwlComputePipeBankXor` across `13.6.2`, `14.6.0`, `15.8.3`, `26.7.1`, `26.7.4` `dyld_shared_cache` slices (`X6000MTL`, `X5000MTL`, `BronzeMTL`, `VA1`, `VA2`).
  3. **Track sample gaps transparently**:
     - `AMDRadeonX6000GLDriver` is currently absent across all macOS 13–26 local samples (existing `GLDriver.bin` files are `AMDRadeonX5000GLDriver`); note that this is **no longer an M1 blocker for 660M/680M** (it only blocks 2-CU 610M OpenGL `GE_PC_ALLOC` validation if 610M is revisited later).
     - `26.7.4-dyld` lacks `METAL.text.bin` (`26.7.1-dyld` has it) and `15.6-kc` lacks a KC (`15.8.1-kc` covers Sequoia).
  4. Verify/pin `yellow_carp_*.bin` SHA-256 digests in `Firmware/manifest.json` from `linux-firmware` and validate runtime header slicing in host C++17 tests.
  5. Document every verified symbol, offset, and public AMD/Linux spec in `docs/PROVENANCE.md`.
- **Exit criteria**:
  - `verify_kc_symbols.py` outputs a complete macOS 13–26 X6000 matrix; `verify_dyld_signatures.py` validates `Specs/user_patches_gfx103.json` with zero false positives and full 4 KB boundary reporting.

### M1 — Rembrandt Core Bring-Up, Firmware/PSP, SMU, GC, Metal & `alloclow`
- **Goal**: Boot Rembrandt (`1681`/`164d`, Radeon 660M / 680M) to stable `AMDRadeonX6000` attach + Metal acceleration with 512 MB UMA resilience and zero `/L/E` modifications.
- **Tasks**:
  1. Enable `1681`/`164d` (Rembrandt) in `HardwareProfile` behind `Rdna2Gfx103Backend` with safe kill-switch boot-arg.
  2. Implement `Rdna2Vbios`: runtime `IOACPIPlatformExpert::getACPITableData("VFCT", 0)` + generic `$PSP` v2.1 & `vram_info` v2.6 synthesis (`RCC_CONFIG_MEMSIZE` + LPDDR5/DDR5/LPDDR4X width), unified `→0x73ff` spoof with PCI revision normalization (`→0xC7` + `intRev=0`).
  3. Implement `Rdna2Firmware`: runtime `yellow_carp` container slicing, `_gc_10_3_4_*` descriptor routing, production-fused front-door flag clearing, `_psp_tmr_init` TOC injection, Navi 23 FW type `30–32` skips, and DMCUB load prep.
  4. Implement `Rdna2Smu` (SMU `13.0.1` direct MMIO `0x16282/292/29a`, early `DisallowGfxOff` **before** `ttl_hw_init`/`psp_hw_init`, safe PowerPlay event-chain guard) and `Rdna2Gfx` (GC `10.3.3` golden regs, `0x100f → 0x1010` 660M 6-CU mask mirror, SDMA `GB_ADDR_CONFIG` sync).
  5. Implement `Rdna2Accel`: explicit `HWLibs`↔`Accelerator` synchronization, `populateDeviceInfo`/`populateXGmiConfig`, `adjustVRAMAddress` + `vm+0xc |= 8`, `updateHWInfoClocks`, `getHWChannel` SDMA0 clamp, `shouldAllocScanoutDcc=0`, **`alloclow` (`allocateLargeBlocks`→`allocateNonContiguous`)**, bare-metal IH `IH_RB_WPTR` MMIO read + `clflush`/`mfence` (measure-only IRQ telemetry), `createFbStubs >= 2`, and strict `IOPCIDevice*` instance binding.
  6. Wire `Specs/user_patches_gfx103.json` → `UserPatchesGfx103.generated.hpp`: `HwlComputePipeBankXor = 0` across all 5 shared-cache AMD images.
- **Exit criteria**:
  - Host C++17 unit tests pass (LPDDR5/DDR5 VFCT synthesis, `yellow_carp` slicing, golden table, 4 KB cross-page matching, `make audit`).
  - Live boot on macOS 15 or 26 attaches `AMDRadeonX6000`, passes Metal smoke tests without swizzle corruption, handles 512 MB UMA cleanly, and degrades gracefully on unverified symbols.

### M2 — Rembrandt Display Stack (DCN 3.0.2 → 3.1.2, DMUB) & Multi-Form-Factor
- **Goal**: Reliable internal & external displays across Rembrandt laptops, mini-PCs, and dual-GPU systems.
- **Tasks**:
  1. Implement `Rdna2Display` DCN 3.0.2 → 3.1.2 register remap table (299 regs, independently verified against Linux DCN headers + Apple KC), ODM/HUBPRET bitfield remaps, PG domain shadow, `gPhyValid` hole guard, 5→4 pipe cap (`CC_DC_PIPE_DIS |= 0x10`), DAL SMU `0x16274 → 0xFF` fast-fail, CRB `28` / DET `6` sizing, `DP_DTO` 600/730 rescale, HUBP aperture & stutter/DCC fixes.
  2. Implement DMUB reset/boot option sequence (`DMCUB_CNTL2.SOFT_RESET`, `MMHUBBUB_SOFT_RESET`, `DMCUB_SCRATCH14`, direct VBIOSSMC clock votes & Z-state handling).
  3. Integrate shared `Backlight` + `AgdpPolicy` + `DisplayTopology` with dynamic internal eDP detection (no `location == "0"` or 16:10 assumptions).
  4. Support HDMI / DP / USB-C multi-port hotplug, Fixed VS/PE USB-C retimer (`DPCD 0xF004F`), HiDPI, and Clamshell Mode.
  5. Implement `-tahybrid` dual-GPU mode (`isLowPower=1` on iGPU + opt-in `displaypolicyd` GMUX bypass) alongside default dGPU yield and Navi 23 coexistence conflict guard.
- **Exit criteria**:
  - Clean internal panel + external display hotplug on laptops; headless/external-only path audited for mini-PCs (no `FB0` assumption); `-tahybrid` and default yield verified.

### M3 — VCN 3.1 Media (Decode & Encode), Audio, Clocks, Memory & S3 Sleep
- **Goal**: Hardware H.264/HEVC decode & encode, HDMI/DP audio, dynamic clocking, orphan VRAM resilience, and S3 sleep/wake.
- **Tasks**:
  1. Implement `Rdna2Vcn31`: serve `ativvaxy_vcn3_1.dat` (`yellow_carp_vcn.bin`), invoke Apple's `_mmhub_2_3_0_initialize_registers`, remap all 214 `AMDMMHub_2_1_1::fillVMRegisters` entries to MMHUB 2.3 seg 1 (`0x1A000`), wire PMFW `PowerUp/DownVcn` (`0x07`/`0x06`) & `PowerUp/DownJpeg` (`0x22`/`0x21`), enable H.264/HEVC hardware decode, and evaluate H.264/HEVC hardware encode across macOS 13–26.
  2. Extend `AudioDcn` for RDNA 2 HDA (`1002:1640`) and DCN 3.1 AZ/AFMT MMIO offsets while keeping `AppleALC` coexistence guards.
  3. Add conservative dynamic GFXCLK/FCLK control (respecting PMFW shared CPU+GPU VDD current-limiter cliff; avoiding spin-heavy threads) + optional `THM_TCON_CUR_TMP` (`0x16600`) telemetry, and evaluate symbol-based orphan VRAM pressure handling without UUID-locked private calls.
  4. Evaluate S3 sleep/wake (`_vbs_post`, GART save/restore, opt-in USB4 NHI `1022:162f` `SLP` handoff) and document BIOS caveats (Modern Standby / USB-C PME wake).
  5. Separately evaluate `PAT WC` + `Metal IBWB (0x400 → 0x000)` performance patches (applicable to both RDNA 2 and Vega, gated behind an opt-in boot-arg pending cross-version stability validation).
- **Exit criteria**:
  - VideoToolbox H.264/HEVC hardware decode (and cross-version validated encode) verified; zero GPU hang/allocation storms under sustained load; sleep/wake boundaries documented per hardware form factor.

### Lowest Priority / Future (`v0.8.x+`)
- **Radeon 610M dual silicon families**: Raphael / Dragon Range (`1002:164e`, GC `10.3.6` / SMU `13.0.5` SMN / DCN `3.1.5`) and Mendocino (`1002:1506`, GC `10.3.7` / PSP `13.0.8` `SETUP_TMR` / DCN `3.1.6` + optional `-tagopfb` fallback). All preserved findings reside in Sections 2 and 3.
- **Granite Ridge** (`1002:13c0`, Ryzen 9000 AM5) and **Van Gogh** (`1002:163f`).
- **S0ix Modern Standby** research (if feasible without OEM ACPI overrides).

---

## 7. Key Risks & Mitigations

| Risk | Impact | Mitigation |
|---|---|---|
| No live Rembrandt hardware during early development | Slow iteration on DCN 3.1.2 / DMUB / S3 edge cases | Maximize host C++17 unit tests (VFCT, FW slicing, GC golden, 4 KB cross-page matcher, DCN remap) and expose rich `ioreg` telemetry + per-subsystem `-ta*` kill switches. |
| DCN 3.0.2 → 3.1.2 register mismatch across macOS builds | Black screen / display freeze on external monitors | Derive remap table strictly from public Linux DCN headers + Apple KC disassembly; gate risky optional behaviors behind boot-args during bring-up. |
| Low-UMA BIOS carve-outs (512 MB – 1 GB) | `Failed to allocate` storms / WindowServer crashes | Land `alloclow` directly in M1; evaluate safe symbol-based orphan VRAM pressure handling in M3 without UUID-locked private calls. |
| Hybrid dual-GPU coexistence with native AMD Navi 23 (`0x73ff`) | Global HWLibs FW descriptor edits could corrupt a real X6000 dGPU | Enforce strict `IOPCIDevice*` instance checks in every hook; if a real Navi 23 dGPU is present and global descriptors cannot be isolated, log a warning and refuse dual-active mode. |
| Missing `AMDRadeonX6000GLDriver` across macOS 13–26 local samples | Low impact for `v0.8.0` (660M/680M); blocks offline 2-CU OpenGL `GE_PC_ALLOC` validation if 610M is pursued later | Document transparently in M0; collect only if OpenGL patching or 610M support is re-prioritized; unverified builds always degrade gracefully. |
| `VegaGfx9` regression during pre-requisite refactor | Breaks working macOS 13–26 Vega APUs | Land all shared-layer refactoring on `main` (`0.7.x`) first with full Vega `make audit` + host tests + build verification before rebasing `feat/rdna2-gfx103`. |
