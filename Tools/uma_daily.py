#!/usr/bin/env python3
# Copyright (c) 2026 weachy.
# SPDX-License-Identifier: BSD-3-Clause
"""Capture and offline comparison of matched AVKit, WebKit, Dock and unobserved window trials."""
from html import escape
from pathlib import Path
import argparse
import json

import uma_bench as bench
import uma_experience as experience
from uma_experience import check, digest
import uma_present as present
import uma_report as report

# Replay the six original groups and the two control blocks. No pixel observation.
GROUPS = [(f"{i:02d}-{mode}", mode, n) for i, (mode, n) in enumerate(experience.PLAN, 1)]
GROUPS += [("control-a", "control", 2), ("control-b", "control", 2)]
RECHECK = [group for group in GROUPS if group[1] not in ("dock", "web")]
LABELS = {
    "open-h264-first": "1080p H.264 · 进程首开", "open-hevc-first": "4K HEVC · 进程首开",
    "open-h264": "1080p H.264 · 后续打开", "open-hevc": "4K HEVC · 后续打开",
    "seek-0-h264": "1080p · 同步帧", "seek-15-h264": "1080p · 偏移 15 帧",
    "seek-0-hevc": "4K · 同步帧", "seek-15-hevc": "4K · 偏移 15 帧", "seek-30-hevc": "4K · 偏移 30 帧",
    "scroll": "网页滚动", "scroll-video": "边看视频边滚动", "minimize": "Dock 最小化", "restore": "Dock 恢复",
}


def validate_run(run, plan):
    check(run["complete"] and run["runs"] == [g[0] for g in plan], "Incomplete capture")
    if run.get("schema", 1) == 1:
        check(all(run["before"].get(k) == run["after"].get(k) == 0 for k in report.ERRORS + report.VCN),
              "Driver errors in archived capture")
        return
    check(run["schema"] == 2, "Unsupported protocol")
    report.capture_limit(run)
    check(run["before"] == run["after"], "Driver errors in capture")


def validate_pair(a, b):
    validate_run(a, GROUPS)
    validate_run(b, GROUPS)
    check(a.get("schema", 1) == b.get("schema", 1), "Different protocols")
    keys = ("os", "build", "cpu", "ram", "lilu", "displays", "args", "smu", "mapped_cache")
    if a.get("schema", 1) == 1:
        # Preserve the stricter original clock-guard experiment for archived pairs.
        check(b["guard"] == 1 and b["vcn_ready"] == 1, "Unverified session")
        check(a["host"]["turbo"]["uuid"] != b["host"]["turbo"]["uuid"], "Same driver")
    else:
        keys += ("ac", "refresh_hz")
        check(report.has_video(a["before"]) == report.has_video(b["before"]), "VCN coverage changed")
    check(a["inputs"] == b["inputs"] and a["inputs"], "Media or executable changed")
    for key in keys:
        check(a["host"][key] == b["host"][key], "Different host setting: " + key)


def trial_path(folder, meta, name):
    if meta.get("schema", 1) == 1:
        return folder / (name + ".jsonl")
    if name.startswith("control-"):
        block = {"control-a": "01-control", "control-b": "02-control"}[name]
        return folder / "motion/raw" / (block + ".jsonl")
    return folder / "experience/raw" / (name + ".jsonl")


def read_trials(folder, meta, plan=GROUPS):
    normal, window = [], []
    gap = bench.interval_limit(meta["host"])
    video = report.has_video(meta["before"])
    for name, mode, count in plan:
        path = trial_path(folder, meta, name)
        check(digest(path) == meta["hashes"][name], "Modified data: " + name)
        items = [json.loads(line) for line in path.read_text().splitlines()]
        if mode == "control":
            window.extend(dict(block=name, **x) for x in present.parse(mode, count, items, gap, video))
        else:
            normal.extend(dict(block=name, **x) for x in experience.parse(mode, count, items, gap, video))
    return normal, window


def capture(folder, media=None, hz=None):
    folder.mkdir(parents=True, exist_ok=False)
    app, motion = folder / "experience", folder / "motion"
    bench.save(folder / "run.json", dict(schema=2, complete=False))
    experience.collect(app, media, hz)
    experience.build_report(app)
    check(not (folder / "STOP").exists(), "Stopped before window measurement")
    present.collect(motion, app / "media", overview=False, control_only=True, hz=hz)
    present.build_report(motion)
    a, b = (json.loads((p / "run.json").read_text()) for p in (app, motion))
    check(a["host"] == b["host"] and a["after"] == b["before"], "Conditions changed between probes")
    check(a["fingerprints"]["hevc.mp4"] == b["inputs"]["hevc.mp4"], "Different HEVC clips")
    inputs = {**a["fingerprints"], **b["inputs"], present.BIN.name: b["program"]}
    meta = dict(schema=2, complete=True, host=a["host"], before=a["before"], after=b["after"],
                started=a["started"], finished=b["finished"], inputs=inputs, runs=[g[0] for g in GROUPS])
    meta["hashes"] = {name: digest(trial_path(folder, meta, name)) for name in meta["runs"]}
    validate_run(meta, GROUPS)
    read_trials(folder, meta)
    bench.save(folder / "run.json", meta)
    print("Daily capture complete", folder)


def compare(groups, gap_ms=25):
    current, reference = groups["candidate"], groups["baseline"]
    a, b = [experience.summarize(normal) for normal, _ in (reference, current)]
    rows = []

    def add(case, metric, before, after, n, unit="ms"):
        rows.append(dict(case=case, metric=metric, trials=n, baseline=before, candidate=after,
                         difference=after-before, unit=unit))

    for k, label in LABELS.items():
        x, y = a[k], b[k]
        n = x["n"]
        check(n == y["n"], "Sample count changed")
        if k.startswith("scroll"):
            add(label, "逐轮间隔 P95 中位数", x["median_ms"], y["median_ms"], n)
            add(label, "最长回调间隔", x["worst"], y["worst"], n)
            add(label, f"回调间隔超过 {gap_ms:g} ms", 100*x["long"]/x["gaps"], 100*y["long"]/y["gaps"], n, "%")
            if x.get("total") and y.get("total"):
                add(label, "WebKit 视频丢弃", 100*x["dropped"]/x["total"], 100*y["dropped"]/y["total"], n, "%")
        else:
            metric = "首帧就绪" if k.startswith("open") else "定位完成" if k.startswith("seek") else "系统动画通知"
            add(label, metric, x["median_ms"], y["median_ms"], n)
            if k.startswith("seek"):
                add(label, "播放时钟超过目标 50 ms", x["advance_ms"], y["advance_ms"], n)

    def controls(group):
        return {(x["case"], x["play"]): x for x in present.summarize(group[1])}

    c, d = controls(reference), controls(current)
    for key, x in c.items():
        y = d[key]
        name, playing = key
        label = present.NAMES[name]+(" · 播放 4K" if playing else " · 暂停")
        check(x["n"] == y["n"] and x["mode"] == y["mode"] == "control", "Observer or window protocol changed")
        add(label, "主线程调用 P95 中位数", x["cost_p95"], y["cost_p95"], x["n"])
        add(label, f"请求间隔超过 {gap_ms:g} ms", 100*x["late"]/x["requests"], 100*y["late"]/y["requests"], x["n"], "%")
    return rows


def build(folder):
    meta = {key: json.loads((folder/key/"run.json").read_text()) for key in ("baseline", "candidate")}
    validate_pair(meta["baseline"], meta["candidate"])
    groups = {k: read_trials(folder/k, m) for k, m in meta.items()}
    h = meta["candidate"]["host"]
    gap = bench.interval_limit(h)
    rows = compare(groups, gap)
    trials = [dict(version=key, **item) for key, pair in groups.items() for part in pair for item in part]
    report.csv_write(folder/"trials.csv", trials)
    report.csv_write(folder/"comparison.csv", rows)
    data = []
    for key, (normal, windows) in groups.items():
        long = sum(x["late"] for x in windows if "late" in x)
        gaps = sum(x["requests"] for x in windows if "requests" in x)
        web = experience.summarize(normal)
        overall = [web[k] for k in ("scroll", "scroll-video")]
        video = web["scroll-video"]
        dropped = f'{video["dropped"]} / {video["total"]}' if video.get("total") else "无有效计数"
        data.append(["基线" if key=="baseline" else "对照",f"{long} / {gaps}",
                     f'{sum(x["long"] for x in overall)} / {sum(x["gaps"] for x in overall)}',dropped,
                     max(item["thermal"] for item in normal)])
    def cells(row):
        unit = row["unit"]
        diff = "百分点" if unit=="%" else "ms"
        return [row["case"],row["metric"],row["trials"],f'{row["baseline"]:.2f} {unit}',
                f'{row["candidate"]:.2f} {unit}',f'{row["difference"]:+.2f} {diff}']
    same = meta["baseline"]["host"]["turbo"]["uuid"] == h["turbo"]["uuid"]
    title = "TurboAPU · 日常体验" + ("同版复测" if same else "跨版对照")
    exact = escape(" · ".join((h["build"], " ".join(h["args"]), h["turbo"]["uuid"])))
    page = ['<!doctype html><html lang="zh-CN"><meta charset="utf-8"><meta name="viewport" content="width=device-width">',
            f"<title>{title}</title><style>{report.STYLE}</style><main><header><small>{escape(bench.screen_label(h))}</small>",
            f"<h1>{title}</h1><p>{exact}</p></header>",
            f'<p class="note">已核对显示、供电、素材与测试程序。{report.telemetry_note(meta["candidate"]["before"])}'
            '同版复测用于估计波动。不同版本的差异也可能来自后台负载和缓存状态。</p>',
            f'<h2>超过 {gap:g} ms 的间隔与视频丢弃</h2>',
            report.playback_note(h),
            report.table("版本|窗口请求|网页回调|WebKit 丢弃 / 总帧数|播放器与网页最高温控等级",data),
            '<p>只测应用发出请求的间隔和 WebKit 的回调。没有屏幕采样，无法推断实际显示器掉帧。</p>',
            '<h2>同一操作的前后对照</h2><p>差值为对照减基线。正值表示耗时更长或占比更高。'
            '耗时按轮次取中位数，首开样本少，最长间隔与比率按各场景全程统计。</p>',
            report.table("场景|指标|每版轮数|基线|对照|差值",[cells(row) for row in rows]),
            '<p>首开从已创建窗口内打开本地文件计到 AVKit 首帧就绪。定位采用零容差。'
            'Dock 通知包含系统设定的动画时长。窗口移动与缩放由显示回调驱动。'
            '长间隔阈值为主屏目标刷新间隔的 1.5 倍，系统或应用限帧也会影响统计。</p>',
            '<p>原始驱动 UUID 为 '+escape(meta["baseline"]["host"]["turbo"]["uuid"])+'。</p></main></html>']
    (folder/"report.html").write_text("".join(page), encoding="utf-8")
    return data


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    parser.add_argument("--capture", action="store_true", help="Record a new baseline or candidate without screen capture")
    parser.add_argument("--media", type=Path, help="Reuse the baseline experience/media folder")
    parser.add_argument("--hz", type=float, help="Main display Hz if missing from the mode")
    args = parser.parse_args()
    if args.capture:
        capture(args.folder.resolve(), args.media, args.hz)
    elif args.media or args.hz is not None:
        parser.error("--media and --hz require --capture")
    else:
        build(args.folder)
        print("Report", args.folder / "report.html")
