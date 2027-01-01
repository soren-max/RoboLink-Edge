#!/usr/bin/env bash
# ============================================================================
# 脚本功能：一键运行三组规模化工业基准（零造假），并自动生成图表与报告章节
# 包含：
#   1. 四方 Linux IPC 同台 PK（Release -O3，100,000 条消息 + 100,000 次 RTT）
#   2. 百万帧长稳烤机（Release 1,000,000 帧 + ASan/UBSan 100,000 帧双实测）
#   3. 百万次畸形报文 Fuzz 模糊测试（ENABLE_ASAN=ON，1,000,000 次确定性随机输入）
#   4. 自动绘制 docs/ipc_comparison.png 与 docs/soak_rss_curve.png，并更新 docs/benchmark_report.md
# ============================================================================
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT_DIR"

# 使用独立临时目录存放 JSON 中间产物，退出时自动清理，不污染仓库
TMP_DIR="$(mktemp -d /tmp/robolink_scale_bench.XXXXXX)"
cleanup() {
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT

echo "=== [1/5] 编译 Release (-O3) 与 ASan/UBSan 双构建目录 ==="
cmake -B build_bench -DCMAKE_BUILD_TYPE=Release -DENABLE_ASAN=OFF
cmake --build build_bench --target bench_ipc_compare soak_test -j

cmake -B build -DENABLE_ASAN=ON
cmake --build build --target soak_test test_fuzz_codec -j

echo "=== [2/5] 运行四方 Linux IPC 同台 PK (Release -O3, 100,000 msgs + 100,000 RTTs) ==="
./build_bench/src/fault_and_bench/bench_ipc_compare \
    --count 100000 \
    --rtt-count 100000 \
    --warmup 1000 \
    --json "$TMP_DIR/ipc.json"

echo "=== [3/5] 运行百万帧长稳烤机 (Release 1,000,000 帧 + ASan 100,000 帧) ==="
./build_bench/src/fault_and_bench/soak_test \
    --frames 1000000 \
    --sample-interval 100000 \
    --json "$TMP_DIR/soak_release.json"

./build/src/fault_and_bench/soak_test \
    --frames 100000 \
    --sample-interval 10000 \
    --json "$TMP_DIR/soak_asan.json"

echo "=== [4/5] 运行 1,000,000 次确定性 Fuzz 模糊测试 (ASan + UBSan) ==="
ROBOLINK_FUZZ_ITERS=1000000 \
ROBOLINK_FUZZ_JSON="$TMP_DIR/fuzz_asan_1m.json" \
    ./build/src/protocol_core/test_fuzz_codec

echo "=== [5/5] 生成对比图表并自动更新 docs/benchmark_report.md ==="
python3 scripts/plot_scale_benchmarks.py \
    --ipc-json "$TMP_DIR/ipc.json" \
    --soak-release-json "$TMP_DIR/soak_release.json" \
    --soak-asan-json "$TMP_DIR/soak_asan.json" \
    --fuzz-json "$TMP_DIR/fuzz_asan_1m.json" \
    --ipc-chart docs/ipc_comparison.png \
    --soak-chart docs/soak_rss_curve.png \
    --report docs/benchmark_report.md

echo "=== 规模化基准全部完成 ==="
