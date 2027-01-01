# RoboLink-Edge Pro：嵌入式 Linux C++17 工业级机器人通信网关与硬件闭环终版蓝图

> **定位**：面向海康机器人、极智嘉、影石、乐鑫、石头、海柔、小米系统软件等 **嵌入式 Linux C++17 应用层 / 网关 / 机器人系统软件实习岗**  
> **代码仓库**：`https://github.com/soren-max/RoboLink-Edge.git`（本地 `/home/soren/roboguard-bridge`，分支 `main`）  
> **原蓝图保留**：`/home/soren/projects/c++linux/robot_embedded_linux_blueprint (2).md`（完整保留不覆盖）  
> **当前落地状态**：**Stage 1–4 已全部工程落地并通过 ASan/UBSan 78/78 单测 + 1000Hz 压测/火焰图 + 100 轮 MITM 混沌实测**；**Stage 5 真实 STM32 微缩机器人台架**已备齐 74 元硬件套件待接入。

---

## 一、核心升级对比：从 MVP 到 `RoboLink-Edge Pro`

| 维度 | 原 MVP（Week 1–3） | 升级后 `RoboLink-Edge Pro`（Stage 1–4 已落地 + Stage 5 硬件规划） |
|---|---|---|
| **控制闭环与安全仲裁** | 单向读串口心跳；`ESTOP` 仅打印 `std::cout` | **Stage 1**：`libhv v1.3.4` HTTP/WS 北向服务 + **多客户端租约抢权（TTL + Priority）** + **无租约软件控制面安全仲裁与协议级 `ESTOP` 锁存** + MPSC 队列 + **`eventfd` 跨线程零延迟唤醒 `epoll`** + 双向串口帧（`TELEMETRY`/`CMD_VEL`/`CMD_ESTOP`/`ACK`），下位机真正归零停机 |
| **Linux 系统 I/O 健壮性** | 忽略 `EPOLLHUP`/`EPOLLERR` 致 100% CPU 空转；`write_all` 遇 `EAGAIN` 截断；20ms 轮询超时 | 完整 `EPOLLHUP/EPOLLERR` 断线检测与退避重连、`AsyncTxQueue` + 动态 `EPOLLOUT` 背压、`TimerFd` 精准 20ms 定时、`CRTSCTS` 清零与 `TCIOFLUSH`、`sigaction` 优雅退出 |
| **跨进程 IPC 与黑匣子** | SHM 无消费者、51s 后静默丢光、无 ABI 校验、无录制 | **Stage 2**：POSIX SHM 升级 **ABI v2 头**（`magic`/`version`/`ready` acquire-release 屏障 + 真实 `mcu_seq` + `crc_error_count` + `drop_count`）+ 独立进程 `blackbox_recorder` 平时 **5s 内存滚动环（0 磁盘 I/O）**，触发 `ESTOP`/CRC 异常冻结 **前 5s + 后 3s 后台异步 Zstd 写 `.mcap`** + `renameat2` 原子发布 + **Foxglove SDK `v0.35.0` 实时 WS 波形流** |
| **热路径性能优化与实锤** | 每帧 4 次 `std::vector` 堆分配、逐 bit CRC、假帧头吞包、无压测数据 | **Stage 3**：保留 `std::vector` 为 Baseline，新增 **`ZeroAllocFrameParser` + `FixedFramePool` 固定对象池 + 256 项 `constexpr` LUT 增量 CRC16 + 假 `0xAA 0x55` 栈内回扫重同步**；实测 1000Hz P99 降 **71.2%**、Burst 吞吐 **5.57x**、热路径分配 **0 次**、Callgrind Total Ir 降 **54.33%** |
| **混沌测试与部署卫生** | 仅 `demo_estop.sh` 粗暴 `kill` 进程；15 个单测；无告警标志 | **Stage 4 + 规模化补强**：单线程 `epoll` 双串口 MITM 故障注入器（50Hz 闭环，ASan 下连跑 **100 轮 100% 通过**）+ 四方 IPC PK（SHM 28.99M msg/s）+ 百万帧烤机 + 百万次 ASan Fuzz；GTest 达 **79/79**；提供 `systemd` 资源限额单元与核心库 AArch64 交叉编译工具链 |
| **物理硬件闭环** | 纯软件模拟 | **Stage 5（规划）**：74 元 **STM32F103C8T6 + MPU6050 IMU + SG90 舵机 + OLED + 物理急停键/蜂鸣器** FreeRTOS 实机台架，零改动直连 Linux 网关 |

---

## 二、仓库真实目录树（已同步至 GitHub `main`）

```text
RoboLink-Edge/
├── CMakeLists.txt                          # 顶层构建：统一 ASan/UBSan、libhv v1.3.4、Foxglove SDK v0.35.0
├── README.md                               # 门面文档：Mermaid 架构图 + 实测表 + 一键复现
├── LICENSE                                 # MIT
├── cmake/
│   └── toolchain-aarch64.cmake             # ARM64 Linux 交叉编译工具链配置
├── deploy/
│   ├── robolink-gateway.service            # systemd 守护单元 (MemoryMax=128M, CPUQuota=50%, Restart=always)
│   └── robolink-blackbox.service           # 黑匣子 systemd 单元 (After=robolink-gateway.service)
├── docs/
│   ├── benchmark_report.md                 # 1000Hz/Burst 延迟 + RSS/CPU + Callgrind 真实实测报告
│   ├── chaos_report.md                     # 100 轮 MITM 混沌实验（ASan 全绿）真实报告
│   ├── latency_comparison.png              # 延迟/吞吐/堆分配对比图
│   ├── flamegraph_baseline.svg             # Baseline Callgrind 真实调用栈火焰图
│   ├── flamegraph_zero_alloc.svg           # Zero-Alloc Callgrind 真实调用栈火焰图
│   └── blueprint_pro.md                    # 本终版 Pro 蓝图仓库副本
├── scripts/
│   ├── demo_estop.sh                       # 拔线看门狗超时 ESTOP + 指数退避恢复演习
│   ├── demo_stage1_control.sh              # Stage 1 双向控制 + 抢权 + 无租约急停 + 复位演习
│   ├── demo_stage2_blackbox.sh             # Stage 2 正常 0 文件 + 急停异步 .mcap 落盘演习
│   ├── verify_mcap.py                      # 纯标准库 MCAP v0 二进制完整性/Schema/Metadata 校验器
│   ├── run_bench_and_flamegraph.sh         # 一键 Release 压测 + 1000Hz 进程 RSS/CPU + Callgrind 出图
│   ├── plot_bench_results.py               # 真实数据可视化与 Markdown 报告生成器
│   └── run_chaos_100.py                    # 100 轮 7 类故障自动化 MITM 混沌压测脚本
└── src/
    ├── protocol_core/                      # 协议状态机 + 看门狗 + Baseline 与 Zero-Alloc 双实现
    │   ├── include/{frame_codec,watchdog,zero_alloc_codec}.hpp
    │   ├── src/{frame_codec,payload,watchdog,zero_alloc_codec}.cpp
    │   └── tests/{test_frame_codec,test_watchdog,test_zero_alloc_codec}.cpp
    ├── ipc_core/                           # 跨进程 POSIX SHM ABI v2 无锁 SPSC RingBuffer
    │   ├── include/shm_ring_buffer.hpp
    │   └── tests/test_shm_ring_buffer.cpp
    ├── hal_linux/                          # Linux termios + epoll ET + EventFd + TimerFd + AsyncTxQueue
    │   ├── include/{serial_port,epoll_loop}.hpp
    │   ├── src/{serial_port,epoll_loop}.cpp
    │   └── tests/test_hal_linux.cpp
    ├── gateway_service/                    # 北向控制面：租约抢权仲裁 + MPSC 指令队列 + libhv REST/WS
    │   ├── include/{control_arbiter,command_queue,northbound_server}.hpp
    │   ├── src/{control_arbiter,northbound_server}.cpp
    │   └── tests/test_arbiter.cpp
    ├── blackbox_telemetry/                 # 预触发 5s/3s 状态机 + 双 Context 隔离 Foxglove MCAP/WS
    │   ├── include/{pretrigger_buffer,mcap_sink}.hpp
    │   ├── src/{pretrigger_buffer,mcap_sink}.cpp
    │   └── tests/test_blackbox_trigger.cpp
    ├── fault_and_bench/                    # 1000Hz 性能压测 + MITM 8 模式故障注入器
    │   ├── include/fault_engine.hpp
    │   ├── src/fault_engine.cpp
    │   ├── bench_protocol.cpp
    │   ├── serial_fault_injector.cpp
    │   └── tests/test_fault_engine.cpp
    └── app/                                # 独立业务进程
        ├── serial_app.hpp
        ├── gateway_daemon.cpp              # 机器人网关主进程
        ├── mock_mcu_sim.cpp                # 双向模拟底盘下位机
        └── blackbox_recorder.cpp           # 独立预触发黑匣子进程
```

---

## 三、技术选型深度对比（高频面试必问加分项）

### 1. 跨进程 IPC：自研 POSIX SHM 无锁 SPSC vs `eclipse-iceoryx/iceoryx2 v0.11.0`

| 对比维度 | 自研 POSIX SHM ABI v2（本项目采用） | `eclipse-iceoryx/iceoryx2 v0.11.0` |
|---|---|---|
| **通信拓扑** | 单生产者 → 单消费者（`gateway_daemon → blackbox_recorder`） | 多生产者 → 多消费者（MPMC Pub/Sub、Request/Response、Blackboard） |
| **实现语言与编译链** | 纯 C++17 + `librt`，0 额外工具链，GCC/ARM64 秒级编译 | Rust 核心 + C-FFI + C++17 绑定，源码编译强依赖 `rustc`/`cargo` |
| **内存与二进制开销** | SHM 仅 ~64KB；进程稳态 RSS 5.06 MiB（网关）+ 9.75 MiB（黑匣子） | 需运行去中心化元数据结构与服务发现，依赖体积更大 |
| **面试解释深度** | 可逐行讲透 `alignas(64)` 防伪共享、`acquire/release` 内存序、ABI `magic/version/ready` 启动屏障与防 `SIGBUS` | 适合多传感器（相机/点云/规划）多消费者零拷贝中间件演进方向 |
| **结论** | **边缘低内存（<200MB）网关遥测首选**；未来扩展多消费节点（规划/可视化/录制并发消费）时可平滑演进至 `iceoryx2` | 作为架构演进路线储备 |

### 2. 黑匣子与实时可视化：`foxglove-sdk v0.35.0` 双 `Context` 隔离
- 实测官方 Linux x86_64 预编译包 `foxglove-v0.35.0-cpp-x86_64-unknown-linux-gnu.zip` 免 Rust、免 ROS2，在 `ENABLE_ASAN=ON` 下零报错零抑制。
- 隔离设计：
  - **Context 1（`FoxgloveLiveBridge`）**：`ws://127.0.0.1:8765`（`foxglove.sdk.v1`），实时将 SHM 遥测推送至 Foxglove Studio，0 磁盘 I/O。
  - **Context 2（`AsyncMcapBlackboxWriter`）**：后台独立落盘线程每次触发新建隔离 `Context`，Zstd 压缩写入 `.mcap.tmp` 后以 `renameat2(RENAME_NOREPLACE)` 原子发布为 `.mcap`，绝不阻塞热线程，也绝不产出半截损坏文件。

---

## 四、Stage 3 & Stage 4 全部真实实测基线汇总

> 实测环境：WSL2 Ubuntu 26.04.1 LTS (`6.18.58.1-microsoft-standard-WSL2`) · AMD Ryzen 9 8940HX · GCC 15.2.0 · CMake 4.2.3 · Valgrind 3.26.0

1. **单元测试与内存安全门禁**：`ENABLE_ASAN=ON`（ASan + UBSan），**9/9 CTest、79/79 GTest 用例 100% 通过**，零泄漏、零越界、零未定义行为。
2. **协议热路径优化（Release `-O3`，64B 负载；明确区分协议层与 50Hz 串口闭环）**：
   - **协议编解码 1000Hz 定频（5,000 帧）**：P50 `2,895 ns → 872 ns`（**-69.9%**），P99 `6,853 ns → 1,974 ns`（**-71.2%**），P99.9 `28,564 ns → 17,233 ns`；热路径 `operator new` `20,000 次 (1.18 MB) → 0 次 (0 B)`。
   - **协议热路径 Burst 满载（200,000 帧）**：P50 `2,104 ns → 360 ns`，P99 `2,405 ns → 711 ns`（**-70.4%**），极限吞吐 `460,644 → 2,564,985 帧/s`（**5.57x**），堆分配 `800,000 次 (47.2 MB) → 0 次`。
   - **Callgrind 真实火焰图（40,000 帧）**：总指令数 `Total Ir` `347,723,023 → 158,816,843`（**-54.33%**）；`operator new` (`160,801 → 0`)、`malloc` (`160,807 → 0`)、`std::vector` (`241,200 → 0`) 彻底清零。
3. **四方 Linux IPC 同台 PK（双进程 `fork()`，56B `TelemetrySample`，100,000 条 + 100,000 RTT）**：
   - **POSIX SHM + 无锁 SPSC RingBuffer（用户态自旋轮询）**：吞吐 **28,986,213 msg/s**，单向 P50 **0.100 µs** / P99 **0.131 µs**；对比内核阻塞唤醒的 `pipe`（1.72M msg/s, 单向 P50 23.93 µs）、`AF_UNIX`（0.83M msg/s, 22.13 µs）、`TCP 127.0.0.1`（0.67M msg/s, 109.68 µs）。
4. **百万帧高强度烤机 & 百万次 ASan Fuzz**：
   - Release `-O3` **1,000,000 帧**全链路循环（58.40 ms）稳定期 `VmRSS` 恒定 **4.395 MiB**（增量 **+0.000 MiB**，0 丢包/0 解析错）；ASan **100,000 帧**平稳无泄漏（验证高强度循环平稳性，不等同于数天真实板端拷机）。
   - `ENABLE_ASAN=ON` 固定种子 **1,000,000 次**（15.84 MB）5 类畸形报文 Fuzz（839.2 ms）：**0 崩溃 / 0 越界 / 0 UB / 0 泄漏**，畸形流后合法帧恢复率 **2,000/2,000（100.00%）**，ZeroAlloc 零填充即时回扫恢复率 **2,000/2,000（100.00%）**。
5. **1000Hz 真实进程资源占用（`mock_mcu_sim --rate 1000` + 触发 ESTOP 落盘 94,510 字节 `.mcap`）**：
   - `gateway_daemon`：稳态 RSS **5.062 MiB** / 落盘后峰值 VmHWM **5.078 MiB** / 单核 CPU **1.67%**。
   - `blackbox_recorder`：稳态 RSS **9.750 MiB** / 落盘后峰值 VmHWM **11.688 MiB** / 单核 CPU **1.33%**。
6. **100 轮 MITM 混沌实验（50Hz 串口闭环，全程 ASan，总耗时 40.50s）**：
   - 覆盖 `DROP` (15)、`BITFLIP` (20)、`STICKY` (15)、`FRAGMENT` (15)、`JITTER` (10)、`BLACKOUT` (15)、`FAKE_SOF` (10)，**100/100 通过（100.00%）**。
   - 1-bit 翻转共注入 **115 帧**，网关 CRC 精准拦截 **115 帧（100%）**。
   - 15 轮黑洞断联（380ms）实测 ESTOP 触发时延：**最小值 191.50 ms / 中位数 201.22 ms / 最大值 212.99 ms**（15 样本不单列 P99）；看门狗自动恢复 **15/15（100%）**，持租者显式安全复位 **15/15（100%）**；三业务进程退出码全 `0`。

---

## 五、Stage 5 规划：74 元 STM32 真实微缩机器人硬件闭环台架（`firmware_stm32/`）

> **核心价值**：不改 Linux 网关一行协议代码，直接把 `mock_mcu_sim` 替换为真实 STM32F103C8T6 + 真实传感器 + 真实执行器 + 物理硬急停台架，在面试现场或录屏中展示 **“物理按键一拍 → 蜂鸣器鸣响 + 舵机归中锁死 + OLED 显示 ESTOP + Foxglove 波形突变 + Linux 自动落盘 `.mcap`”** 的真实硬软闭环！

### 1. 74 元硬件套件 BOM
| 器件 | 作用 | 通信/接口 |
|---|---|---|
| **STM32F103C8T6 最小系统板** | 机器人底盘主控 MCU（72MHz Cortex-M3，64KB Flash / 20KB RAM） | SWD 烧录 |
| **CMSIS-DAP 仿真器** | 程序烧录与 GDB/OpenOCD 单步调试 | SWDIO / SWCLK |
| **USB 转 TTL 模块 (CH340/CP2102)** | 连接 WSL2 Linux `gateway_daemon`（115200 8N1） | USART1 |
| **MPU6050 6 轴 IMU** | 采集真实 Z 轴角速度 `gyro_z`（`angular_vel`）与倾角，实时上送到 Foxglove 波形 | I2C1 |
| **SG90 9g 微型舵机** | 执行网关下发的 `CMD_VEL` 指令（线速度映射舵机角度 0°~180°；ESTOP 立即归中 90° 锁死） | TIM2 50Hz PWM |
| **0.96 寸 I2C OLED (SSD1306)** | 实时显示链路状态（`OK/ESTOP`）、当前速度、角速度、CRC 错包数与心跳序号 | I2C1 (同总线不同地址) 或 I2C2 |
| **轻触物理按键** | 硬件级急停按键（下降沿 EXTI 中断，毫秒级锁死 PWM 并上报 `mcu_state=1`） | EXTI 外部中断 |
| **有源蜂鸣器模块** | 进入 `ESTOP` 或串口心跳超时时鸣响声光告警 | GPIO 推挽输出 |

### 2. STM32F103C8T6 引脚接线表（严格核对复用外设，零冲突）

| 外设模块 | 模块引脚 | STM32F103C8T6 引脚 | 硬件/电气注意事项 |
|---|---|---|---|
| **CMSIS-DAP** | `SWDIO` / `SWCLK` / `GND` / `3V3` | `PA13` / `PA14` / `GND` / `3.3V` | 仅调试供电，勿与外部 5V 反灌 |
| **USB-TTL** | `RXD` / `TXD` / `GND` | `PA9 (USART1_TX)` / `PA10 (USART1_RX)` / `GND` | **TX-RX 交叉接**，电平切 3.3V，必须共地 |
| **MPU6050 IMU** | `SCL` / `SDA` / `VCC` / `GND` | `PB6 (I2C1_SCL)` / `PB7 (I2C1_SDA)` / `3.3V` / `GND` | I2C 地址 `0x68`（`AD0` 悬空或接地） |
| **0.96" OLED (SSD1306)** | `SCL` / `SDA` / `VCC` / `GND` | `PB10 (I2C2_SCL)` / `PB11 (I2C2_SDA)` / `3.3V` / `GND` | **独立挂 I2C2 避免刷屏卡死 IMU 采样总线**（地址 `0x3C`） |
| **SG90 舵机** | `信号(橙)` / `VCC(红)` / `GND(棕)` | `PA0 (TIM2_CH1)` / `5V` / `GND` | **PWM 50Hz (ARR=19999, PSC=71, 脉宽 0.5~2.5ms)**；建议用 USB-TTL 的 `5V` 引脚供电且与 MCU **共地**，避免舵机堵转拉低 3.3V 导致 MCU 复位 |
| **物理急停按键** | 一端 / 另一端 | `PB0 (EXTI0)` / `GND` | 开启内部上拉 `GPIO_PULLUP`，下降沿触发 `EXTI0_IRQHandler`，加 20ms 软件消抖 |
| **有源蜂鸣器** | `I/O` / `VCC` / `GND` | `PB1 (GPIO_OUT)` / `3.3V` / `GND` | 低电平或高电平触发按模块实测极性配置宏 `BUZZER_ACTIVE_LOW` |

### 3. `firmware_stm32/` FreeRTOS 任务分工架构

```text
firmware_stm32/
├── Core/                     # STM32CubeMX / HAL 初始化 + FreeRTOS 配置
├── Drivers/                  # MPU6050(I2C1), SSD1306(I2C2), SG90(TIM2 PWM)
├── Protocol/                 # 复用与 Linux 完全一致的 0xAA 0x55 + CRC16 零堆分配帧协议
└── Tasks/
    ├── task_uart_proto.c     # [高优先级 4] USART1 DMA+空闲中断收帧 -> 解析 CMD_VEL/CMD_ESTOP -> 回 ACK + 50Hz 发 TELEMETRY
    ├── task_control_sg90.c   # [最高优先级 5] 100Hz 驱动 SG90 PWM；收到 EXTI 硬急停信号量或网关超时 200ms 立即归中 90° 锁死并喂 IWDG
    ├── task_imu_mpu6050.c    # [中优先级 3] 50Hz I2C1 读取 MPU6050 角速度 gyro_z(rad/s)，写入无锁共享状态供遥测上报 Foxglove
    └── task_oled_alarm.c     # [低优先级 2] 10Hz I2C2 刷新 OLED 状态（OK/ESTOP/Vel/Gyro/CRC）+ 驱动 PB1 蜂鸣器告警
```

- **物理按键触发 MCU 固件级急停链路**：按下 `PB0` → `EXTI0_IRQHandler` 内调用 `xSemaphoreGiveFromISR()` 立即唤醒 `Task_Control_SG90`（最高优先级）→ 舵机 PWM 归中锁死、蜂鸣器鸣响、标记 `mcu_state=1`（MCU 固件级急停锁存与舵机归中，区别于带独立继电器 / STO 断能回路的工业功能安全急停）→ 下一帧 50Hz `TELEMETRY` 上报至 Linux `gateway_daemon` → 自动触发 `blackbox_recorder` 冻结前 5s + 后 3s 真实 IMU 波形落盘 `.mcap`！

### 4. WSL2 `usbipd-win` 串口透传完整步骤

1. **Windows 管理员 PowerShell 安装并绑定 USB-TTL**：
   ```powershell
   winget install --interactive --exact dorssel.usbipd-win
   usbipd list                                 # 查找 CH340 / CP210x 的 BUSID，如 1-4
   usbipd bind --busid 1-4                     # 仅首次需要
   usbipd attach --wsl --busid 1-4             # 透传给 WSL2 Ubuntu 26.04
   ```
2. **WSL2 Ubuntu 26.04 验证并直连现成网关**：
   ```bash
   ls -l /dev/ttyUSB0                          # 确认设备节点出现（若无驱动检查内核 ch341/cp210x）
   sudo chmod 666 /dev/ttyUSB0                 # 或将当前用户加入 dialout 组
   # 直接启动已完工的 Linux 网关与黑匣子，零代码改动！
   ./build/gateway_daemon /dev/ttyUSB0 --port 18080 --shm /robolink_telemetry &
   ./build/blackbox_recorder --shm /robolink_telemetry --out-dir ./blackbox_out --ws-port 8765 &
   ```
3. **打开 Foxglove Studio**：连接 `ws://127.0.0.1:8765`，订阅 `/robolink/telemetry`，用手转动 MPU6050 即可实时看到真实角速度波形，按下物理按键即刻观测急停与 `.mcap` 黑匣子自动生成！

---

## 六、AI 双脑加速版：14 天极速冲刺计划

| 阶段 | 天数 | 核心目标 | 每日可交付成果 |
|---|---|---|---|
| **Phase A：Pro 代码落地** | **Day 1–3** | Stage 1–4 工程落地与量化实测（**当前已提前达成！**） | `RoboLink-Edge` 全量推送 GitHub，78/78 ASan 单测全绿，`benchmark_report.md` + `chaos_report.md` + 火焰图 + `README.md` 就绪 |
| **Phase B：源码消化 + 硬件台架** | **Day 4–5** | 逐模块精读 Stage 1–4 源码（带中文注释），能白板手画架构与状态机 | 讲透 `epoll ET + eventfd + timerfd + EPOLLOUT`、POSIX SHM `acquire/release` 与 `alignas(64)`、假 `0xAA 0x55` 回扫、对象池与预触发黑匣子 |
| **Phase B：源码消化 + 硬件台架** | **Day 6–7** | 74 元 STM32 套件接线、烧录 `firmware_stm32/`、WSL2 `usbipd` 联调 | 录一段 45 秒“物理拍急停 → 舵机锁死 + 蜂鸣器 + OLED + Foxglove 波形 + `.mcap` 回放”实拍演示视频 |
| **Phase C：八股与系统手撕** | **Day 8–10** | 嵌入式 Linux C++ 高频八股 + 专项深挖 | 吃透：C++17 智能指针/移动语义/内存对齐/原子内存序、Linux 虚拟内存/mmap/IPC/epoll 原理、UART/I2C/PWM/DMA/FreeRTOS 调度与优先级反转 |
| **Phase C：八股与系统手撕** | **Day 11–12** | 代码手撕 + 模拟面试压测 | 闭卷手撕：无锁 SPSC RingBuffer、CRC16 查表 + 帧解析状态机、线程池/对象池、高频 Hot100（链表/滑动窗口/二叉树/二分/LRU） |
| **Phase D：饱和投递与复盘** | **Day 13–14** | 定向投递 + 简历微调 + 首轮面试复盘 | 投递海康机器人、极智嘉、影石、乐鑫、石头、海柔、小米系统软件等 25–40 个精准岗位；每场面试记录追问点并迭代话术 |

---

## 七、双口径量化简历模板（可直接复制替换，全部数字均来自真实实测）

> 使用说明：按是否已完成 Stage 5 实机联调，二选一保留括号内的 `[真实 STM32+IMU+舵机硬件闭环 / 虚拟串口下位机]` 口径即可。

```markdown
### RoboLink-Edge Pro — 工业级嵌入式 Linux 机器人通信网关与预触发黑匣子（C++17 / Linux）
**GitHub**：https://github.com/soren-max/RoboLink-Edge  |  **技术栈**：C++17, Linux epoll/eventfd/timerfd/termios, POSIX SHM, libhv, Foxglove SDK (MCAP), CMake, GoogleTest, ASan/UBSan, Valgrind/Callgrind [, STM32F103 + FreeRTOS]

- **高可靠双向控制网关与安全仲裁**：基于单线程 `epoll (ET)` 统一驱动非阻塞串口（`termios` + `AsyncTxQueue` 动态 `EPOLLOUT` 背压 + `EPOLLHUP` 断线退避重连）、`timerfd` 20ms 看门狗与 `eventfd` 跨线程唤醒；集成 `libhv v1.3.4` 实现北向 HTTP REST / WebSocket 控制面，落地 **多客户端高优先级租约抢权** 与 **软件控制面安全仲裁 / 协议级 ESTOP 锁存与安全复位**，对接 `[STM32F103C8T6+MPU6050+SG90 FreeRTOS 实体台架（MCU 固件级急停锁存与舵机归中） / 双向虚拟串口下位机]` 实现指令闭环。
- **跨进程共享内存遥测与预触发黑匣子**：设计带 ABI v2 头部（`magic/version/ready` `acquire-release` 屏障）与 `alignas(64)` 防伪共享的 **POSIX SHM 跨进程共享内存 + 无锁 SPSC RingBuffer（消除传统 Socket IPC 的内核态数据拷贝与序列化开销）**；双进程 `fork()` 10 万条同台实测吞吐 **2,899 万 msg/s**、单向延迟 P50 **0.10 µs**（用户态自旋，对比内核阻塞 `pipe` 172 万 msg/s / 23.93 µs、`TCP` 67 万 msg/s / 109.68 µs）；开发独立黑匣子进程，稳态维持 5s 内存滚动窗（**0 磁盘 I/O**），触发 ESTOP 或 CRC 异常增量时自动冻结 **前 5s + 后 3s** 异步 Zstd 写 `.mcap` 并以 `renameat2` 原子发布，配合 `Foxglove SDK v0.35.0` 双 Context 隔离提供实时 WS 波形流。
- **热路径零堆分配优化与规模化压测**：重构 `std::vector` 协议解析路径为 **预分配 `FixedFramePool` 对象池 + 256 项 `constexpr` LUT 增量 CRC16 + 假 `0xAA 0x55` 栈内回扫重同步**；Release `-O3` 同台实测 **协议层 1000Hz 定频单帧 P99 延迟由 6,853 ns 降至 1,974 ns（-71.2%）**，**协议热路径 Burst 极限吞吐达 256 万帧/s（5.57x）**，热路径堆分配 **20,000 → 0 次**，Callgrind 指令数下降 **54.33%**；1000Hz 实测网关峰值常驻内存仅 **5.08 MiB**（CPU **1.67%**）、黑匣子 **11.69 MiB**（CPU **1.33%**）；100 万帧全链路循环烤机稳态 `VmRSS` 恒定 **4.395 MiB**（增量 **0.000 MiB**）。
- **串口 MITM 混沌工程与 ASan Fuzz 门禁**：自研单线程 `epoll` 双串口 MITM 故障注入器，在 **ASan + UBSan** 全开下执行 **50Hz 串口闭环 100 轮混沌测试 100% 通过**（1-bit 翻转 115 帧 CRC 拦截率 **100%**，15 轮黑洞 ESTOP 触发 **中位数 201.22 ms / 最大值 212.99 ms**，看门狗恢复与显式复位 **15/15**）；ASan + UBSan 下通过 **100 万次确定性畸形报文 Fuzz（0 崩溃 / 0 越界 / 0 泄漏，合法帧 100% 重同步恢复）**，累计 **79 个 GoogleTest** 全绿，配套 `systemd` 资源限额单元及嵌入式核心库（`protocol_core`/`hal_linux`/`ipc_core`）AArch64 交叉编译工具链。
```
