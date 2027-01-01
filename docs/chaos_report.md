# RoboLink 串口混沌实测（100 轮）

2027-01-01T21:29:32+08:00 · Linux-6.18.58.1-microsoft-standard-WSL2-x86_64-with-glibc2.43 · Python 3.14.4

构建目录 `build`，总耗时 40.50 秒。通过 **100/100（100.00%）**，网关 CRC 拦截 **115** 帧。

## 拓扑与方法

`mock_mcu_sim (50 Hz) ↔ socat PTY ↔ serial_fault_injector (seed 2027) ↔ socat PTY ↔ gateway_daemon`

网关端口 18084，共享内存 `/robolink_chaos_s4`。单客户端持租，每轮清零注入统计，故障后切回透传并确认至少两个新心跳、链路正常且已解锁。

## 场景统计

|命令|轮次|通过|通过率|注入器计数项|累计增量|CRC 增量|
|---|---:|---:|---:|---|---:|---:|
|DROP 0.35|15|15|100.00%|`frames_dropped`|72|0|
|BITFLIP 0.4|20|20|100.00%|`frames_bitflipped`|115|115|
|STICKY 3|15|15|100.00%|`frames_sticky_flushed`|180|0|
|FRAGMENT 1|15|15|100.00%|`frames_fragmented`|209|0|
|JITTER 5 35|10|10|100.00%|`frames_jittered`|138|0|
|BLACKOUT 380|15|15|100.00%|`blackouts_triggered`|15|0|
|FAKE_SOF 0.5|10|10|100.00%|`fake_sof_injected`|65|0|

## 黑洞与安全复位

- 看门狗自动恢复 15/15（100.00%）
- 显式复位确认 15/15（100.00%）

ESTOP 触发时延（15 个样本，单位 ms；因样本量为 15，仅报告最小值、中位数与最大值，不单独标称 P99）

|最小值 (min)|中位数 (median)|最大值 (max)|
|---:|---:|---:|
|191.50|201.22|212.99|

从发送命令前到首次读到 watchdog_state=1，用单调时钟计时，包含 12 ms 轮询等待和 HTTP 开销。

先观察看门狗自动回到 0 且急停仍锁存（软件控制面安全仲裁与协议级急停锁存，区别于带独立继电器/STO 断能回路的工业功能安全急停），再由租约持有者 POST `/api/v1/estop/clear`，回读锁存与 MCU 状态。

## 退出与内存检测

逐个检查二进制 ASan、UBSan 符号，启用泄漏检测及遇错停止。

- `mock_mcu_sim` 退出码 0
- `gateway_daemon` 退出码 0
- `serial_fault_injector` 退出码 0

ASan / UBSan 门禁通过，未观察到崩溃、泄漏或未定义行为报告。

## 一键复现

在仓库根目录安装好 socat、binutils 和构建依赖后运行

```bash
cmake -B build -DENABLE_ASAN=ON && cmake --build build -j && python3 scripts/run_chaos_100.py --rounds 100 --build-dir build --report docs/chaos_report.md
```
