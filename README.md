# RoboLink-Edge Pro

> **面向机器人与边缘计算场景的嵌入式 Linux C++17 通信网关与预触发黑匣子系统**  
> `epoll` / `eventfd` / `timerfd` / 非阻塞 `termios` · POSIX SHM 跨进程共享内存 + 无锁 SPSC RingBuffer · `libhv v1.3.4` 软件控制面安全仲裁 · `Foxglove SDK v0.35.0` 预触发 `.mcap` 黑匣子 · 热路径零堆分配对象池 · 四方 IPC PK / 百万帧烤机 / 百万次 ASan Fuzz / 100 轮 MITM 混沌实测

[![C++17](https://img.shields.io/badge/C%2B%2B-17-blue.svg)](#)
[![Linux](https://img.shields.io/badge/Platform-Embedded%20Linux%20%2F%20WSL2-green.svg)](#)
[![Sanitizers](https://img.shields.io/badge/ASan%20%2B%20UBSan-79%2F79%20Pass-brightgreen.svg)](#)
[![Chaos](https://img.shields.io/badge/Chaos%20100%20Rounds-100%25%20Pass-brightgreen.svg)](#)

---

## 系统架构

```mermaid
flowchart LR
    subgraph Northbound["北向控制面 (libhv v1.3.4 后台线程)"]
        CLI["多客户端 HTTP REST / WS<br/>租约抢权 · 速度下发 · 无租约急停"]
        SRV["NorthboundServer<br/>127.0.0.1:18080"]
        ARB["ControlArbiter<br/>TTL租约抢权 + 协议级ESTOP锁存"]
        CMDQ["MPSC CommandQueue + EventFd"]
        CLI <--> SRV <--> ARB --> CMDQ
    end

    subgraph Gateway["gateway_daemon 主反应堆 (单线程 epoll ET)"]
        EPOLL["EpollLoop<br/>SerialFD + EventFd + TimerFd(20ms)"]
        WD["Watchdog<br/>200ms超时ESTOP + 指数退避恢复"]
        TXQ["AsyncTxQueue + 动态 EPOLLOUT"]
        CODEC["protocol_core<br/>Baseline / ZeroAlloc + LUT CRC16"]
        CMDQ -- "eventfd 微秒唤醒" --> EPOLL
        EPOLL <--> WD
        EPOLL <--> CODEC
        EPOLL --> TXQ
    end

    subgraph Southbound["南向串口 / 混沌测试 / 硬件台架"]
        MITM["serial_fault_injector<br/>MITM 8种故障注入"]
        MCU["mock_mcu_sim (双向)<br/>或 Stage 5 STM32F103+IMU+SG90"]
        TXQ <--> MITM <--> MCU
    end

    subgraph Blackbox["独立进程 blackbox_recorder (故障隔离)"]
        SHM[("POSIX SHM 共享内存 ABI v2<br/>无锁 SPSC RingBuffer")]
        RING["PreTriggerRecorder<br/>5s 内存滚动窗 (0 磁盘 I/O)"]
        MCAP["AsyncMcapBlackboxWriter<br/>前5s+后3s 异步 Zstd .mcap"]
        FGWS["FoxgloveLiveBridge<br/>ws://127.0.0.1:8765"]
        EPOLL -- "无锁共享内存写入" --> SHM --> RING
        RING -- "ESTOP / CRC增量触发" --> MCAP
        RING -- "实时遥测" --> FGWS
    end
```

> **安全边界与测试层级说明**：
> - **ESTOP 安全等级**：Stage 1–4 为**软件控制面安全仲裁与协议级急停锁存**；Stage 5 接入 STM32 物理按键后为**MCU 固件级急停锁存与舵机归中**，均区别于带独立继电器 / STO 断能回路的工业功能安全急停。
> - **测试层级区分**：下文明确区分 **1000Hz 定频（协议编解码单帧延迟）**、**Burst 256 万帧/s（协议热路径极限吞吐）** 与 **50Hz（100 轮 MITM 串口混沌闭环）** 三类独立实验边界。

---

## 核心实测数据（零造假，全部由脚本真实跑出）

### 1. 热路径零堆分配优化前后对比（协议层，Release `-O3`，64B 负载）

![延迟、吞吐与热路径分配对比](docs/latency_comparison.png)

| 测试层级与模式 | 版本实现 | P50 延迟 | P99 延迟 | 吞吐量 | 热路径堆分配次数 | Callgrind Total Ir (40k帧) |
|---|---|---:|---:|---:|---:|---:|
| **协议编解码 · 1000Hz 定频 (5,000 帧)** | Baseline (`std::vector`) | 2,895 ns | 6,853 ns | 999.98 帧/s | 20,000 次 (1.18 MB) | — |
| **协议编解码 · 1000Hz 定频 (5,000 帧)** | **Zero-Alloc + 对象池 + LUT CRC16** | **872 ns (-69.9%)** | **1,974 ns (-71.2%)** | 999.98 帧/s | **0 次 (0 B)** | — |
| **协议热路径 · Burst 满载 (200,000 帧)** | Baseline (`std::vector`) | 2,104 ns | 2,405 ns | 460,644 帧/s | 800,000 次 (47.2 MB) | 347,723,023 |
| **协议热路径 · Burst 满载 (200,000 帧)** | **Zero-Alloc + 对象池 + LUT CRC16** | **360 ns (-82.9%)** | **711 ns (-70.4%)** | **2,564,985 帧/s (5.57x)** | **0 次 (0 B)** | **158,816,843 (-54.3%)** |

- 详细报告与调用栈 SVG 火焰图：[docs/benchmark_report.md](docs/benchmark_report.md) · [Baseline 火焰图 SVG](docs/flamegraph_baseline.svg) · [Zero-Alloc 火焰图 SVG](docs/flamegraph_zero_alloc.svg)

### 2. 四方 Linux IPC 同台 PK（双进程 `fork()`，100,000 条 `TelemetrySample` 56B，Release `-O3`）

![四方 Linux IPC 吞吐与延迟对比](docs/ipc_comparison.png)

> **公平性口径**：自研 **POSIX SHM 跨进程共享内存 + 无锁 SPSC RingBuffer**（消除传统 Socket IPC 的内核态数据拷贝与序列化开销）采用**用户态自旋轮询**（以 CPU 换极低延迟）；`pipe` / `AF_UNIX` / `TCP 127.0.0.1` 采用**内核阻塞调度唤醒**（空闲省 CPU）。

| IPC 机制 | 等待机制 | 总耗时 ms | 吞吐量 msg/s | 单向 P50 µs | 单向 P99 µs | 往返 P50 µs | 往返 P99 µs |
|---|---|---:|---:|---:|---:|---:|---:|
| 匿名管道 (`pipe`) | 内核阻塞唤醒 | 58.159 | 1,719,426 | 23.925 | 51.710 | 47.850 | 103.420 |
| Unix 域套接字 (`AF_UNIX`) | 内核阻塞唤醒 | 120.719 | 828,367 | 22.132 | 63.389 | 44.264 | 126.779 |
| 回环 TCP (`127.0.0.1`, `TCP_NODELAY`) | 内核阻塞唤醒 | 148.373 | 673,976 | 109.683 | 199.282 | 219.365 | 398.564 |
| **POSIX SHM SPSC（自研）** | 用户态自旋轮询 | **3.450** | **28,986,213** | **0.100** | **0.131** | **0.200** | **0.261** |

### 3. 百万帧长稳烤机 & 百万次 ASan Fuzz 验证

![百万帧与 ASan 烤机内存曲线](docs/soak_rss_curve.png)

- **百万帧高强度循环烤机**（验证 100 万帧连续循环下的内存平稳性与无慢泄漏，不等同于数天/数周真实板端长稳拷机）：
  - Release `-O3` **1,000,000 帧**（编码 → ZeroAlloc 拆包 → 看门狗 → POSIX SHM 推拉）：耗时 **58.40 ms**，稳定期 `VmRSS` 恒定 **4.395 MiB**（增量 **+0.000 MiB**），**0 丢包 / 0 解析错**。
  - ASan + UBSan **100,000 帧**：耗时 **25.31 ms**，`VmRSS` 平稳（**12.516 → 12.652 MiB**），**0 丢包 / 0 越界 / 0 泄漏**。
- **百万次确定性畸形报文 Fuzz（`ENABLE_ASAN=ON`，`std::mt19937(20270101)`）**：
  - 对 `ZeroAllocFrameParser` 与 `FrameParser` 同台喂入 **1,000,000 次**（累计 **15,841,322 字节**，5 类畸形各 200,000 次），耗时 **839.2 ms**：**0 崩溃 / 0 越界 / 0 UB / 0 内存泄漏**，畸形流后合法帧重同步恢复率 **2,000/2,000（100.00%）**，ZeroAlloc 零填充紧贴坏帧即时回扫恢复率 **2,000/2,000（100.00%）**。

### 4. 嵌入式进程资源实测（1000Hz 虚拟串口推流 + 急停落盘 `.mcap`）

| 进程 | 稳态 RSS | 落盘后峰值 VmHWM | 1000Hz 单核 CPU | 备注 |
|---|---:|---:|---:|---|
| `gateway_daemon` | **5.062 MiB** | **5.078 MiB** | **1.67%** | 单线程 `epoll` + `libhv` |
| `blackbox_recorder` | **9.750 MiB** | **11.688 MiB** | **1.33%** | 含 5s 内存环 + Zstd `.mcap` 落盘 (94.5 KB) + Foxglove WS |

### 5. 100 轮串口 MITM 混沌实测（50Hz 串口闭环，全程 `ENABLE_ASAN=ON`）

| 故障模式（50Hz 串口闭环） | 轮次 | 通过率 | 实测关键指标 |
|---|---:|---:|---|
| 丢包 (`DROP 0.35`) / 1-bit 翻转 (`BITFLIP 0.4`) | 35 | **100%** | 丢弃 72 帧无崩溃；1-bit 翻转 **115 帧 → CRC 拦截 115 帧 (100%)** |
| 粘包 (`STICKY 3`) / 逐字节拆包 (`FRAGMENT 1`) / 抖动 (`JITTER 5~35ms`) | 40 | **100%** | 累计粘拆抖 527 帧，**0 CRC 误判** |
| 拔线黑洞 (`BLACKOUT 380ms`) | 15 | **100%** | 15 轮 ESTOP 触发时延：**最小值 191.50 ms / 中位数 201.22 ms / 最大值 212.99 ms**；看门狗自动恢复 **15/15**；显式复位 **15/15** |
| 假帧头噪声 (`FAKE_SOF 0.5`) | 10 | **100%** | 注入 65 次 `0xAA 0x55` 噪声不卡死、持续解析有效帧 |
| **合计（ASan + UBSan 全程）** | **100** | **100% (100/100)** | 三进程退出码全 `0`，**0 崩溃、0 内存泄漏、0 未定义行为** |

- 完整 100 轮混沌报告：[docs/chaos_report.md](docs/chaos_report.md)

---

## 一键构建与复现

### 1. 依赖准备（Ubuntu 24.04 / 26.04）
```bash
sudo apt update && sudo apt install -y \
  build-essential cmake ninja-build pkg-config git socat \
  libgtest-dev libzstd-dev liblz4-dev valgrind binutils \
  python3 python3-matplotlib python3-numpy curl
```

### 2. 全量 ASan + UBSan 编译与 79 个 GoogleTest 门禁
```bash
cmake -B build -DENABLE_ASAN=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

### 3. 端到端闭环演习
```bash
bash scripts/demo_stage1_control.sh   # 双向控制 + 高优先级抢权 + 协议级急停锁存与安全复位
bash scripts/demo_stage2_blackbox.sh  # 独立黑匣子（正常 0 磁盘 I/O -> 急停异步 Zstd .mcap）
bash scripts/demo_estop.sh            # 拔线看门狗超时急停与指数退避恢复
```

### 4. 一键重跑全部压测、火焰图、规模化基准与 100 轮混沌报告
```bash
bash scripts/run_bench_and_flamegraph.sh                              # 1000Hz/Burst + RSS/CPU + Callgrind 火焰图
bash scripts/run_scale_benchmarks.sh                                  # 四方 IPC PK + 百万帧烤机 + 百万次 ASan Fuzz
python3 scripts/run_chaos_100.py --rounds 100 --build-dir build --report docs/chaos_report.md
```

---

## 嵌入式部署与 ARM64 交叉编译

### 1. Systemd 守护进程部署（通过 `systemd-analyze verify` 校验）
- [deploy/robolink-gateway.service](deploy/robolink-gateway.service) & [deploy/robolink-blackbox.service](deploy/robolink-blackbox.service)（含 `Restart=always`、`RestartSec=1`、`MemoryMax=128M`、`CPUQuota=50%`）

```bash
sudo cp deploy/robolink-gateway.service deploy/robolink-blackbox.service /etc/systemd/system/
sudo systemctl daemon-reload && sudo systemctl enable --now robolink-gateway robolink-blackbox
```

### 2. 嵌入式核心库 AArch64 交叉编译工具链就绪
> **范围声明**：当前工具链针对 **嵌入式核心库（`protocol_core` / `hal_linux` / `ipc_core`）AArch64 交叉编译就绪**；`Foxglove SDK` 预编译二进制当前锁定为 `x86_64`，尚未在真实 ARM64 板端做全量部署。

```bash
sudo apt install -y g++-aarch64-linux-gnu gcc-aarch64-linux-gnu
cmake -S . -B build_arm64 -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-aarch64.cmake
cmake --build build_arm64 --target protocol_core hal_linux -j
```

---

## 架构规划与 Stage 5 真实硬件闭环台架

完整架构演进、`POSIX SHM vs iceoryx2 v0.11.0` 选型分析、**Stage 5（74 元 STM32F103C8T6 + MPU6050 IMU + SG90 舵机 + OLED + 物理急停键/蜂鸣器 MCU 固件级急停台架与引脚接线表 / WSL2 `usbipd` 透传）**、14 天冲刺表与双口径量化简历模板，见：[docs/blueprint_pro.md](docs/blueprint_pro.md)。

## License
[MIT License](LICENSE)
