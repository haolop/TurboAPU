#!/usr/bin/env python3
# Copyright (c) 2026 weachy.
# SPDX-License-Identifier: BSD-3-Clause
"""Measure changes to a private test window and compare with an unobserved control."""
import argparse
from html import escape
import json
import math
from pathlib import Path
import shutil
from statistics import median
import subprocess

from uma_experience import ROOT, check, counters, digest, stamp
import uma_bench as bench
import uma_report as report

BIN = ROOT / "build/Tests/uma_present"
SOURCE = ("uma_present.m", "uma_probe_common.h")
ACTIONS = {
    "control": ("idle", "move", "resize"),
    "windows": ("idle", "move", "resize", "minimize", "restore"),
    "overview": ("overview-in", "overview-out"),
}
NAMES = {"move": "移动", "resize": "缩放", "minimize": "最小化", "restore": "恢复",
         "overview-in": "进入调度中心", "overview-out": "退出调度中心"}


def plan(overview, control_only=False):
    if control_only:
        check(not overview, "Overview requires observation")
        return [("control", 2), ("control", 2)]
    blocks = [("control", 2), ("windows", 2), ("windows", 2), ("control", 2)]
    if overview:
        blocks.insert(0, ("overview", 4))
    return blocks


def collect(folder, media, overview, control_only=False, hz=None):
    host = bench.capture_host(hz)
    before = counters(host["ac"])
    subprocess.run(["make", "uma-present", "uma-experience"], cwd=ROOT, check=True)
    subprocess.run([str(BIN.with_name("uma_experience")), "verify"], cwd=media, check=True, timeout=30)
    folder.mkdir(parents=True, exist_ok=False)
    raw, source = folder / "raw", folder / "source"
    raw.mkdir()
    source.mkdir()
    for name in SOURCE + ("uma_present.py", "uma_experience.py", "uma_bench.py", "uma_report.py"):
        shutil.copy2(ROOT / "Tools" / name, source / name)
    shutil.copy2(ROOT / "Makefile", source / "Makefile")
    shutil.copy2(BIN, folder / BIN.name)
    shutil.copyfile(media / "hevc.mp4", folder / "hevc.mp4")
    paths = [source / name for name in SOURCE] + [folder / "hevc.mp4"]
    meta = dict(schema=2, host=host, started=stamp(), before=before, overview=overview, control_only=control_only,
                inputs={p.name: digest(p) for p in paths}, program=digest(folder / BIN.name), complete=False, runs=[])
    bench.save(folder / "run.json", meta)
    for i, (mode, rounds) in enumerate(plan(overview, control_only), 1):
        check(not (folder / "STOP").exists(), "Stopped by request")
        name = f"{i:02d}-{mode}"
        print(stamp(), name, rounds, "paired rounds", flush=True)
        with (raw / (name+".jsonl")).open("x") as output, (raw / (name+".log")).open("x") as log:
            subprocess.run([str(folder / BIN.name), mode, str(rounds)], stdout=output, stderr=log,
                           cwd=folder, check=True, timeout=100)
        check(counters(host["ac"]) == before, "Driver errors after " + name)
        meta["runs"].append(name)
        bench.save(folder / "run.json", meta)
    check(bench.capture_host(hz) == host, "Machine changed during measurement")
    after = counters(host["ac"])
    check(after == before, "Counter change after window measurement")
    meta.update(finished=stamp(), after=after, complete=True)
    bench.save(folder / "run.json", meta)


def window_times(events, name, gap_ms=25):
    """Separate a repeated position at a sampled refresh from a gap in observation."""
    previous, previous_change = None, None
    changes, gaps, unknown = [], [], 0
    missing = False
    for time, status, area, changed in events:
        check(math.isfinite(time) and time >= 0 and (previous is None or time > previous), "Invalid timestamp")
        check(status in (0, 1, 4) and (not changed or status == 0) and 0 <= area <= 384*216,
              "Invalid observer event")
        if previous is not None and time-previous > gap_ms:
            missing = True
        previous = time
        if not changed:
            continue
        if previous_change is not None:
            gaps.append(time-previous_change)
            if missing:
                unknown += 1
        previous_change, missing = time, False
        changes.append((time, area))
    if name == "idle":
        check(not changes, "Static control showed motion")
        return {}
    check(len(changes) >= 4, f"Too few visible changes for {name}")
    first, last = changes[0][1], changes[-1][1]
    if name in ("minimize", "overview-in"):
        check(last < first*.9, "No observed contraction")
    if name in ("restore", "overview-out", "resize"):
        check(last > first*1.1, "No observed expansion")
    long = sum(dt > gap_ms for dt in gaps)
    return dict(first_ms=changes[0][0], span_ms=changes[-1][0]-changes[0][0], intervals=len(gaps),
                long=long, uncertain=unknown, confirmed=long-unknown, p95_ms=report.pct(gaps,95), max_ms=max(gaps))


def parse(mode, count, items, gap_ms=25, video=None):
    order = [(r, (r % 2 == 0) != bool(j), task)
             for r in range(1,count+1) for j in range(2) for task in ACTIONS[mode]]
    check([(a["round"], a["metrics"]["playing"], a["case"]) for a in items] == order, "Trial order mismatch")
    output = []
    for item, (r, play, name) in zip(items, order):
        c, m = item["counters"], item["metrics"]
        check(item["thermal"] in (0, 1), "Thermal fault")
        report.check_faults(c, video)
        check(all(v >= 0 for v in c.values()), "Counter decreased")
        check(m["ms"] > 0 and math.isfinite(m["ms"]), "Invalid trial duration")
        ratio = m["video_s"] * 1000/m["ms"]
        check(.9 < ratio < 1.1 if play else abs(ratio) < .01, "Unexpected video clock")
        row = dict(mode=mode, trial=r, case=name, play=play, duration_ms=m["ms"], video_s=m["video_s"],
                   cache_mib=item["cache_before"]/2**20, hits=c["hot_cache_hits"], medium=c["hot_cache_medium_mapped_hits"],
                   misses=c["hot_cache_misses"], miss_mib=c["hot_cache_miss_bytes"]/2**20,
                   evictions=c["hot_cache_evictions"], slots_rejected=c["hot_cache_skip_slots"],
                   budget_rejected=c["hot_cache_skip_budget"], pool=c["pool_requests"],
                   surfaces=c["surfaces"], textures=c["textures"], map_ms=(c["map_va_ns"]+c["unmap_va_ns"])/1e6,
                   create_ms=c["backing_create_ns"]/1e6, free_ms=c["backing_free_ns"]/1e6)
        if mode != "control":
            row.update(window_times(m["events"], name, gap_ms))
        else:
            check("events" not in m, "Unexpected observation in control")
        if name in ("move", "resize"):
            requests, costs = m["requests_ms"], m["cost_ms"]
            check(len(costs) == len(requests)+1 and sum(requests) >= 999 and
                  all(math.isfinite(v) and v >= 0 for v in requests+costs), "Bad request timing")
            row.update(requests=len(requests), late=sum(x > gap_ms for x in requests),
                       request_p95=report.pct(requests,95), cost_p95=report.pct(costs,95), cost_max=max(costs))
        output.append(row)
    return output


def load(folder):
    meta = json.loads((folder/"run.json").read_text())
    check(meta["schema"] in (1, 2) and meta["complete"] and meta["after"] == meta["before"], "Incomplete run")
    for name in (*SOURCE, "hevc.mp4"):
        path = folder/name if name.endswith(".mp4") else folder/"source"/name
        check(meta["inputs"][name] == digest(path), "Changed input " + name)
    if meta["schema"] == 2:
        check(digest(folder / BIN.name) == meta["program"], "Window executable changed")
    gap = report.capture_limit(meta)
    groups = plan(meta["overview"], meta.get("control_only", False))
    names = [f"{i:02d}-{mode}" for i, (mode, _) in enumerate(groups, 1)]
    check(names == meta["runs"], "Wrong blocks")
    rows = []
    for label,(mode,count) in zip(names,groups):
        items = [json.loads(line) for line in (folder/"raw"/(label+".jsonl")).read_text().splitlines()]
        rows.extend(dict(block=label,**row) for row in parse(mode, count, items, gap, report.has_video(meta["before"])))
    return meta, rows


def summarize(rows):
    results = []
    for mode in ("windows","overview","control"):
        for name in ACTIONS[mode]:
            if name == "idle":
                continue
            for play in (False,True):
                group = [x for x in rows if (x["mode"],x["case"],x["play"]) == (mode,name,play)]
                if not group:
                    continue
                agg = dict(mode=mode,case=name,play=play,n=len(group))
                for k in ("intervals","long","uncertain","confirmed","requests","late","hits","medium","misses",
                          "evictions","budget_rejected","slots_rejected","surfaces","textures"):
                    if k in group[0]:
                        agg[k] = sum(x[k] for x in group)
                for k in ("first_ms","p95_ms","request_p95","cost_p95","map_ms","create_ms","free_ms","cache_mib"):
                    if k in group[0]:
                        agg[k] = median(x[k] for x in group)
                for k in ("max_ms","cost_max"):
                    if k in group[0]:
                        agg[k] = max(x[k] for x in group)
                results.append(agg)
    return results


def build_report(folder):
    meta, rows = load(folder)
    summary = summarize(rows)
    report.csv_write(folder/"trials.csv", rows)
    report.csv_write(folder/"summary.csv", summary)
    host = meta["host"]
    gap = bench.interval_limit(host)
    desc = [bench.screen_label(host), host["cpu"], host["os"], *host["args"], host["turbo"]["uuid"]]
    observed = [r for r in summary if "intervals" in r]
    timing = [r for r in summary if "requests" in r]
    labels = lambda x: [NAMES[x["case"]], "4K 播放中" if x["play"] else "暂停"]
    h = ['<!doctype html><html lang="zh-CN"><meta charset="utf-8">',
         '<meta name="viewport" content="width=device-width, initial-scale=1"><title>窗口动画与播放</title>',
         '<style>'+report.STYLE+'</style><main><header><small>TurboAPU · 窗口动画</small>',
         '<h1>窗口动画与 4K 视频</h1><p>'+escape(meta["started"])+'</p><p>'+escape(" · ".join(desc))+'</p></header>',
         '<h2>窗口请求间隔</h2><p>同一个测试进程内交替暂停与播放本地 4K60 HEVC。'
         '移动、缩放各用一秒。每次系统显示回调在主线程发出一次窗口操作，记录请求间隔和调用耗时。'
         '表内 P95 为各轮 P95 的中位数。</p>',
         report.table(f'动作|视频|画面采样|轮数|请求间隔超过 {gap:g} ms|间隔 P95 · ms|调用耗时 P95 · ms',
                      [labels(x)+["关" if x["mode"] == "control" else "开",x["n"],f'{x["late"]} / {x["requests"]}',
                                  f'{x["request_p95"]:.2f}', f'{x["cost_p95"]:.2f}']
                       for x in sorted(timing,key=lambda x:(x["case"],x["play"],x["mode"]))]),
         '<p class="note">应用发出请求的时间无法证明面板实际亮起的时刻。画面采样会额外触发合成和缩放工作。</p>']
    if observed:
        h += [
         '<h2>开采样时的合成画面变化</h2><p>只跟踪测试窗口，在 384 × 216 缩略图内用着色面积和位置去重。'
         f'仅计算第一次至最后一次变化之间的间隔。超过 {gap:g} ms 时，若中间的采样本身也断档，单独标为不确定。'
         '各轮保留原始时间戳、状态、面积与变化标记，未保存画面。静止对照用于排除误报。</p>',
         report.table(f'动作|视频|轮数|变化间隔数|超过 {gap:g} ms|其中采样断档|最长 · ms|首次变化中位数 · ms',
                      [labels(x)+[x["n"],x["intervals"],x["long"],x["uncertain"],
                                  f'{x["max_ms"]:.1f}',f'{x["first_ms"]:.1f}'] for x in observed])]
    h += [
         '<h2>了解驱动活动</h2><p>全系统增量包含后台活动。映射和解除的累计时间取各轮中位数，'
         '不能与动画时间直接相加。只有在同一负载和另一版驱动对照后才能解释收益。</p>',
         report.table('动作|视频|画面采样|映射与解除 · ms|中等命中|所有命中|未命中|槽位拒绝|新建表面',
                      [labels(x)+["关" if x["mode"] == "control" else "开",f'{x["map_ms"]:.2f}',x["medium"],
                                  x["hits"],x["misses"],x["slots_rejected"],x["surfaces"]] for x in summary]),
         f'<p>中等纹理 · {bench.cache_label(host, sum(r["medium"] for r in rows))}。'
         f'{report.telemetry_note(meta["before"])}测试窗口由脚本驱动。'
         '移动与缩放未包含触控板输入延迟。视频时钟已核对，画面采样不统计视频本身的帧。</p></main></html>']
    (folder/"report.html").write_text("".join(h), encoding="utf-8")
    print("Report",folder/"report.html")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--out", type=Path)
    mode.add_argument("--report", type=Path)
    parser.add_argument("--media", type=Path, help="Folder with verified H.264 and HEVC samples")
    capture = parser.add_mutually_exclusive_group()
    capture.add_argument("--control-only", action="store_true", help="Measure window requests without observing pixels")
    capture.add_argument("--overview", action="store_true", help="Also open and close Mission Control for eight paired transitions")
    parser.add_argument("--hz", type=float, help="Main display Hz if missing from the mode")
    args = parser.parse_args()
    if args.out:
        if not args.media:
            parser.error("--out requires --media")
        collect(args.out.resolve(), args.media.resolve(), args.overview, args.control_only, args.hz)
    elif args.media or args.overview or args.control_only or args.hz is not None:
        parser.error("Capture options require --out")
    build_report((args.out or args.report).resolve())
