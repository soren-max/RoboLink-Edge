#!/usr/bin/env python3
"""在两对独立伪终端上实测串口故障，所有统计都来自进程回执与网关快照。"""
import argparse
import json
import math
import os
import platform
import select
import subprocess as sp
import tempfile
from datetime import datetime
from http.client import HTTPConnection
from pathlib import Path
from statistics import median
from time import monotonic, sleep

# 每百轮使用固定配额，短跑按同一顺序截断，便于定位失败轮次。
SCENES = [
    ("DROP 0.35", 15, "frames_dropped"),
    ("BITFLIP 0.4", 20, "frames_bitflipped"),
    ("STICKY 3", 15, "frames_sticky_flushed"),
    ("FRAGMENT 1", 15, "frames_fragmented"),
    ("JITTER 5 35", 10, "frames_jittered"),
    ("BLACKOUT 380", 15, "blackouts_triggered"),
    ("FAKE_SOF 0.5", 10, "fake_sof_injected"),
]
PLAN = [(cmd, key) for cmd, count, key in SCENES for _ in range(count)]
OWNER = "chaos-s4"
PORT = 18084


def api(route="status", **params):
    # 直接访问本机，绕开代理。给网络操作设上限，网关卡死也能回收子进程。
    conn = HTTPConnection("127.0.0.1", PORT, timeout=1)
    try:
        if route == "status":
            conn.request("GET", "/api/v1/status")
        else:
            body = json.dumps(dict(client_id=OWNER, **params))
            conn.request("POST", "/api/v1/" + route, body, {"Content-Type": "application/json"})
        response = conn.getresponse()
        data = json.loads(response.read())
        if response.status != 200 or (route != "status" and not data["ok"]):
            raise RuntimeError((route, data))
        return data
    finally:
        conn.close()


def control(proxy, cmd):
    # 每条命令只认对应的 JSON 回执，避免把旧统计当作当前轮的注入证据。
    proxy.stdin.write((cmd + "\n").encode())
    proxy.stdin.flush()
    if not select.select([proxy.stdout], [], [], 2)[0]:
        raise TimeoutError(cmd)
    data = json.loads(proxy.stdout.readline())
    if not data["ok"] or data["cmd"] != cmd.split()[0]:
        raise RuntimeError(data)
    return data


def healthy(s):
    return s["watchdog_state"] == s["link_state"] == 0 and not s["estop_latched"]


def trial(proxy, cmd, key):
    # 每轮清空注入器计数，网关累计量则用前后差值隔离，避免历史成功掩盖故障。
    kind = cmd.split()[0]
    dark = kind == "BLACKOUT"
    control(proxy, "RESET_STATS")
    base = api()
    errors = []

    def check(condition, reason):
        if not condition:
            errors.append(reason)

    check(healthy(base) and base["lease_owner"] == OWNER, "起始状态或租约异常")
    latency = None
    recovered = cleared = False
    start = monotonic()
    control(proxy, cmd)
    # 单调时钟不受系统校时影响。触发时刻取首次读到急停的时刻，包含轮询误差。
    while True:
        sleep(.012)
        s = api()
        elapsed = monotonic() - start
        if dark:
            if latency is None and s["watchdog_state"] == 1:
                latency = elapsed * 1000
            if latency is not None and elapsed >= .38 and s["watchdog_state"] == 0:
                recovered = True
                break
            if elapsed >= 1.2:
                break
        else:
            if kind != "DROP" and not healthy(s) and "链路异常" not in errors:
                errors.append("链路异常")
            if elapsed >= .275:
                break

    stats = control(proxy, "STATS")
    check(stats[key] > 0, key + " 未增长")
    if dark:
        check(latency is not None and recovered, "未观察到急停后自动恢复")
        check(s["estop_latched"], "恢复后未锁存")
        check(stats["frames_dropped"] > 0, "黑洞未丢帧")
    else:
        check(s["rx_total"] > base["rx_total"] or kind == "DROP", "无有效心跳")
        if kind == "BITFLIP":
            check(s["crc_error_count"] > base["crc_error_count"], "未拦截坏帧")

    # 黑洞自动恢复必须在切回透传之前观察。只有看门狗正常后才能显式解锁。
    control(proxy, "PASSTHROUGH")
    until = monotonic() + (.26 if dark else .065)
    sent = False
    while True:
        sleep(.012)
        end = api()
        if end["estop_latched"] and end["watchdog_state"] == 0 and not sent:
            api("estop/clear")
            sent = True
            continue
        stable = healthy(end) and end["rx_total"] >= s["rx_total"] + 2
        if monotonic() >= until and (stable or monotonic() > until + .8):
            break
    check(stable and end["lease_owner"] == OWNER, "透传恢复或租约异常")
    if dark:
        cleared = sent and stable and end["mcu_state"] == 0
        check(cleared, "复位未确认")
    crc = end["crc_error_count"] - base["crc_error_count"]
    if kind in ("STICKY", "FRAGMENT", "JITTER"):
        check(crc == 0, "新增 CRC 错误")
    return dict(cmd=cmd, hits=stats[key], crc=crc, latency=latency,
                recovered=recovered, cleared=cleared, errors=errors)


def run(args, tmp):
    # 检查实际可执行文件的检测器符号，避免仅根据目录名推断已插桩。
    build = args.build_dir.resolve()
    bins = [build / "gateway_daemon", build / "src/fault_and_bench/serial_fault_injector",
            build / "mock_mcu_sim"]
    for path in bins:
        symbols = sp.check_output(["nm", "-D", path])
        if b"__asan_init" not in symbols or b"__ubsan_handle" not in symbols:
            raise RuntimeError(f"{path} 缺少 ASan 或 UBSan 插桩")
    env = dict(os.environ, ASAN_OPTIONS="detect_leaks=1:halt_on_error=1",
               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1", LSAN_OPTIONS="exitcode=23")
    processes = []
    rows = []

    def launch(name, argv, pipe=False):
        # 日志写入临时目录，避免管道被大量遥测填满后阻塞串口事件循环。
        log = tmp / name
        with log.open("wb") as stream:
            p = sp.Popen(argv, cwd=tmp, env=env, stderr=stream,
                         stdin=sp.PIPE if pipe else sp.DEVNULL,
                         stdout=sp.PIPE if pipe else stream)
        processes.append((name, p, log))
        return p

    try:
        # 两条独立的原始模式串口线禁用回显，防止二进制帧被终端行规程修改。
        a, b, c, d = [tmp / x for x in "abcd"]
        for left, right in [(a, b), (c, d)]:
            launch(left.name + ".log", ["socat", f"pty,raw,echo=0,link={left}",
                                       f"pty,raw,echo=0,link={right}"])
        deadline = monotonic() + 4
        while not all(x.exists() for x in (a, b, c, d)):
            if monotonic() > deadline:
                raise TimeoutError("虚拟串口未就绪")
            sleep(.012)
        proxy = launch(bins[1].name, [bins[1], "--mcu", b, "--gw", c,
                                      "--stdin-control", "--seed", "2027"], True)
        control(proxy, "PASSTHROUGH")
        launch(bins[0].name, [bins[0], d, "--port", str(PORT), "--shm", "/robolink_chaos_s4"])
        launch(bins[2].name, [bins[2], a, "--rate", "50"])
        while monotonic() < deadline:
            sleep(.012)
            try:
                first = api()
                if first["rx_total"] >= 4 and healthy(first):
                    break
            except ConnectionRefusedError:
                continue
        else:
            raise TimeoutError("网关启动失败")
        api("lease/acquire", priority=10, ttl_ms=60000)
        for i in range(args.rounds):
            if i and i % 25 == 0:
                api("lease/renew", ttl_ms=60000)
            row = trial(proxy, *PLAN[i % len(PLAN)])
            rows.append(row)
            if row["errors"]:
                print(i+1, row, flush=True)
        total_crc = api()["crc_error_count"] - first["crc_error_count"]
        api("lease/release")
    finally:
        # 先停业务进程再拆线，给信号处理器、析构函数和泄漏检查留足时间。
        codes = {}
        warnings = []
        for name, p, log in reversed(processes):
            if p.poll() is None:
                p.terminate()
            try:
                p.wait(timeout=5)
            except sp.TimeoutExpired:
                p.kill()
                p.wait()
            if name.endswith(".log"):
                continue
            codes[name] = p.returncode
            output = log.read_text(errors="replace")
            if any(x in output for x in ("AddressSanitizer", "LeakSanitizer",
                                         "UndefinedBehaviorSanitizer", "runtime error:")):
                warnings.append(name)
            if p.returncode or name in warnings:
                print(name, p.returncode, output[-1500:])
    return rows, total_crc, codes, warnings


def report(args, elapsed, rows, crc, codes, warnings):
    # 分母包括断言失败的轮次，缺失时延单独体现为样本不足，不能补零拉低分位数。
    passed = sum(not r["errors"] for r in rows)
    n = len(rows)
    clean = len(codes) == 3 and not any(codes.values()) and not warnings
    lines = [f"# RoboLink 串口混沌实测（{n} 轮）", "",
             f"{datetime.now().astimezone().isoformat(timespec='seconds')} · {platform.platform()} · Python {platform.python_version()}",
             "", f"构建目录 `{args.build_dir}`，总耗时 {elapsed:.2f} 秒。通过 **{passed}/{n}（{passed/n:.2%}）**，网关 CRC 拦截 **{crc}** 帧。",
             "", "## 拓扑与方法", "",
             "`mock_mcu_sim (50 Hz) ↔ socat PTY ↔ serial_fault_injector (seed 2027) ↔ socat PTY ↔ gateway_daemon`",
             "", f"网关端口 {PORT}，共享内存 `/robolink_chaos_s4`。单客户端持租，每轮清零注入统计，故障后切回透传并确认至少两个新心跳、链路正常且已解锁。",
             "", "## 场景统计", "", "|命令|轮次|通过|通过率|注入器计数项|累计增量|CRC 增量|",
             "|---|---:|---:|---:|---|---:|---:|"]
    for cmd, _, key in SCENES:
        group = [r for r in rows if r["cmd"] == cmd]
        if group:
            ok = sum(not r["errors"] for r in group)
            lines.append(f"|{cmd}|{len(group)}|{ok}|{ok/len(group):.2%}|`{key}`|"
                         f"{sum(r['hits'] for r in group)}|{sum(r['crc'] for r in group)}|")
    dark = [r for r in rows if r["cmd"].startswith("BLACKOUT")]
    times = sorted(r["latency"] for r in dark if r["latency"] is not None)
    if dark:
        lines += ["", "## 黑洞与安全复位", ""]
        for key, label in [("recovered", "看门狗自动恢复"), ("cleared", "显式复位确认")]:
            num = sum(r[key] for r in dark)
            lines.append(f"- {label} {num}/{len(dark)}（{num/len(dark):.2%}）")
        if times:
            p99 = times[math.ceil(len(times)*.99)-1]
            lines += ["", f"ESTOP 触发时延（{len(times)} 个样本，单位 ms）", "",
                      "|min|P50|P99|max|", "|---:|---:|---:|---:|",
                      f"|{times[0]:.2f}|{median(times):.2f}|{p99:.2f}|{times[-1]:.2f}|", "",
                      "从发送命令前到首次读到 watchdog_state=1，用单调时钟计时，包含 12 ms 轮询等待和 HTTP 开销。P50 取中位数，P99 取向上取整的秩。",
                      "", "先观察看门狗自动回到 0 且急停仍锁存，再由租约持有者 POST `/api/v1/estop/clear`，回读锁存与 MCU 状态。"]
    lines += ["", "## 退出与内存检测", "",
              "逐个检查二进制 ASan、UBSan 符号，启用泄漏检测及遇错停止。", ""]
    lines.extend(f"- `{name}` 退出码 {code}" for name, code in codes.items())
    lines += ["", "ASan / UBSan 门禁通过，未观察到崩溃、泄漏或未定义行为报告。" if clean
              else f"门禁失败。检测器告警进程 {warnings}，退出码见上。"]
    for i, row in enumerate(rows, 1):
        if row["errors"]:
            lines.append(f"- 第 {i} 轮 {row['cmd']} 失败，{'、'.join(row['errors'])}")
    import shlex
    lines += ["", "## 一键复现", "", "在仓库根目录安装好 socat、binutils 和构建依赖后运行", "",
              "```bash", f"cmake -B {shlex.quote(str(args.build_dir))} -DENABLE_ASAN=ON && "
              f"cmake --build {shlex.quote(str(args.build_dir))} -j && "
              + shlex.join(["python3", "scripts/run_chaos_100.py", "--rounds", str(n),
                            "--build-dir", str(args.build_dir), "--report", str(args.report)]), "```", ""]
    args.report.parent.mkdir(parents=True, exist_ok=True)
    args.report.write_text("\n".join(lines), encoding="utf-8")
    print(lines[4], codes, warnings)
    return clean and passed == n


if __name__ == "__main__":
    # 临时目录隔离串口链接和运行日志，只有完整跑完才写入报告。
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rounds", type=int, default=100)
    parser.add_argument("--build-dir", type=Path, default=Path("build"))
    parser.add_argument("--report", type=Path, default=Path("docs/chaos_report.md"))
    args = parser.parse_args()
    if args.rounds <= 0:
        parser.error("轮数必须为正")
    start = monotonic()
    with tempfile.TemporaryDirectory() as directory:
        result = run(args, Path(directory))
    raise SystemExit(0 if report(args, monotonic()-start, *result) else 1)
