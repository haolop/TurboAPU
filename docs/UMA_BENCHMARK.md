# Optional UMA benchmarks

These tools are for a local development system. They generate synthetic video
and textures. No EFI, NVRAM, clock or sleep settings are changed by the tools.
Run `make test` for the offline checks. The live probes are opt-in.

## What this change exercises

The [memory policy](X5000_UNIFIED_MEMORY.md) covers mapping lifetimes and
texture reuse. Run the policy tests with `make test`. With the `v0.7.4` tag
available, `python3 Tests/bench_uma_lookup.py` compares host lookup costs.
The optional GPU probes below measure allocation patterns and record driver
counter deltas. They are built separately from the kext.

The default protocol uses the active UMA driver. It records the main display,
power source and driver settings. A lower AppKit frame rate ceiling takes
precedence over the display mode. If the mode lacks a refresh rate, pass
`--hz` with the active rate. A long interval exceeds 1.5 frame periods.
Variable refresh and application limits can affect callbacks. Keep the mode,
power source and background load stable, including between comparison runs.

Live VCN recovery counters are optional in the default protocol. The report
marks unavailable coverage. Partial or changing telemetry fails validation.
An enabled mapping cache does not guarantee hits. Counts are system-wide.
A capture without hits cannot establish the benefit of reuse.

With local samples, `make verify-kc` checks the X5000 mapping commit, release
and unmap symbols. The user-space validator also recognizes macOS 26.7.5
dyld and GL inputs. Run `make verify-dyld` to check the existing Metal working-set
and segment patterns and the GL share-group and resource-list patterns along
with the rest of the user-space rules. Review skipped sample messages before
drawing conclusions about coverage.

## Daily use

Use macOS 14+ with an unlocked display, a current macOS SDK, Python 3 and
a TurboAPU build exposing medium texture telemetry. Keep the windows visible.
Always specify a new output directory to preserve interrupted runs.

```sh
python3 -B Tools/uma_experience.py --out build/ux-base
python3 -B Tools/uma_experience.py --out build/ux-repeat --media build/ux-base/media
python3 -B Tools/uma_experience.py --report build/ux-base
```

The AVKit trials distinguish each process's first open from later opens.
They measure readiness and zero-tolerance seek completion. The Dock timings
include the configured animation duration. WebKit runs a local scroll test
with and without video. Report callback gaps separately from WebKit's own
frame counters. The HTML reports use Chinese labels. The CSV files can be
analyzed independently.

To verify the generated samples separately with VideoToolbox, run
`make uma-experience` and use the resulting `uma_experience verify-hardware`
from the media directory. A hardware session confirms that these samples
can decode in hardware. It cannot identify the player renderer or establish
when a frame appeared on the monitor.

## Window motion

`make uma-present` requires macOS 14.4 or later. The direct `control` mode
moves and resizes the test window without sampling the display. From the
media directory, invoke the built `uma_present control 2` using its absolute path.
The optional paired observer uses ScreenCaptureKit and may need screen recording
permission. It can change the cadence being measured. To run this comparison
from the repository root, use the following command.

```sh
python3 -B Tools/uma_present.py --out build/ux-motion --media build/ux-base/media
```

Only add `--overview` if you intend to exercise Mission Control.
The control measures request timing. Displayed-frame timing needs separate evidence.

For a complete matched run on macOS 14.4+, run the commands below. The daily
runner combines the six application groups with two window control blocks.
It does not request screen capture or open Mission Control. The standalone
window runner also supports `--control-only`.

```sh
python3 -B Tools/uma_daily.py build/daily/baseline --capture
python3 -B Tools/uma_daily.py build/daily/candidate --capture --media build/daily/baseline/experience/media
python3 -B Tools/uma_daily.py build/daily
```

Repeat with the same binary to estimate variation, or change the driver
between runs. The last command checks trial hashes, input fingerprints,
power, displays, host settings and error counters offline. It writes a
comparison report and two CSV files. Archived clock-guard pairs retain their
distinct-driver, guard and VCN readiness requirements. Never mix protocols.

## Display-paced comparison

```sh
make uma-probe uma-textures
build/Tests/uma_frame_probe hevc churn
build/Tests/uma_frame_probe hevc reuse
build/Tests/uma_frame_probe hevc pipeline
build/Tests/uma_texture_probe normal
build/Tests/uma_texture_probe reserve
```

Compare identical modes across builds. Churn creates a new output texture
for each frame. Reuse holds an application texture. Serial and pipelined
display tests require macOS 14+ and compare GPU completion against display-link
targets. Do not count unavailable presentation timestamps as displayed frames.
The reserve test changes native memory pressure and should be kept separate
from normal texture trials.

Run the 11 workloads on the active display with a fixed 4K source. The
display-paced suite requests one frame per target interval, including on
high-refresh displays. This is a stress test. Ordinary playback is covered
separately above. The example runs one block for a quick check.

```sh
python3 -B Tools/uma_bench.py auto --rounds 1 --out build/frames
python3 -B Tools/uma_report.py build/frames
```

Pass two matched `auto` folders to `uma_report.py` for a comparison.
Do not mix these with the original A/B/C presets. The preset experiment uses one 4K 60 Hz
display, a 0.7.4 baseline and the same 0.7.5 development binary for Balanced
and Extreme. The latter profiles require SMU12 policy receipts and UMA
telemetry version 2 plus live VCN counters. Test each configuration independently on a prepared host.
Missing counters, a driver reset or a thermal warning invalidate a run.
Recheck any apparent benefit on a second run before attributing it to the driver.
