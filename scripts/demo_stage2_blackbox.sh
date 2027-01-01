#!/usr/bin/env bash
# 用虚拟串口跑真实进程，覆盖先挂载等待、正常期静默和故障后异步落盘。
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
bin=$root/build
shm=/robolink_demo_s2
# 固定资源已占用时拒绝启动，避免网关重建别人的共享内存或误发急停。
[[ ! -e /dev/shm$shm ]] || { echo "共享内存已占用" >&2; exit 1; }
python3 - <<'PY'
import socket
for port in (18082, 18765):
    with socket.socket() as sock:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        sock.bind(("0.0.0.0", port))
PY
tmp=$(mktemp -d)
pids=()
cleanup() {
    local rc=$?
    # 先回收消费者，再停生产者和虚拟串口，避免拆链引入额外看门狗故障。
    for pid in "${pids[@]}"; do
        kill "$pid" 2>/dev/null || true
        wait "$pid" 2>/dev/null || true
    done
    if (( rc )); then tail -n 15 "$tmp"/*.log >&2 || true; fi
    if [[ -n ${gateway:-} ]]; then rm -f "/dev/shm$shm"; fi
    rm -rf -- "$tmp"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM HUP
cd "$tmp"
shopt -s nullglob
# 输出目录应由首次写盘创建，连临时文件也不应在正常期出现。
"$bin/blackbox_recorder" --shm "$shm" --out-dir "$tmp/out" \
    --pre-ms 1200 --post-ms 800 --ws-port 18765 >box.log 2>&1 &
box=$!
pids+=("$box")
socat "pty,raw,echo=0,link=$tmp/gw" "pty,raw,echo=0,link=$tmp/mcu" >serial.log 2>&1 &
serial=$!
pids+=("$serial")
for _ in {1..100}; do
    if [[ -c gw && -c mcu ]]; then break; fi
    sleep 0.02
done
sleep 0.1
[[ -c gw && -c mcu && ! -e /dev/shm$shm ]]
kill -0 "$box"
if grep -q READY box.log; then exit 1; fi
echo "黑匣子等待 SHM"
"$bin/gateway_daemon" "$tmp/gw" --port 18082 --shm "$shm" >gateway.log 2>&1 &
gateway=$!
pids=("$box" "$gateway" "$serial")
"$bin/mock_mcu_sim" "$tmp/mcu" --rate 50 >mcu.log 2>&1 &
pids=("$box" "$gateway" "$!" "$serial")

# 同时确认挂载和有效遥测，避免空跑 1.5 秒也能通过零文件断言。
api=http://127.0.0.1:18082/api/v1
http() { curl --noproxy '*' -fsS --max-time 2 "$@"; }
for _ in {1..100}; do
    if grep -q "READY shm=$shm ws_port=18765" box.log &&
       http "$api/status" | grep -Eq '"rx_total" *: *[1-9]'; then break; fi
    sleep 0.05
done
grep -q "READY shm=$shm ws_port=18765" box.log
http "$api/status" | grep -Eq '"rx_total" *: *[1-9]'
sleep 1.5
kill -0 "${pids[@]}"
files=(out/*.mcap)
[[ ${#files[@]} == 0 && ! -e out ]]
echo "正常期 1.5 秒，0 个 .mcap 文件"

# 只向本机演习网关发急停，等待最终文件改名完成，避免读取半写的临时文件。
http -H 'Content-Type: application/json' -d '{"client_id":"D","reason":7}' "$api/estop"
echo
for _ in {1..100}; do
    files=(out/*.mcap)
    if (( ${#files[@]} )); then break; fi
    sleep 0.05
done
[[ ${#files[@]} == 1 ]]
python3 "$root/scripts/verify_mcap.py" "${files[0]}" --min-messages 40 --expect-reason ESTOP
