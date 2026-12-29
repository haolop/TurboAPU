#!/usr/bin/env python3
# Copyright (c) 2026 weachy.
# SPDX-License-Identifier: BSD-3-Clause
"""Record local AVKit, AppKit and WebKit tasks. Does not modify driver or system settings."""

import argparse
import datetime as dt
import hashlib
import json
import math
from html import escape
from statistics import median
from pathlib import Path
import shutil
import subprocess

import uma_bench as bench
import uma_report as report

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "Tools/uma_experience.m"
PAGE = ROOT / "Tools/uma_experience.html"
PROBE = ROOT / "build/Tests/uma_experience"
MOVIES = ("h264.mp4", "hevc.mp4")
# Four player processes, first codec ABBA. Each samples three seeks per HEVC open.
PLAN = (("player", 3), ("player-hevc-first", 3), ("dock", 6),
        ("web", 6), ("player-hevc-first", 3), ("player", 3))


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def check(ok, reason):
    if not ok:
        raise ValueError(reason)


def counters(ac=None):
    snap = bench.snapshot()
    check(ac is None or snap["ac"] == ac, "Power source changed during capture")
    check(snap["uma"].get("active") == 1, "Enable UMA to run the daily benchmarks")
    check("hot_cache_medium_mapped_hits" in snap["uma"], "This test requires medium texture telemetry")
    counts = {k: snap["uma"][k] for k in report.ERRORS}
    counts.update(bench.video_counters())
    return counts


def stamp():
    return dt.datetime.now().astimezone().isoformat(timespec="seconds")


def collect(folder, media, hz=None):
    host = bench.capture_host(hz)
    before = counters(host["ac"])
    subprocess.run(["make", "uma-experience"], cwd=ROOT, check=True)
    folder.mkdir(parents=True, exist_ok=False)
    raw = folder / "raw"
    raw.mkdir()
    tools = folder / "source"
    tools.mkdir()
    for path in (SOURCE, PAGE, Path(__file__), ROOT / "Tools/uma_bench.py", ROOT / "Tools/uma_report.py",
                 ROOT / "Tools/uma_probe_common.h", ROOT / "Makefile"):
        shutil.copy2(path, tools / path.name)
    binary = folder / PROBE.name
    shutil.copy2(PROBE, binary)
    files = folder / "media"
    files.mkdir()
    shutil.copy2(PAGE, files / PAGE.name)
    if media:
        for movie in MOVIES:
            shutil.copyfile(media / movie, files / movie)
    else:
        subprocess.run([str(binary), "media"], cwd=files, check=True, timeout=360)
    subprocess.run([str(binary), "verify"], cwd=files, check=True, timeout=60)
    check(counters(host["ac"]) == before, "Driver error counters changed before measurement")
    check(bench.capture_host(hz) == host, "Host changed before measurement")
    manifest = dict(schema=2, started=stamp(), host=host, before=before, complete=False, runs=[],
                    fingerprints={p.name: digest(p) for p in
                                  (binary, tools / SOURCE.name, files / PAGE.name, *(files / m for m in MOVIES))})
    bench.save(folder / "run.json", manifest)
    for index, (task, count) in enumerate(PLAN, start=1):
        check(not (folder / "STOP").exists(), "Stopped by request")
        name = f"{index:02d}-{task}"
        print(stamp(), name, count, "rounds", flush=True)
        data = raw / (name + ".jsonl")
        with data.open("x") as output, (raw / (name + ".log")).open("x") as log:
            subprocess.run([str(binary), task, str(count)], cwd=files, stdout=output, stderr=log,
                           check=True, timeout=150)
        check(counters(host["ac"]) == before, "Driver error counters changed in " + name)
        parse(task, count, [json.loads(line) for line in data.read_text().splitlines()],
              bench.interval_limit(host), report.has_video(before))
        manifest["runs"].append(name)
        bench.save(folder / "run.json", manifest)
    control = folder / "control"
    control.mkdir()
    stats = dict(host=host, before=counters(host["ac"]), started=stamp(), source=digest(SOURCE),
                 program=digest(binary), task="dock-control", rounds=6)
    check(stats["before"] == before and not (folder / "STOP").exists(), "Stopped before Dock control")
    shutil.copy2(SOURCE, control / SOURCE.name)
    print(stamp(), "Dock with matched idle controls", flush=True)
    with (control / "dock-control.jsonl").open("x") as output, (control / "dock-control.log").open("x") as log:
        subprocess.run([str(binary), "dock-control", "6"], cwd=control, stdout=output, stderr=log,
                       check=True, timeout=90)
    stats.update(finished=stamp(), after=counters(host["ac"]))
    bench.save(control / "run.json", stats)
    check(bench.capture_host(hz) == host, "Host changed during measurement")
    after = counters(host["ac"])
    check(after == before == stats["after"], "Driver error counters changed")
    manifest.update(complete=True, finished=stamp(), after=after)
    bench.save(folder / "run.json", manifest)


def expected(task, number):
    if task.startswith("player"):
        reverse = (number % 2 == 0) != (task == "player-hevc-first")
        for codec in (("hevc", "h264") if reverse else ("h264", "hevc")):
            yield "open-" + codec
            count = 3 if codec == "hevc" else 2
            for j in range(count):
                yield f"seek-{15 * ((number + j) % count)}-{codec}"
    elif task == "web":
        yield from (("scroll", "scroll-video") if number % 2 else ("scroll-video", "scroll"))
    elif task == "dock":
        yield from ("minimize", "restore")
    elif task == "dock-control":
        if number % 2:
            yield "idle-visible"
        yield from ("minimize", "idle-hidden", "restore")
        if not number % 2:
            yield "idle-visible"
    else:
        raise ValueError("Unknown task")


def parse(task, count, records, gap_ms=25, video=None):
    order = [(0, "idle")] + [(n, key) for n in range(1, count+1) for key in expected(task, n)]
    check([(row["round"], row["case"]) for row in records] == order, f"Incomplete or reordered {task} data")
    results = []
    for i, item in enumerate(records):
        c, m, key = item["counters"], item["metrics"], item["case"]
        check(item["thermal"] in (0, 1), "Thermal fault")
        report.check_faults(c, video)
        check(all(c[k] >= 0 for k in ("map_va_ns", "unmap_va_ns", "native_small_fallback_budget", "pool_requests")),
              "Driver counters decreased")
        check(0 <= c["hot_cache_medium_mapped_hits"] <= c["hot_cache_mapped_hits"], "Invalid hit counts")
        if i == 1 and key.startswith("open-"):
            key += "-first"
        if task == "dock-control" and key in ("minimize", "restore"):
            key += "-control"
        row = dict(case=key, trial=item["round"], thermal=item["thermal"], slots=item["slots_before"],
                   hits=c["hot_cache_medium_mapped_hits"], fallback=c["native_small_fallback_budget"],
                   pool=c["pool_requests"], map_ms=(c["map_va_ns"]+c["unmap_va_ns"])/1e6)
        if key.startswith("scroll"):
            gaps = m["gaps_ms"]
            check(m["distance"] == 3200 and len(gaps) >= 2 and all(math.isfinite(x) and x > 0 for x in gaps)
                  and sum(gaps) >= 1998, "Invalid WebKit trace")
            row.update(ms=report.pct(gaps, 95), gaps=len(gaps), long=sum(x > gap_ms for x in gaps), worst=max(gaps))
            if key == "scroll-video":
                check(m["video_seconds"] > 0, "Video did not play")
                if "video_total" in m:
                    check(0 <= m["video_dropped"] <= m["video_total"], "Video counters reset")
                    if m["video_total"]:
                        row.update(dropped=m["video_dropped"], total=m["video_total"])
        else:
            check(math.isfinite(m["ms"]) and m["ms"] > 0, "Invalid elapsed time")
            row.update(m)
            if key.startswith("seek-"):
                check(m["target"] % 120 == int(key.split("-")[1]) and math.isfinite(m["advance_ms"])
                      and m["advance_ms"] >= m["ms"],
                      "Seek did not advance")
        results.append(row)
    return results


def load(folder):
    manifest = json.loads((folder / "run.json").read_text())
    control = json.loads((folder / "control/run.json").read_text())
    check(manifest["complete"] and manifest["schema"] in (1, 2) and manifest["host"] == control["host"],
          "Incomplete session or changed driver")
    check(manifest["before"] == manifest["after"] == control["before"] == control["after"], "Unstable counters")
    gap = report.capture_limit(manifest)
    check(control["task"] == "dock-control" and control["rounds"] == 6, "Wrong Dock control")
    for path in [folder / "source" / SOURCE.name, folder / "media" / PAGE.name,
                 *(folder / "media" / name for name in MOVIES)]:
        check(digest(path) == manifest["fingerprints"][path.name], f"Input changed: {path.name}")
    if manifest["schema"] == 2:
        check(digest(folder / PROBE.name) == manifest["fingerprints"][PROBE.name] == control["program"],
              "Player executable changed")
    check(digest(folder / "control" / SOURCE.name) == control["source"], "Dock source changed")
    names = [f"{index:02d}-{task}" for index, (task, _) in enumerate(PLAN, 1)]
    check(manifest["runs"] == names, "Capture protocol mismatch")
    groups = [(name, task, count, folder / "raw" / (name+".jsonl")) for name, (task, count) in zip(names, PLAN)]
    groups.append(("control", "dock-control", 6, folder / "control/dock-control.jsonl"))
    trials = []
    for name, task, count, path in groups:
        items = parse(task, count, [json.loads(line) for line in path.read_text().splitlines()],
                      gap, report.has_video(manifest["before"]))
        trials.extend(dict(process=name, **row) for row in items)
    return manifest, trials


def summarize(trials):
    summary = {}
    for key in dict.fromkeys(row["case"] for row in trials):
        rows = [x for x in trials if x["case"] == key]
        times = [x["ms"] for x in rows]
        s = dict(case=key, n=len(rows), median_ms=median(times), min_ms=min(times), max_ms=max(times),
                 hit_trials=sum(x["hits"] > 0 for x in rows), map_ms=median(x["map_ms"] for x in rows))
        for metric in ("hits", "fallback", "pool", "gaps", "long", "dropped", "total"):
            if all(metric in row for row in rows):
                s[metric] = sum(row[metric] for row in rows)
        if "worst" in rows[0]:
            s["worst"] = max(x["worst"] for x in rows)
        if "advance_ms" in rows[0]:
            s["advance_ms"] = median(x["advance_ms"] for x in rows)
        summary[key] = s
    return summary


def build_report(folder):
    manifest, trials = load(folder)
    s = summarize(trials)
    report.csv_write(folder / "trials.csv", trials)
    report.csv_write(folder / "summary.csv", list(s.values()))
    host = manifest["host"]
    gap = bench.interval_limit(host)
    profile = " ".join(host["args"])
    lead = [row for row in trials if row["case"].startswith(("open-", "seek-"))]
    hits = sum(row["hits"] for row in lead)
    dock = s["minimize"]["hit_trials"] + s["minimize-control"]["hit_trials"]
    long = s["scroll"]["long"] + s["scroll-video"]["long"]
    gaps = s["scroll"]["gaps"] + s["scroll-video"]["gaps"]
    html = ['<!doctype html><html lang="zh-CN"><head><meta charset="utf-8">',
            '<meta name="viewport" content="width=device-width,initial-scale=1"><title>TurboAPU · 日常操作实测</title>',
            '<style>' + report.STYLE + '.stats strong{color:#076458}.stats div{min-width:190px}'
            '.meter{display:inline-block;width:90px;height:9px;margin-left:8px;background:#eef3f4;text-align:left}'
            '.meter i{display:block;height:9px;background:#137867}header small{letter-spacing:.06em}</style>',
            '</head><body><main><header><small>TURBOAPU　/　' + escape(manifest["started"][:10]) + '</small>',
            '<h1>视频、窗口与网页滚动</h1>',
            f'<p>{escape(host["cpu"])} · macOS {escape(host["os"])} · {escape(bench.screen_label(host))}</p>',
            f'<p>{escape(profile)}　驱动 <code>{escape(host["turbo"]["uuid"])}</code></p></header>',
            '<div class="nav"><a href="summary.csv">汇总 CSV</a><a href="trials.csv">每次操作 CSV</a>'
            '<a href="run.json">运行环境</a></div>',
            f'<div class="stats"><div>视频操作时的中等纹理命中<br><strong>{hits} 次</strong> / {len(lead)} 次操作</div>'
            f'<div>观察到命中的最小化操作<br><strong>{dock} / 12 次</strong></div>'
            f'<div>网页回调间隔超过 {gap:g} ms<br><strong>{long} / {gaps:,}</strong></div></div>',
            f'<div class="note">中等纹理 · {bench.cache_label(host, sum(r["hits"] for r in trials))}。命中是全系统计数增量，后台任务也能影响它。'
            '命中次数无法说明加速幅度。所有时间均为毫秒。</div>']

    def meter(t):
        return f'{t:.1f}<span class="meter"><i style="width:{min(100, t/4):.1f}%"></i></span>'

    def times(key, label, seek=False):
        x = s[key]
        mid = [f"{x['advance_ms']:.1f}"] if seek else []
        return [label, x["n"], meter(x["median_ms"]), f"{x['min_ms']:.1f} – {x['max_ms']:.1f}", *mid,
                x["hits"], f"{x['map_ms']:.2f}"]

    html.extend(['<h2>打开本地视频</h2><p>四个独立进程交替先打开 H.264 或 HEVC。'
                 '播放器窗口已创建，从请求打开文件计到 AVPlayerView 报告首帧就绪。'
                 '首开指该进程第一次打开视频，文件可能已有系统缓存。不包含启动应用或网络等待。映射列为操作期间系统映射与解除的累计耗时中位数。</p>',
                 report.table('场景|次数|首帧中位数|范围|中等命中|映射 ms',
                              [times('open-'+codec+suffix, name+' · '+label)
                               for suffix, label in [('-first','首开'),('','后续')]
                               for codec, name in [('h264','1080p H.264'),('hevc','4K HEVC')]]),
                 '<h2>精确向前定位</h2><p>循环使用连续时间戳的 8 秒无声 MP4，两个格式均为 60 fps。'
                 '先核对文件中的同步帧，再用零容差定位。完成列计到回调，后移列计到播放时间超过目标 50 毫秒。'
                 '零容差适合精确跳转，实际播放器拖动时的容差和预取策略可能不同。</p>',
                 report.table('目标距同步帧|次数|完成中位数|范围|后移中位数|中等命中|映射 ms',
                              [times(f'seek-{distance}-{codec}', name + (' · 同步帧' if not distance else f' · +{distance} 帧'), True)
                               for codec, name, offsets in [('h264','1080p H.264',[0,15]),('hevc','4K HEVC',[0,15,30])]
                               for distance in offsets])])
    rows = []
    for k, name in [('minimize','最小化'),('restore','恢复'),('minimize-control','复测最小化'),
                    ('idle-visible','窗口可见，静置'),('restore-control','复测恢复'),('idle-hidden','窗口隐藏，静置')]:
        x = s[k]
        rows.append([name, f"{x['median_ms']:.1f}", f"{x['hit_trials']} / {x['n']}", x['hits'], x['fallback'], x['pool']])
    html.extend(['<h2>Dock 最小化与恢复</h2><p>由系统执行真实窗口操作。测量从发出请求到 AppKit 完成通知，'
                 '包含系统设定的动画时长，无法单独反映动画中的掉帧。复测同时记录可见和隐藏状态下接近等长的静置区间。</p>',
                 report.table('动作|中位数|有命中的次数|中等命中|原生预算回退|池请求', rows)])
    rows = []
    for k, name in [('scroll','视频暂停'),('scroll-video','1080p 播放中')]:
        x = s[k]
        dropped = f"{x['dropped']} / {x['total']}" if 'dropped' in x else '—'
        rows.append([name, x['gaps'], f"{x['median_ms']:.1f}", f"{x['worst']:.1f}", x['long'], dropped, x['hits']])
    html.extend([report.playback_note(host), '<h2>WebKit 页面滚动</h2><p>本地网页以脚本滚动 3,200 CSS 像素，两种条件各六轮。'
                 '统计逐轮 requestAnimationFrame 间隔 P95 的中位数和全程最大值。视频丢弃取自 WebKit 的播放质量计数差。</p>',
                 report.table(f'场景|间隔数|P95|最大值|超过 {gap:g} ms|视频丢弃 / 总计|中等命中', rows),
                 '<h2>边界与稳定性</h2><p>测试使用独立 AppKit、AVKit 和 WebKit 窗口，不操作个人应用。'
                 '脚本滚动无法测量指尖到画面的延迟。首帧就绪、定位回调和网页回调均不能证明屏幕实际呈现。'
                 '未测 Mission Control、切换桌面、真实网络视频、HDR 或其他播放器。</p>',
                 f'<p>采样时最高温控等级 {max(row["thermal"] for row in trials)}，{report.telemetry_note(manifest["before"])}</p>',
                 '</main></body></html>'])
    (folder / "report.html").write_text("".join(html), encoding="utf-8")
    print("Report", folder / "report.html")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument("--out", type=Path, help="New capture directory")
    action.add_argument("--report", type=Path, help="Rebuild the report offline")
    parser.add_argument("--media", type=Path, help="Use h264.mp4 and hevc.mp4 from a previous capture")
    parser.add_argument("--hz", type=float, help="Main display Hz if missing from the mode")
    args = parser.parse_args()
    if args.report and (args.media or args.hz is not None):
        parser.error("Capture options require --out")
    if args.out:
        collect(args.out.resolve(), args.media, args.hz)
    build_report((args.out or args.report).resolve())


if __name__ == "__main__":
    main()
