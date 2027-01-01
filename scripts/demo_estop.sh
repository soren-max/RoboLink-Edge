#!/usr/bin/env bash
set -euo pipefail

cd ~/roboguard-bridge

# 先清理上次可能残留的 socat 进程，避免端口冲突
pkill -f "socat.*vserial_mcu" 2>/dev/null || true

# 1. 后台用 socat 造一根互联的虚拟串口线（一头接单片机，一头接网关）
socat -d -d pty,raw,echo=0,link=/tmp/vserial_mcu pty,raw,echo=0,link=/tmp/vserial_gw 2>/dev/null &
SOCAT_PID=$!
sleep 0.4

# 2. 启动机器人网关大脑（挂起 epoll 监听虚拟串口）
./build/gateway_daemon /tmp/vserial_gw &
GW_PID=$!
sleep 0.3

# 3. 启动模拟单片机（20Hz 持续发带 CRC16 的心跳帧）
./build/mock_mcu_sim /tmp/vserial_mcu &
MCU_PID=$!
sleep 1.2

# 4. 故障注入：强行杀掉单片机，模拟串口线被扯断！
echo ">>> 【故障注入】强行杀掉单片机，模拟串口拔线！ <<<"
kill "$MCU_PID" 2>/dev/null || true
wait "$MCU_PID" 2>/dev/null || true
sleep 0.8

# 5. 恢复测试：重新插回单片机，看网关熬过冷静期并连收 3 帧后自动恢复 OK！
echo ">>> 【恢复测试】重新插回单片机！ <<<"
./build/mock_mcu_sim /tmp/vserial_mcu &
MCU_PID=$!
sleep 1.0

# 6. 演习结束，干净收尾所有后台进程
echo ">>> 【演习结束】清理进程 <<<"
kill "$MCU_PID" "$GW_PID" "$SOCAT_PID" 2>/dev/null || true
wait 2>/dev/null || true
