#!/usr/bin/env python3
# Copyright (c) 2026 weachy.
# SPDX-License-Identifier: BSD-3-Clause
"""Rebuild offline 4K test reports from raw frame CSVs and counter snapshots."""

import argparse
import csv
from html import escape
import json
import math
from pathlib import Path
import re
from statistics import median

from uma_bench import CASES, ERRORS, VCN, cache_label, has_video, interval_limit, order, screen_label, validate

PROFILES = {"auto": "当前环境", "repeat": "对照环境",
            "A": "0.7.4 默认", "B": "0.7.5 平衡", "C": "0.7.5 高性能"}
NAMES = {"h264-overlay": "单层动画", "h264-stack": "六层动画", "hevc-mixed": "HEVC + 六层动画"}
for codec, name in [("h264", "H.264"), ("hevc", "HEVC")]:
    for mode, label in [("churn", "逐帧新建"), ("reuse", "固定复用"), ("serial", "串行"), ("pipeline", "提前解码")]:
        NAMES[f"{codec}-{mode}"] = f"{name} · {label}"
OFFSCREEN = [case for case in NAMES if case.endswith(("-churn", "-reuse"))]
DISPLAY = [case for case in NAMES if case not in OFFSCREEN]
SUM = ("n", "over", "target_gaps", "valid_present") + ERRORS + VCN


def pct(values, p):
    """Nearest rank, including the slowest sample for p100."""
    return sorted(values)[math.ceil(len(values) * p / 100) - 1]


def csv_write(path, rows):
    fields = list(dict.fromkeys(k for row in rows for k in row))
    with path.open("w", newline="", encoding="utf-8-sig") as f:
        writer = csv.DictWriter(f, fieldnames=fields)
        writer.writeheader()
        for row in rows:
            writer.writerow({k: round(v, 8) if isinstance(v, float) else v for k, v in row.items()})


def check_faults(counts, video=None):
    present = has_video(counts)
    if video is not None and present != video:
        raise ValueError("VCN telemetry changed during capture")
    for k in ERRORS + (VCN if present else ()):
        if counts.get(k) != 0:
            raise ValueError(f"Missing or nonzero counter: {k}")


def capture_limit(meta):
    host = meta["host"]
    for key in ("before", "after"):
        counts = meta[key]
        if any(k not in counts for k in ERRORS) or any(not isinstance(v, int) or v < 0 for v in counts.values()):
            raise ValueError("Missing or invalid counter snapshot")
    if meta["schema"] == 2:
        if "refresh_hz" not in host or not isinstance(host.get("ac"), bool):
            raise ValueError("Missing display or power metadata")
    elif not has_video(meta["before"]):
        raise ValueError("Missing legacy VCN counters")
    return interval_limit(host)


def telemetry_note(counts):
    return "所测 UMA 和 VCN 异常计数无新增。" if has_video(counts) else "所测 UMA 异常计数无新增。VCN 计数不可用。"


def playback_note(host):
    if host.get("refresh_hz", 60) < 59.9:
        return ('<p class="note">当前桌面回调上限或模式低于素材的 60 fps。'
                '请分别查看 WebKit 丢弃计数与独立硬解结果，避免跨刷新率比较。</p>')
    return ""


def sample(folder, profile, key, frames, hz=60):
    number, case = key.split("-", 1)
    meta = dict(profile=profile, case=case, block=int(number))
    text = (folder / f"{key}.log").read_text(encoding="utf-8")
    codec, mode = case.split("-")
    label = "H.264" if codec == "h264" else "HEVC"
    if f"{label} 3840x2160 hardware decode confirmed\n" not in text or f"mode {mode}\n" not in text:
        raise ValueError(f"Wrong test or no hardware confirmation: {key}")
    counts = {k: int(n) for k, n in re.findall(r"^(?:UMA|VCN) delta +([a-z_0-9]+) +(\d+)$", text, re.M)}
    required = set(ERRORS) | {"map_va_ns", "unmap_va_ns", "pool_large_requests", "hot_cache_hits",
                              "pte_map_entries", "native_small_fallback_budget", "mapping_tracked_total"}
    if profile in ("auto", "repeat"):
        rates = re.findall(r"^target_hz ([0-9.]+)$", text, re.M)
        if len(rates) != 1 or not math.isclose(float(rates[0]), hz):
            raise ValueError(f"Target refresh mismatch: {key}")
        check_faults(counts)
    elif profile != "A":
        required.update((*VCN, "hot_cache_mapped_hits", "mapping_inline"))
    if required - counts.keys():
        raise ValueError(f"Missing counters in {key}: {required - counts.keys()}")
    with (folder / f"{key}.csv").open(newline="") as f:
        rows = list(csv.DictReader(f))
    if [int(x["frame"]) for x in rows] != list(range(120)):
        raise ValueError(f"Incomplete frame sequence: {key}")
    series = {}
    for row in rows:
        frames.append({**meta, **row})
        for k, v in row.items():
            if k == "frame" or v == "":
                continue
            value = float(v)
            if not math.isfinite(value) or (k == "gpu_ms" and value <= 0):
                raise ValueError(f"Bad {k}: {key}")
            series.setdefault(k, []).append(value)
    off = case in OFFSCREEN
    fixed = case.endswith(("-overlay", "-stack"))
    expected = {"gpu_ms": 120, "acquire_ms": 120, "decode_ms": 0 if fixed else 120,
                "total_ms": 120 if off else 0, "gpu_minus_target_ms": 0 if off else 120,
                "target_gap_ms": 0 if off else 119, "lead_ms": 0 if off or fixed else 120}
    if any(len(series.get(k, [])) != n for k, n in expected.items()):
        raise ValueError(f"Invalid metrics: {key}")
    if not off and min(series["target_gap_ms"]) <= 0:
        raise ValueError(f"Unordered display targets: {key}")
    thermal = list(map(int, re.findall(r"^thermal (?:before|after) (\d+)$", text, re.M)))
    if len(thermal) != 2 or max(thermal) >= 2:
        raise ValueError(f"Thermal state missing or too high: {key}")
    result = dict(**meta, n=len(rows), thermal=max(thermal), **counts)
    result["map_unmap_ms"] = (counts["map_va_ns"] + counts["unmap_va_ns"]) / 1e6
    if off:
        result["over"] = sum(t > 1000 / hz for t in series["total_ms"])
    else:
        result.update(over=sum(t > 0 for t in series["gpu_minus_target_ms"]),
                      target_gaps=sum(t > 1500 / hz for t in series["target_gap_ms"]),
                      valid_present=len(series.get("present_ms", [])))
    for k in expected:
        if series.get(k):
            for p in (50, 95, 99, 100):
                result[f"{k}_p{p}"] = pct(series[k], p)
    return result


def aggregate(rows):
    first = rows[0]
    main = "total_ms_p95" if first["case"] in OFFSCREEN else "gpu_ms_p95"
    values = [r[main] for r in rows]
    result = dict(profile=first["profile"], case=first["case"], rounds=len(rows),
                  primary=main, low_ms=min(values), high_ms=max(values))
    for k in first:
        if k in ("profile", "case", "block"):
            continue
        fn = sum if k in SUM else max if k == "thermal" or k.endswith("_p100") else median
        result[k] = fn(r[k] for r in rows)
    result["over_pct"] = result["over"] / result["n"] * 100
    return result


def compatible(a, b):
    if a["rounds"] != b["rounds"]:
        raise ValueError("Different number of blocks")
    x, y = a["host"], b["host"]
    for k in ("build", "cpu", "ram", "displays", "lilu", "probe_sha256"):
        if x[k] != y[k]:
            raise ValueError(f"Protocol mismatch: {k}")
    if "auto" in (a["profile"], b["profile"]):
        for k in ("refresh_hz", "ac", "smu", "args", "mapped_cache"):
            if x[k] != y[k]:
                raise ValueError(f"Protocol mismatch: {k}")
        return
    if {a["profile"], b["profile"]} == {"B", "C"}:
        if x["turbo"] != y["turbo"] or x["mapped_cache"] != y["mapped_cache"]:
            raise ValueError("B and C must use the same driver and mapping support")
        if any(x["smu"].get(k) != y["smu"].get(k) for k in ("min", "max")):
            raise ValueError("Firmware clock bounds differ")
        if x["smu"]["targetMin"] == y["smu"]["targetMin"]:
            raise ValueError("Firmware clamped both profiles to the same clock floor")
    args = lambda host: sorted(v for v in host["args"] if "taperf" not in v)
    if args(x) != args(y):
        raise ValueError("Other TurboAPU flags differ")


def delta(old, new):
    metric = old["primary"]
    return dict(pair=old["profile"] + "→" + new["profile"], case=old["case"], metric=metric,
                old_ms=old[metric], new_ms=new[metric], change_pct=(new[metric] / old[metric] - 1) * 100,
                over_delta_pp=new["over_pct"] - old["over_pct"],
                large_requests_delta=new["pool_large_requests"] - old["pool_large_requests"],
                map_unmap_delta_ms=new["map_unmap_ms"] - old["map_unmap_ms"])


def load_results(paths):
    runs, blocks, frames = {}, [], []
    for path in paths:
        m = json.loads((path / "run.json").read_text(encoding="utf-8"))
        p = m["profile"]
        adaptive = p == "auto"
        if (not m["complete"] or m["schema"] != (2 if adaptive else 1)
                or m["rounds"] not in range(1, 11) or (runs and adaptive != ("auto" in runs))):
            raise ValueError(f"Incomplete or incompatible run: {path}")
        host = m["host"]
        if adaptive and ("refresh_hz" not in host or not isinstance(host.get("ac"), bool)):
            raise ValueError(f"Missing display or power metadata: {path}")
        for snap in ("before", "after"):
            validate(p, host, m[snap])
        if adaptive and runs:
            p = "repeat"
        if p in runs:
            raise ValueError(f"Duplicate profile: {path}")
        expected = [f"{i+1:02d}-{c}" for i in range(m["rounds"]) for c in order(i)]
        if [item["key"] for item in m["runs"]] != expected:
            raise ValueError(f"Test order mismatch: {path}")
        runs[p] = m
        trials = [sample(path / "raw", p, key, frames, host.get("refresh_hz", 60)) for key in expected]
        capabilities = ("hot_cache_mapped_hits", "hot_cache_medium_mapped_hits", "mapping_inline")
        if len({(has_video(t), *(k in t for k in capabilities)) for t in trials}) != 1:
            raise ValueError("Inconsistent telemetry within a run")
        if adaptive:
            before, after = m["before"], m["after"]
            if any(k not in before["uma"] or before["uma"][k] != after["uma"].get(k) for k in ERRORS):
                raise ValueError("UMA error counters changed")
            if "vcn" in before or "vcn" in after:
                if (before.get("vcn") != after.get("vcn")
                        or has_video(before["vcn"]) != has_video(trials[0])):
                    raise ValueError("VCN counters changed")
        blocks.extend(trials)
    if set(runs) == {"A", "C"}:
        raise ValueError("Add B to isolate driver and clock changes")
    summary = {(p, case): aggregate([r for r in blocks if r["profile"] == p and r["case"] == case])
               for p in sorted(runs) for case in CASES}
    changes = []
    for a, b in (("A", "B"), ("B", "C"), ("auto", "repeat")):
        if a in runs and b in runs:
            if a == "auto" and has_video(summary[a, CASES[0]]) != has_video(summary[b, CASES[0]]):
                raise ValueError("VCN coverage changed")
            compatible(runs[a], runs[b])
            changes.extend(delta(summary[a, c], summary[b, c]) for c in CASES)
    return runs, blocks, frames, summary, changes


STYLE = """
*{box-sizing:border-box}body{margin:0;background:#f5f6f8;color:#192b39;font:15px/1.65 system-ui,'PingFang SC',sans-serif;font-variant-numeric:tabular-nums}
main{max-width:1200px;margin:auto;padding:30px 4% 60px}header{background:#0c2b39;padding:34px 4%;color:white;border-radius:16px}
h1{font-size:clamp(26px,4vw,40px);letter-spacing:-.02em;line-height:1.2;margin:10px 0}header p{color:#d3e5eb;margin:6px 0}
small,.muted{color:#536b78}header small{color:#81e1d1;letter-spacing:.12em;font-weight:700}h2{margin:34px 0 4px;font-size:23px}
a{color:#076458;text-underline-offset:4px}.nav{display:flex;flex-wrap:wrap;gap:22px;padding:16px 2px}
.stats{display:grid;grid-template-columns:repeat(auto-fit,minmax(170px,1fr));gap:10px;padding:8px 0}
.stats div{background:white;border-radius:12px;border:1px solid #dfe6e9;padding:15px 18px}
.stats strong{font-size:27px;display:block}p{margin:6px 0 16px}code{font-size:13px;overflow-wrap:anywhere}
.table{background:white;border:1px solid #dfe6e9;border-radius:12px;overflow-x:auto;margin:12px 0}
table{border-collapse:collapse;width:100%;text-align:right;white-space:nowrap;font-size:14px}
th,td{padding:11px 13px;border-bottom:1px solid #edf1f2}th{font-weight:600;color:#475d6c;background:#edf2f3}
td:first-child,th:first-child{text-align:left;font-weight:600}tr:last-child td{border:0}tr:hover td{background:#f3fafa}
tr.sep{border-top:2px solid #b3c9ce}.bar{display:inline-block;height:11px;border-radius:3px;width:128px;margin-left:12px;vertical-align:middle;
background:linear-gradient(90deg,transparent 55.2%,#334a5b 55.2%,#334a5b 56%,transparent 56%),linear-gradient(90deg,var(--color) var(--x),#edf1f5 var(--x))}
.note{padding:16px 20px;border-left:4px solid #188473;background:#e5f3f0;margin:15px 0}
.bad{color:#a33b10}.good{color:#086d5a}details{margin:8px 0;background:#fff;padding:12px 16px;border:1px solid #dfe6e9;border-radius:10px}
summary{cursor:pointer;font-weight:600}details p{margin:10px 0}details .table{margin:10px 0}
@media print{body{background:white}main{max-width:none;padding:0}header{color:black;background:white;padding:0}header p,header small{color:black}
.nav{display:none}.table{overflow:visible;break-inside:avoid}th,td{font-size:10px;padding:4px}.bar{width:80px}h2{break-after:avoid}}
"""


def table(headers, rows):
    head = "".join(f"<th>{h}</th>" for h in headers.split("|"))
    body = "".join("<tr>" + "".join(f"<td>{value}</td>" for value in row) + "</tr>" for row in rows)
    return f'<div class="table"><table><thead><tr>{head}</tr></thead><tbody>{body}</tbody></table></div>'


def timing(value, budget):
    color = "#189b87" if value <= budget else "#d8793f"
    return f'{value:.2f}<span class="bar" style="--x:{min(value/(1.8*budget)*100,100):.1f}%;--color:{color}"></span>'


def num(row, key):
    return f"{row[key]:.2f}" if key in row else "—"


def count(r):
    return f'<b class="{"bad" if r["over"] else "good"}">{r["over"]} / {r["n"]}</b>'


def clock_comparison(runs, summary, blocks):
    """Only the B/C contrast holds the driver build and mapping support fixed."""
    if not {"B", "C"} <= runs.keys():
        return ""
    n = runs["C"]["rounds"]
    floors = [runs[p]["host"]["smu"]["targetMin"] for p in ("B", "C")]
    trials = {(r["profile"], r["case"], r["block"]): r for r in blocks}
    rows, candidates, regressions = [], [], []
    for case in DISPLAY + OFFSCREEN:
        b, c = (summary[p, case] for p in ("B", "C"))
        metric = b["primary"]
        tail = metric.replace("_p95", "_p99")
        change = 100 * (c[metric] / b[metric] - 1)
        wins = sum(trials["C", case, i][metric] < trials["B", case, i][metric] for i in range(1, n + 1))
        if (c["over"] > b["over"] or c.get("target_gaps", 0) > b.get("target_gaps", 0)
                or c[tail] > 1.05 * b[tail]):
            regressions.append(NAMES[case])
        elif n >= 5 and change <= -5 and wins * 5 >= n * 4:
            candidates.append(NAMES[case])
        rows.append([NAMES[case], f'{b[metric]:.2f} → {c[metric]:.2f}', f'{change:+.1f}%',
                     f'{wins} / {n}', f'{b[tail]:.2f} → {c[tail]:.2f}', f'{b["over"]} → {c["over"]}'])
    events = sum(summary["C", case][k] for case in CASES for k in ERRORS + VCN)
    note = "、".join(candidates) + "通过了耗时初筛。" if candidates else "暂无场景通过耗时初筛。"
    watch = "、".join(regressions) + "需要复核长帧或超时。" if regressions else "未触发长帧或超时复核条件。"
    if events:
        advice = "高性能档记录到 UMA 异常或视频引擎恢复事件，请先检查计数和日志。"
    elif candidates:
        advice = "建议换序复测平衡档，确认收益可重复，再决定是否常用高性能档。"
    else:
        advice = "本次数据尚不足以推荐常用高性能档，建议保留平衡档。"
    return (f'<h2>平衡档与高性能档</h2><p>同版驱动，请求最低频率 {floors[0]} → {floors[1]} MHz。'
            '此处没有测量实际持续频率和功耗。</p>'
            f'<div class="note"><b>{advice}</b><br>{note}<br>{watch}</div>'
            + table("场景|P95 ms · B → C|变化|C 更快轮次|P99 ms · B → C|超时帧 · B → C", rows)
            + '<p class="muted">显示场景比较 GPU 耗时及晚于目标的帧数，离屏场景比较单帧总耗时及超过 16.67 ms 的帧数。'
              '初筛要求至少 5 轮，P95 降低至少 5%，至少 80% 的同序轮次耗时下降。'
              '若 P99 增加超过 5%、超时帧数或目标间隔异常增加，则列为待复核。小幅波动需复测，不能据此推算屏幕掉帧率。</p>')


def render(runs, summary, blocks, changes):
    profiles = sorted(runs)
    device = runs[profiles[0]]["host"]
    gap = interval_limit(device)
    budget = gap / 1.5
    rows = list(summary.values())
    screen_frames = sum(r["n"] for r in rows if r["case"] in DISPLAY)
    stamps = sum(r.get("valid_present", 0) for r in rows)
    title = "4K 动画与视频性能" + ("对比" if changes else "基线")
    out = ['<!doctype html><html lang="zh-CN"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">',
           f"<title>TurboAPU · {title}</title><style>{STYLE}</style><main>",
           f'<header><small>TURBOAPU &nbsp; / &nbsp; UMA &nbsp; / &nbsp; 4K 素材</small><h1>{title}</h1>',
           f'<p>{escape(device["cpu"])} · {device["ram"] / 2**30:.0f} GiB · macOS {escape(device["os"])} ({escape(device["build"])})</p>',
           f'<p>{escape(screen_label(device))}</p></header>',
           '<div class="nav"><a href="#screen">动画与播放</a><a href="#memory">纹理分配</a><a href="#trace">逐轮数据</a>'
           '<a href="summary.csv">汇总 CSV</a><a href="rounds.csv">逐轮 CSV</a><a href="frames.csv">逐帧 CSV</a></div>',
           '<div class="stats">']
    for label, val in [("驱动组别", " / ".join(profiles)), ("有效轮次", len(blocks)),
                       ("计时帧数", f'{sum(r["n"] for r in rows):,}'), ("单帧预算", f"{budget:.2f} ms"),
                       ("分配 / 映射跟踪失败", f'{sum(r["allocation_failures"] for r in rows)} / {sum(r["mapping_tracking_failures"] for r in rows)}')]:
        out.append(f'<div><small>{label}</small><strong>{val}</strong></div>')
    out.append('</div>')
    if not changes:
        out.append('<div class="note">本报告仅含一组驱动。逐帧新建与复用、串行与提前解码分别代表应用侧策略。驱动收益需在相同工作负载下跨组比较。</div>')
    for p in profiles:
        m = runs[p]
        h = m["host"]
        rowset = [r for r in rows if r["profile"] == p]
        samples = [r for r in blocks if r["profile"] == p]
        hits = sum(r["hot_cache_mapped_hits"] for r in samples) if "hot_cache_mapped_hits" in samples[0] else None
        state = " / ".join(f'{k} {sum(r[k] for r in rowset)}' for k in VCN) if "engine_resets" in rowset[0] else "本版未提供实时计数"
        out.append(f'<details><summary>{p} · {PROFILES[p]}　{escape(m["started"][:19].replace("T"," "))}　每场景 {m["rounds"]} 轮</summary>'
                   f'<p>驱动 {escape(h["turbo"]["version"])} · UUID <code>{escape(h["turbo"]["uuid"])}</code>　启动参数 <code>{escape(" ".join(h["args"]))}</code></p>'
                   f'<p>SMU12 <code>{escape(str(h["smu"])) if h["smu"] else "无策略回执"}</code>　{cache_label(h, hits)}</p>'
                   f'<p>最高采样温控等级 {max(r["thermal"] for r in rowset)}（0 为正常）　显示扫描拒绝 {sum(r["scanout_denials"] for r in rowset)}　'
                   f'页表回退 {sum(r["pte_fallbacks"] for r in rowset)}　VCN <code>{state}</code></p></details>')
    if changes:
        out.append(clock_comparison(runs, summary, blocks))
        note = ("同机复测或整版驱动对比，无法单独归因于某一项优化。" if "auto" in runs else
                "A→B 比较整版驱动，B→C 仅切换频率档位。")
        out.append(f'<h2>同场景跨组变化</h2><p>比较同场景的 P95。负数表示耗时或超时占比下降。{note}</p>')
        out.append(table("场景|组别|耗时指标|原值 ms|新值 ms|耗时变化|超时变化（百分点）", (
            [NAMES[d["case"]], d["pair"], "离屏总耗时" if d["case"] in OFFSCREEN else "GPU 耗时",
             num(d, "old_ms"), num(d, "new_ms"), f'{d["change_pct"]:+.1f}%', f'{d["over_delta_pp"]:+.2f}'] for d in changes)))
        out.append('<a href="changes.csv">跨组变化 CSV</a>')
    out += ['<h2 id="screen">动画与播放</h2>',
            f'<p>每帧合成 3840 × 2160 的画面，在 384 × 216 点小窗显示。六层场景使用六张移动的半透明纹理。时间单位为毫秒。条形图的竖线标记 {budget:.2f} ms。按主屏目标刷新率请求回调，长间隔阈值为 1.5 倍帧预算。</p>']
    out.append(table(f"场景|组|解码 P95|GPU P95|GPU P99|距目标 P95|晚于目标|目标间隔 &gt;{gap:g} ms|提前量 P50", (
        [NAMES[c], p, num(r, "decode_ms_p95"), timing(r["gpu_ms_p95"], budget), num(r, "gpu_ms_p99"),
         f'{r["gpu_minus_target_ms_p95"]:+.2f}', count(r), r["target_gaps"], num(r, "lead_ms_p50")]
        for c in DISPLAY for p in profiles for r in [summary[p, c]])))
    out.append(f'<div class="note">GPU 完成时间减去目标刷新时间，负值表示有余量。提前量从开始解码算到计划刷新时刻。'
               f'有效呈现时间戳为 {stamps:,} / {screen_frames:,}。此处的超时统计无法代表屏幕掉帧率，目标间隔异常另列。</div>')
    out += ['<h2 id="memory">纹理分配</h2>',
            f'<p>离屏串行完成一帧硬解与 Metal 合成，包含输出纹理释放。每轮在相同的 120 帧上统计超过 {budget:.2f} ms 的帧数，不与上表的刷新目标混用。</p>']
    out.append(table("场景|组|单帧 P50|单帧 P95|各轮 P95 范围|单帧 P99|最慢帧|超过预算", (
        [NAMES[c], p, num(r, "total_ms_p50"), timing(r["total_ms_p95"], budget), f'{r["low_ms"]:.2f} – {r["high_ms"]:.2f}',
         num(r, "total_ms_p99"), num(r, "total_ms_p100"), count(r)] for c in OFFSCREEN for p in profiles for r in [summary[p, c]])))
    out.append(table("场景|组|大池请求|热缓存命中|带映射命中|内嵌映射|映射与解除 ms|写入页表项", (
        [NAMES[c], p, r["pool_large_requests"], r["hot_cache_hits"], r.get("hot_cache_mapped_hits", "—"),
         r.get("mapping_inline", "—"), num(r, "map_unmap_ms"), f'{r["pte_map_entries"]:,}']
        for c in OFFSCREEN for p in profiles for r in [summary[p, c]])))
    out.append('<p class="muted">系统级计数按轮取增量，再跨轮取中位数。后台应用也会贡献计数。映射与解除为两项累计时间之和，不能直接从帧耗时中扣除。横线表示不适用或未提供。</p>')
    out += ['<h2 id="trace">逐轮核对</h2>',
            '<p>每轮预热 30 帧。分位数采用最近秩，每组取各轮分位数的中位数。最慢帧取最大值，超时数按帧累计。温控等级只在每轮计时前后采集。</p>']
    for c in OFFSCREEN + DISPLAY:
        out.append(f'<details><summary>{NAMES[c]}</summary>')
        out.append(table("组别 · 轮次|解码 P95|GPU P95|离屏 P95|距目标 P95|超时|大池请求|温控", (
            [f'{r["profile"]} · {r["block"]}', num(r, "decode_ms_p95"), num(r, "gpu_ms_p95"),
             num(r, "total_ms_p95"), num(r, "gpu_minus_target_ms_p95"), count(r), r["pool_large_requests"], r["thermal"]]
            for r in blocks if r["case"] == c)))
        out.append('</details>')
    return "".join(out) + "</main></html>"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runs", metavar="RUN", type=Path, nargs="+")
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    runs, blocks, frames, summary, changes = load_results(args.runs)
    out = args.out or (args.runs[0] if len(runs) == 1 else args.runs[0].parent / "comparison")
    out.mkdir(parents=True, exist_ok=True)
    csv_write(out / "rounds.csv", blocks)
    csv_write(out / "frames.csv", frames)
    csv_write(out / "summary.csv", list(summary.values()))
    if changes:
        csv_write(out / "changes.csv", changes)
    (out / "report.html").write_text(render(runs, summary, blocks, changes), encoding="utf-8")
    print(f"{len(blocks)} trials, {len(frames)} frames. Report: {out / 'report.html'}")


if __name__ == "__main__":
    main()
