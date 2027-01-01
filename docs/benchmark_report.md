# 协议编解码与进程资源实测

Linux-6.18.58.1-microsoft-standard-WSL2-x86_64-with-glibc2.43 · AMD Ryzen 9 8940HX with Radeon Graphics · c++ (Ubuntu 15.2.0-16ubuntu1) 15.2.0 · valgrind-3.26.0。Release 构建，关闭 ASan。

## 单帧编解码

负载 64 字节，每组预热 500 帧。定频目标为 1000 Hz。延迟为单帧处理时间，吞吐按整段墙钟时间计算，分配仅统计热路径。

|模式|实现|帧数|P50 ns|P95 ns|P99 ns|P99.9 ns|帧/s|分配次数|分配字节|
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
|paced|baseline|5,000|2895|6382|6853|28564|999.98|20,000|1,180,000|
|paced|zero_alloc|5,000|872|1823|1974|17233|999.98|0|0|
|burst|baseline|200,000|2104|2205|2405|11452|460,643.89|800,000|47,200,000|
|burst|zero_alloc|200,000|360|361|711|822|2,564,984.89|0|0|

![延迟、吞吐与分配](latency_comparison.png)

## 网关与黑匣子

模拟器设定 1000 Hz，网关在 3.0017 秒收到 3,001 帧（999.76 帧/s）。急停后 MCAP 落盘 94,510 字节。
内存按 /proc 的 kB 除以 1024 换算为 MiB。单核 CPU 使用率按进程用户态与内核态时钟增量除以每秒时钟数和实际采样时长计算。

|进程|采样秒数|稳态 RSS MiB|稳态 VmHWM MiB|落盘后 VmHWM MiB|单核 CPU|
|---|---:|---:|---:|---:|---:|
|gateway_daemon|3.0005|5.062|5.062|5.078|1.67%|
|blackbox_recorder|3.0005|9.750|9.750|11.688|1.33%|

## Callgrind 指令与热点

每组 Burst 40,000 帧，预热 200 帧。Total Ir 包括启动、预热、排序和报告输出。热点按函数自身指令数独立排序。调用条展示调用次数达到正测帧数的高成本边及分配相关调用，图顶计数仅含达到该门槛的边，父子成本有重叠，不能相加。全进程仍可能存在初始化与统计分配，热路径以计数器为准。

|实现|Total Ir|热路径分配次数|调用栈条形图|
|---|---:|---:|---|
|baseline|347,723,023|160,000|[查看 SVG](flamegraph_baseline.svg)|
|zero_alloc|158,816,843|0|[查看 SVG](flamegraph_zero_alloc.svg)|

|Baseline 热点|自身 Ir|Zero-Alloc 热点|自身 Ir|
|---|---:|---|---:|
|`FrameParser::feed`|192,316,928|`ZeroAllocFrameParser::consume`|68,822,400|
|`encode_frame`|118,549,916|`measure`|53,104,200|
|`main`|13,021,554|`encode_frame_into`|24,240,600|
|`free`|5,306,653|`void std::__introsort_loop`|2,793,515|
|`malloc`|4,824,171|`main`|2,159,224|
|`void std::__introsort_loop`|2,686,082|`FixedFramePool::acquire`|1,005,000|
|`operator new`|2,410,426|`PooledFrame::reset`|964,800|
|`unsigned char& std::vector::emplace_back`|1,688,400|`clock_gettime@@GLIBC_2.17`|880,033|

## 一键复现

在仓库根目录执行，需具备项目构建依赖、socat、Valgrind、c++filt、Python、NumPy 和 Matplotlib。

```bash
bash scripts/run_bench_and_flamegraph.sh
```
