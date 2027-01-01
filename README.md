# RoboLink-Edge Pro

> **面向机器人与边缘计算场景的工业级嵌入式 Linux C++17 通信网关与预触发黑匣子系统**  
> `epoll` / `eventfd` / `timerfd` / 非阻塞 `termios` · 无锁 POSIX SHM ABI v2 · `libhv v1.3.4` 双向仲裁控制面 · `Foxglove SDK v0.35.0` 预触发 `.mcap` 黑匣子 · 热路径零堆分配对象池 · 100 轮 MITM 混沌实测

[![C++17](https://img.shields.io/badge/C%2B%2B-17-blue.svg)](#)
[![Linux](https://img.shields.io/badge/Platform-Embedded%20Linux%20%2F%20WSL2-green.svg)](#)
[![Sanitizers](https://img.shields.io/badge/ASan%20%2B%20UBSan-78%2F78%20Pass-brightgreen.svg)](#)
[![Chaos](https://img.shields.io/badge/Chaos%20100%20Rounds-100%25%20Pass-brightgreen.svg)](#)

---

## 系统架构

```mermaid
flowchart LR
    subgraph Northbound["北向控制面 (libhv v1.3.4 后台线程)"]
        CLI["多客户端 HTTP REST / WS<br/>租约抢权 · 速度下发 · 无租约急停"]
        SRV["NorthboundServer<br/>127.0.0.1:18080"]
        ARB["ControlArbiter<br/>TTL租约抢权 + ESTOP硬件锁存"]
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
        SHM[("POSIX SHM ABI v2<br/>无锁 SPSC RingBuffer")]
        RING["PreTriggerRecorder<br/>5s 内存滚动窗 (0 磁盘 I/O)"]
        MCAP["AsyncMcapBlackboxWriter<br/>前5s+后3s 异步 Zstd .mcap"]
        FGWS["FoxgloveLiveBridge<br/>ws://127.0.0.1:8765"]
        EPOLL -- "零阻塞写入" --> SHM --> RING
        RING -- "ESTOP / CRC增量触发" --> MCAP
        RING -- "实时遥测" --> FGWS
    end
```

---

## 核心实测数据（零造假，全部由脚本真实跑出）

### 1. 热路径零堆分配优化前后对比（Release `-O3`，64B 负载）

![延迟、吞吐与热路径分配对比](docs/latency_comparison.png)

| 测试模式 | 版本实现 | P50 延迟 | P99 延迟 | 吞吐量 | 热路径堆分配次数 | Callgrind Total Ir (40k帧) |
|---|---|---:|---:|---:|---:|---:|
| **1000Hz 定频 (5,000 帧)** | Baseline (`std::vector`) | 2,895 ns | 6,853 ns | 999.98 帧/s | 20,000 次 (1.18 MB) | — |
| **1000Hz 定频 (5,000 帧)** | **Zero-Alloc + 对象池 + LUT CRC16** | **872 ns (-69.9%)** | **1,974 ns (-71.2%)** | 999.98 帧/s | **0 次 (0 B)** | — |
| **Burst 满载 (200,000 帧)** | Baseline (`std::vector`) | 2,104 ns | 2,405 ns | 460,644 帧/s | 800,000 次 (47.2 MB) | 347,723,023 |
| **Burst 满载 (200,000 帧)** | **Zero-Alloc + 对象池 + LUT CRC16** | **360 ns (-82.9%)** | **711 ns (-70.4%)** | **2,564,985 帧/s (5.57x)** | **0 次 (0 B)** | **158,816,843 (-54.3%)** |

- 详细压测报告与调用栈 SVG 火焰图：[docs/benchmark_report.md](docs/benchmark_report.md) · [Baseline 火焰图 SVG](docs/flamegraph_baseline.svg) · [Zero-Alloc 火焰图 SVG](docs/flamegraph_zero_alloc.svg)

### 2. 嵌入式资源实测（1000Hz 连续推流 + 急停落盘 `.mcap`）

| 进程 | 稳态 RSS | 落盘后峰值 VmHWM | 1000Hz 单核 CPU | 备注 |
|---|---:|---:|---:|---|
| `gateway_daemon` | **5.06 MiB** | **5.08 MiB** | **1.67%** | 单线程 `epoll` + `libhv` |
| `blackbox_recorder` | **9.75 MiB** | **11.69 MiB** | **1.33%** | 含 5s 内存环 + Zstd `.mcap` 落盘 (94.5 KB) + Foxglove WS |

### 3. 100 轮串口 MITM 混沌实测（全程 `ENABLE_ASAN=ON`）

| 故障模式 | 轮次 | 通过率 | 实测关键指标 |
|---|---:|---:|---|
| 丢包 (`DROP 0.35`) / 1-bit 翻转 (`BITFLIP 0.4`) | 35 | **100%** | 丢弃 72 帧无崩溃；1-bit 翻转 **115 帧 → CRC 拦截 115 帧 (100%)** |
| 粘包 (`STICKY 3`) / 逐字节拆包 (`FRAGMENT 1`) / 抖动 (`JITTER 5~35ms`) | 40 | **100%** | 累计粘拆抖 527 帧，**0 CRC 误判** |
| 拔线黑洞 (`BLACKOUT 380ms`) | 15 | **100%** | ESTOP 触发 **P50 201.22 ms / P99 212.99 ms**；看门狗自动恢复 **15/15**；显式复位 **15/15** |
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

### 2. 全量 ASan + UBSan 编译与 78 个 GoogleTest 门禁
```bash
cmake -B build -DENABLE_ASAN=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

### 3. 端到端闭环演习
```bash
# Stage 1：双向控制 + 多客户端高优先级抢权 + 无租约硬件急停锁存与安全复位
bash scripts/demo_stage1_control.sh

# Stage 2：独立进程黑匣子（正常期 0 磁盘 I/O -> 触发急停 -> 异步 Zstd .mcap 落盘与规范校验）
bash scripts/demo_stage2_blackbox.sh

# 拔线看门狗超时急停与指数退避恢复闭环
bash scripts/demo_estop.sh
```

### 4. 一键重跑 1000Hz 压测 + RSS/CPU + Callgrind 火焰图 + 100 轮混沌报告
```bash
# 生成 docs/benchmark_report.md、docs/latency_comparison.png、docs/flamegraph_*.svg
bash scripts/run_bench_and_flamegraph.sh

# 生成 docs/chaos_report.md（ASan 下跑满 100 轮 MITM 故障矩阵）
python3 scripts/run_chaos_100.py --rounds 100 --build-dir build --report docs/chaos_report.md
```

---

## 嵌入式部署与 ARM64 交叉编译

### 1. Systemd 守护进程部署（带 128MB 内存与 50% CPU 约束）
已提供通过 `systemd-analyze verify` 校验的生产级单元文件：
- [deploy/robolink-gateway.service](deploy/robolink-gateway.service)
- [deploy/robolink-blackbox.service](deploy/robolink-blackbox.service)

```bash
sudo cp deploy/robolink-gateway.service deploy/robolink-blackbox.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now robolink-gateway robolink-blackbox
```

### 2. ARM64 (`aarch64`) 交叉编译就绪
```bash
# 安装交叉编译工具链
sudo apt install -y g++-aarch64-linux-gnu gcc-aarch64-linux-gnu

# 使用独立工具链文件交叉编译嵌入式核心库（protocol_core / hal_linux / ipc_core）
cmake -S . -B build_arm64 -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-aarch64.cmake
cmake --build build_arm64 --target protocol_core hal_linux -j
```

---

## 架构规划与 Stage 5 真实硬件闭环台架

完整的架构演进对比、`POSIX SHM vs iceoryx2 v0.11.0` 技术选型分析、**Stage 5（74 元 STM32F103C8T6 + MPU6050 IMU + SG90 舵机 + OLED + 物理急停按键/蜂鸣器 FreeRTOS 硬件台架与引脚接线表 / WSL2 `usbipd` 透传）**、14 天冲刺表与量化简历模板，见：[docs/blueprint_pro.md](docs/blueprint_pro.md)。

## License
[MIT License](LICENSE)
