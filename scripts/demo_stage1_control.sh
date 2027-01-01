#!/usr/bin/env bash
# 用独立串口、共享内存和回环端口演习闭环控制，避免误操作常驻网关。
set -euo pipefail
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
shm="/robolink_demo_s1_${tmp##*/}"
pids=()
cleanup() {
    # 只回收本次启动的子进程，断言失败或收到信号也不留下后台设备。
    for pid in "${pids[@]}"; do kill "$pid" 2>/dev/null || true; done
    for pid in "${pids[@]}"; do wait "$pid" 2>/dev/null || true; done
    rm -f "$tmp/mcu" "$tmp/gw" "/dev/shm$shm"
    rmdir "$tmp"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM HUP
port=$(python3 - <<'PY'
import socket
with socket.socket() as sock:
    sock.bind(("127.0.0.1", 0))
    print(sock.getsockname()[1])
PY
)
socat "pty,raw,echo=0,link=$tmp/mcu" "pty,raw,echo=0,link=$tmp/gw" &
pids+=("$!")
# 等待两端实际就绪，避免固定延时在慢机器上触发启动竞态。
for _ in {1..200}; do
    if [[ -c "$tmp/mcu" && -c "$tmp/gw" ]]; then break; fi
    sleep 0.01
done
[[ -c "$tmp/mcu" && -c "$tmp/gw" ]]
./build/mock_mcu_sim "$tmp/mcu" &
pids+=("$!")
./build/gateway_daemon "$tmp/gw" --port "$port" --shm "$shm" &
pids+=("$!")

python3 -I - "$port" <<'PY'
import http.client
import json
import math
import sys
import time

# 同时核对 HTTP 码与业务回包，避免把参数错误或服务不可用当作权限拒绝。
def request(path="status", client=None, expected=(200,), **fields):
    conn = http.client.HTTPConnection("127.0.0.1", int(sys.argv[1]), timeout=1)
    try:
        body = json.dumps(dict(client_id=client, **fields)) if client else None
        conn.request("POST" if client else "GET", "/api/v1/" + path, body,
                     {"Content-Type": "application/json"})
        response = conn.getresponse()
        data = json.load(response)
        code = response.status
        assert code in expected, (path, code, data)
        if client:
            assert data["status"] == code and data["ok"] is (code == 200), data
        return data
    finally:
        conn.close()

# 串口反馈和 HTTP 应答异步到达，限时轮询并在失败时打印最后快照。
def until(label, check):
    deadline = time.monotonic() + 3
    while time.monotonic() < deadline:
        try:
            last = request()
            if check(last):
                print("通过", label, flush=True)
                return last
        except ConnectionRefusedError as exc:
            last = exc
        time.sleep(0.02)
    raise RuntimeError((label, last))

def speeds(s, v, w):
    return all(math.isclose(s[prefix + axis + "_vel"], value, abs_tol=1e-6)
               for prefix in ("cmd_", "") for axis, value in (("linear", v), ("angular", w)))

# 必须是本次下发后的成功确认，旧 ACK 和单纯的网关目标值都不能证明 MCU 已执行。
def confirmed(s, before, kind):
    return s["ack_count"] > before and s["ack_type"] == kind and s["ack_status"] == 0

def drive(client, v, w):
    before = request()["ack_count"]
    request("cmd_vel", client, linear=v, angular=w)
    until(f"{client} 速度反馈与 ACK ({v}, {w})",
          lambda s: s["lease_owner"] == client and confirmed(s, before, 2)
          and s["mcu_state"] == 0 and not s["estop_latched"] and speeds(s, v, w))

until("心跳就绪", lambda s: s["watchdog_state"] == 0 and s["rx_total"] > 0)
request("lease/acquire", "A", priority=10, ttl_ms=30000)
drive("A", 0.8, 0.3)
request("lease/acquire", "B", (403, 409), priority=5, ttl_ms=30000)
assert request()["lease_owner"] == "A"
print("通过 B 抢权被拒")

# 等待接管停车帧确认，再由 C 驱动，避免把抢权归零误认成急停生效。
before = request()["ack_count"]
request("lease/acquire", "C", priority=20, ttl_ms=30000)
until("C 接管并停车", lambda s: s["lease_owner"] == "C" and s["priority"] == 20
      and speeds(s, 0, 0) and confirmed(s, before, 2))
drive("C", 0.6, -0.2)

# 无租约也能急停。先查同步锁存，再等硬件状态与实测速度，防止只停在软件层。
before = request()["ack_count"]
request("estop", "D", reason=7)
assert request()["estop_latched"] is True
until("D 急停锁存及硬件停车", lambda s: s["estop_latched"] is True and s["mcu_state"] == 1
      and confirmed(s, before, 3) and speeds(s, 0, 0))
request("cmd_vel", "C", (403,), linear=1, angular=1)
s = request()
assert s["estop_latched"] and s["mcu_state"] == 1 and speeds(s, 0, 0), s
print("通过 急停期间拒绝运动")

# 复位不得恢复历史速度，必须由持有人重新发车。
request("estop/clear", "C")
until("C 复位并保持静止", lambda r: r["estop_latched"] is False and r["mcu_state"] == 0
      and confirmed(r, s["ack_count"], 3) and speeds(r, 0, 0))
drive("C", 0.4, 0.1)
PY
