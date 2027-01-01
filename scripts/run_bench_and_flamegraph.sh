#!/usr/bin/env bash
# 所有采样原件和服务日志都放在本轮独占目录，退出时只回收自己的子进程。
set -euo pipefail
cd "$(dirname "$0")/.."
root=$PWD
TMP=$(mktemp -d)
bin=$root/build_bench
bench=$bin/src/fault_and_bench/bench_protocol
shm=/robolink_bench_s3
pids=()
stop_services() {
    for pid in "${pids[@]}"; do kill "$pid" 2>/dev/null || true; done
    for pid in "${pids[@]}"; do wait "$pid" || true; done
    pids=()
}
cleanup() {
    local rc=$?
    stop_services
    if ((rc)); then tail -n 8 "$TMP"/*.log 2>/dev/null || true; fi
    rm -rf -- "$TMP"
}
trap cleanup EXIT
trap 'exit 130' INT TERM HUP
cmake -B build_bench -DCMAKE_BUILD_TYPE=Release -DENABLE_ASAN=OFF
cmake --build build_bench -j
"$bench" --mode all --hz 1000 --paced-count 5000 --burst-count 200000 --payload-bytes 64 --json "$TMP/bench_protocol.json"

# 切换工作目录，隔离第三方库默认日志。已有共享内存时拒绝接管。
cd "$TMP"
[[ ! -e /dev/shm$shm ]]
socat "pty,raw,echo=0,link=$TMP/gw" "pty,raw,echo=0,link=$TMP/mcu" >serial.log 2>&1 &
pids+=("$!")
for _ in {1..100}; do
    if [[ -c gw && -c mcu ]]; then break; fi
    sleep .03
done
[[ -c gw && -c mcu ]]
"$bin/gateway_daemon" "$TMP/gw" --port 18083 --shm "$shm" >gateway.log 2>&1 &
gateway=$!
pids+=("$gateway")
"$bin/mock_mcu_sim" "$TMP/mcu" --rate 1000 >mock.log 2>&1 &
pids+=("$!")
"$bin/blackbox_recorder" --shm "$shm" --out-dir "$TMP/out" --pre-ms 2000 --post-ms 1000 --ws-port 18766 >box.log 2>&1 &
box=$!
pids+=("$box")
for _ in {1..100}; do
    if grep -q "READY shm=$shm ws_port=18766" box.log; then break; fi
    sleep .05
done
grep -q "READY shm=$shm ws_port=18766" box.log
sleep 1
kill -0 "${pids[@]}"
python3 - "$gateway" "$box" <<'PY'
# 同时记录有效接收量，避免把空闲进程误报为高频负载。
import json, os, sys, time
from pathlib import Path
from urllib.request import build_opener, ProxyHandler, Request
http = build_opener(ProxyHandler({}))
api = "http://127.0.0.1:18083/api/v1/"
def received():
    with http.open(api+"status", timeout=2) as response:
        return json.load(response)["rx_total"]

def sample(pid):
    path = Path("/proc") / pid
    # 去掉可能包含空格的进程名，剩余字段从第三项开始。
    fields = (path/"stat").read_text().rsplit(")", 1)[1].split()
    stamp = time.monotonic()
    mem = {line.split(":")[0]: int(line.split()[1])/1024
           for line in (path/"status").read_text().splitlines()
           if line.startswith(("VmRSS:", "VmHWM:"))}
    return stamp, int(fields[11])+int(fields[12]), mem

jobs = dict(zip(("gateway_daemon","blackbox_recorder"), sys.argv[1:]))
start = received()
t = time.monotonic()
before = {name:sample(pid) for name,pid in jobs.items()}
time.sleep(3)
after = {name:sample(pid) for name,pid in jobs.items()}
delta = received()-start
wall = time.monotonic()-t
if not start or delta <= 0 or list(Path("out").glob("*.mcap")):
    raise RuntimeError("遥测未就绪或急停前已有落盘")
# 等待正式文件出现并校验首尾魔数，排除写到一半的文件。
with http.open(Request(api+"estop", b'{"client_id":"D","reason":7}',
                       {"Content-Type":"application/json"}), timeout=2) as response:
    response.read()
for _ in range(160):
    files = list(Path("out").glob("*.mcap"))
    if files:
        break
    time.sleep(.05)
file, = files
data = file.read_bytes()
if data[:8] != data[-8:] or data[:8] != b'\x89MCAP0\r\n':
    raise RuntimeError("MCAP 不完整")
rows = {}
for name,pid in jobs.items():
    a,x,_ = before[name]
    b,y,mem = after[name]
    rows[name] = dict(mem, final_hwm=sample(pid)[2]["VmHWM"], seconds=b-a,
                      cpu=(y-x)/os.sysconf("SC_CLK_TCK")/(b-a)*100)
Path("process_metrics.json").write_text(json.dumps(dict(rows=rows,rx=delta,wall=wall,size=len(data))))
PY
stop_services

# perf 有权限时额外采集原生栈；两条路径始终独立采集 Callgrind，避免把采样数当作 Ir。
for impl in baseline zero_alloc; do
    args=(--mode burst --impl "$impl" --burst-count 40000 --warmup 200)
    if command -v perf >/dev/null && perf record -g -o "$TMP/$impl.data" -- "$bench" "${args[@]}"; then
        perf report --stdio -i "$TMP/$impl.data" >"$impl.perf" || true
    fi
    valgrind --tool=callgrind --demangle=no --callgrind-out-file="$TMP/callgrind_$impl.out" \
        "$bench" "${args[@]}" --json "$TMP/$impl.json"
done
cd "$root"
python3 scripts/plot_bench_results.py "$TMP"
