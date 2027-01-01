"""读取同一轮实测数据，绘制延迟、吞吐和真实调用边，生成中文报告。"""
import json
import platform
import re
import subprocess
import sys
from collections import Counter
from html import escape
from pathlib import Path

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np

tmp = Path(sys.argv[1])
docs = Path(__file__).resolve().parents[1] / "docs"
docs.mkdir(exist_ok=True)
impls = ("baseline", "zero_alloc")
labels = ("Baseline", "Zero-Alloc")
colors = ("#c75426", "#007978")
keys = ("p50", "p95", "p99", "p999")


def read(name):
    return json.loads((tmp / (name + ".json")).read_text())


bench = read("bench_protocol")
metrics = read("process_metrics")
rows = {(r["mode"], r["impl"]): r for r in bench["results"]}
if not bench["alloc_hook_enabled"]:
    raise RuntimeError("本次构建未启用分配计数")


def chart():
    # 两种量纲分别标轴，零次分配也显式标注。
    fig, (left, right) = plt.subplots(1, 2, figsize=(13, 5), layout="constrained")
    other = right.twinx()
    for i, impl in enumerate(impls):
        latency = rows["paced", impl]["latency_ns"]
        bars = left.bar(np.arange(4)+(i-.5)*.36, [latency[k]/1000 for k in keys],
                        .35, color=colors[i], label=labels[i])
        left.bar_label(bars, fmt="%.3f", padding=4)
        burst = rows["burst", impl]
        for j, (ax, field) in enumerate(((right, "fps"), (other, "alloc_count"))):
            value = burst[field]
            bars = ax.bar(j+(i-.5)*.36, value, .35, color=colors[i])
            ax.bar_label(bars, labels=[f"{value:,.0f}"], padding=5)
    left.set(xticks=range(4), xticklabels=["P50", "P95", "P99", "P99.9"],
             ylabel="Latency (us)", title=f'{bench["hz"]} Hz  /  Codec latency')
    right.set(xlim=(-.5, 1.5), xticks=[0, 1], xticklabels=["Throughput", "Heap allocations"],
              ylabel="Frames / s", title="Burst  /  Throughput & allocations")
    other.set_ylabel("Allocation count")
    for ax in (left, right, other):
        ax.set_ylim(0, ax.get_ylim()[1]*1.23)
        ax.ticklabel_format(axis="y", style="plain")
        ax.spines["top"].set_visible(False)
    left.legend(frameon=False, ncol=2, loc="upper left")
    fig.savefig(docs/"latency_comparison.png", dpi=160)
    plt.close(fig)


def profile(impl):
    # fn 和 cfn 共用压缩编号。calls 后一行是调用边包含子调用的成本，
    # 不能再次计入调用者自身，否则总指令会重复累计。
    names, own, edges, calls = {}, Counter(), Counter(), Counter()
    pending = None
    for line in (tmp/f"callgrind_{impl}.out").read_text().splitlines():
        if line.startswith("events:"):
            ir = line.split()[1:].index("Ir")
        elif line.startswith("positions:"):
            positions = len(line.split())-1
        elif line.startswith("totals:"):
            total = int(line.split()[1+ir])
        elif line.startswith(("fn=", "cfn=")):
            raw = line.split("=", 1)[1]
            match = re.fullmatch(r"\((\d+)\)(?: (.*))?", raw)
            key = match[1] if match else raw
            if not match or match[2]:
                names[key] = match[2] if match else raw
            if line.startswith("fn="):
                parent = key
            else:
                child = key
        elif line.startswith("calls="):
            pending = (parent, child)
            calls[pending] += int(line[6:].split()[0])
        elif line and line[0] in "0123456789*+-":
            cost = int(line.split()[positions+ir])
            if pending is None:
                own[parent] += cost
            else:
                edges[pending] += cost
                pending = None
    if sum(own.values()) != total or not edges or not total:
        raise ValueError("Callgrind 自身成本与总计不符或缺少调用边")
    # 一次性解码完整符号，避免为每个模板实例反复创建进程。
    decoded = subprocess.check_output(["c++filt"], text=True,
                                       input="\n".join(names.values())+"\n").splitlines()
    names = dict(zip(names, decoded))
    flame(impl, names, edges, calls, total)
    return total, [(names[k], v) for k, v in own.most_common(8)]


def short(name):
    # 精简模板参数，完整签名仍可在 SVG 悬浮提示中查看。
    name = name.replace("protocol_core::", "").replace("(anonymous namespace)::", "")
    while re.search(r"<[^<>]*>", name):
        name = re.sub(r"<[^<>]*>", "", name)
    return (name.split("(")[0] or name)[:60]


def flame(impl, names, edges, calls, total):
    # 只画采集器直接记录的两层调用栈，不把不同上下文的边拼成虚构深栈。
    ranked = [e for e, cost in edges.most_common() if cost]
    # 单独标出调用次数达到本轮帧数的分配边，保留低频初始化调用供核查。
    frames = read(impl)["burst_count"]
    selected = [e for e in ranked if calls[e] >= frames][:10]
    # 只匹配函数名，避免把排序模板参数里的 vector 计成容器函数。
    counts = []
    for token in ("operator new", "malloc", "std::vector"):
        focus = []
        for edge in ranked:
            label = short(names[edge[1]])
            if label in (token, token+"[]") or (token == "std::vector" and token in label):
                focus.append(edge)
        selected.extend(e for e in focus[:3] if e not in selected)
        n = sum(calls[e] for e in focus if calls[e] >= frames)
        counts.append(f"{token}: {n:,}")
    selected.sort(key=edges.get, reverse=True)
    height = 150 + 64*len(selected)
    svg = [f'<svg xmlns="http://www.w3.org/2000/svg" width="1200" height="{height}" viewBox="0 0 1200 {height}">',
           '<rect width="100%" height="100%" fill="#101e30"/>',
           '<g font-family="monospace" fill="#f1f6fa" font-size="15">',
           f'<text x="24" y="35" font-size="23">{impl}   /   Total Ir {total:,}</text>',
           '<text x="24" y="65">CALLEE above CALLER   |   Bar width = inclusive Ir / total Ir   |   Edges overlap</text>',
           '<text x="860" y="122">Calls          Inclusive Ir      Share</text>']
    svg.append(f'<text x="24" y="94" fill="#ffce91">Calls on edges with at least {frames:,} calls   |   {"   /   ".join(counts)}</text>')
    for i, edge in enumerate(selected):
        y = 134 + 64*i
        share = edges[edge]/total
        svg.append(f'<g><title>{escape(names[edge[0]])} → {escape(names[edge[1]])}</title>')
        for j, key in enumerate(reversed(edge)):
            color = ("#bc4924", "#245575")[j]
            svg.append(f'<rect x="24" y="{y+26*j}" width="{810*share}" height="25" fill="{color}"/>')
            svg.append(f'<text x="32" y="{y+18+26*j}">{escape(short(names[key]))}</text>')
        for x, value in zip((934, 1090, 1180), (f"{calls[edge]:,}", f"{edges[edge]:,}", f"{share:.3%}")):
            svg.append(f'<text x="{x}" y="{y+32}" text-anchor="end">{value}</text>')
        svg.append('</g>')
    svg.append('</g></svg>')
    (docs/f"flamegraph_{impl}.svg").write_text("\n".join(svg))


chart()
profiles = [profile(i) for i in impls]

# 只从采样结果和本机环境构造报告，保留实测帧率与设定频率的差异。
cpu = next((s.split(":", 1)[1].strip() for s in Path("/proc/cpuinfo").read_text().splitlines()
            if s.startswith("model name")), platform.machine())
compiler = next(s.split("=", 1)[1] for s in (docs.parent/"build_bench/CMakeCache.txt").read_text().splitlines()
                if s.startswith("CMAKE_CXX_COMPILER:"))
version = subprocess.check_output([compiler, "--version"], text=True).splitlines()[0]
vg = subprocess.check_output(["valgrind", "--version"], text=True).strip()
cfg = read("baseline")
report = [
    "# 协议编解码与进程资源实测", "",
    f"{platform.platform()} · {cpu} · {version} · {vg}。Release 构建，关闭 ASan。",
    "", "## 单帧编解码", "",
    f'负载 {bench["payload_bytes"]} 字节，每组预热 {bench["warmup"]} 帧。定频目标为 {bench["hz"]} Hz。'
    "延迟为单帧处理时间，吞吐按整段墙钟时间计算，分配仅统计热路径。", "",
    "|模式|实现|帧数|P50 ns|P95 ns|P99 ns|P99.9 ns|帧/s|分配次数|分配字节|",
    "|---|---|---:|---:|---:|---:|---:|---:|---:|---:|"]
for mode in ("paced", "burst"):
    for impl in impls:
        row = rows[mode, impl]
        times = "|".join(str(row["latency_ns"][k]) for k in keys)
        report.append(f'|{mode}|{impl}|{row["frames"]:,}|{times}|{row["fps"]:,.2f}|'
                      f'{row["alloc_count"]:,}|{row["alloc_bytes"]:,}|')
report += ["", "![延迟、吞吐与分配](latency_comparison.png)", "", "## 网关与黑匣子", "",
           f'模拟器设定 {bench["hz"]} Hz，网关在 {metrics["wall"]:.4f} 秒收到 {metrics["rx"]:,} 帧'
           f'（{metrics["rx"]/metrics["wall"]:.2f} 帧/s）。急停后 MCAP 落盘 {metrics["size"]:,} 字节。',
           "内存按 /proc 的 kB 除以 1024 换算为 MiB。单核 CPU 使用率按进程用户态与内核态时钟增量除以每秒时钟数和实际采样时长计算。", "",
           "|进程|采样秒数|稳态 RSS MiB|稳态 VmHWM MiB|落盘后 VmHWM MiB|单核 CPU|",
           "|---|---:|---:|---:|---:|---:|"]
for name, m in metrics["rows"].items():
    report.append(f'|{name}|{m["seconds"]:.4f}|{m["VmRSS"]:.3f}|{m["VmHWM"]:.3f}|'
                  f'{m["final_hwm"]:.3f}|{m["cpu"]:.2f}%|')
report += ["", "## Callgrind 指令与热点", "",
           f'每组 Burst {cfg["burst_count"]:,} 帧，预热 {cfg["warmup"]} 帧。Total Ir 包括启动、预热、排序和报告输出。'
           "热点按函数自身指令数独立排序。调用条展示调用次数达到正测帧数的高成本边及分配相关调用，图顶计数仅含达到该门槛的边，父子成本有重叠，不能相加。"
           "全进程仍可能存在初始化与统计分配，热路径以计数器为准。", "",
           "|实现|Total Ir|热路径分配次数|调用栈条形图|", "|---|---:|---:|---|"]
for impl, (total, _) in zip(impls, profiles):
    count = read(impl)["results"][0]["alloc_count"]
    report.append(f"|{impl}|{total:,}|{count:,}|[查看 SVG](flamegraph_{impl}.svg)|")
report += ["", "|Baseline 热点|自身 Ir|Zero-Alloc 热点|自身 Ir|", "|---|---:|---|---:|"]
for pair in zip(profiles[0][1], profiles[1][1]):
    report.append("|"+"|".join(f"`{short(k)}`|{v:,}" for k, v in pair)+"|")
report += ["", "## 一键复现", "", "在仓库根目录执行，需具备项目构建依赖、socat、Valgrind、c++filt、Python、NumPy 和 Matplotlib。", "",
           "```bash", "bash scripts/run_bench_and_flamegraph.sh", "```", ""]
(docs/"benchmark_report.md").write_text("\n".join(report))
