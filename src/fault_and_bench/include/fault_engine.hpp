#pragma once

#include "frame_codec.hpp"
#include <cstddef>
#include <cstdint>
#include <deque>
#include <random>
#include <vector>

namespace fault_and_bench {

using protocol_core::Bytes;

// 只干扰 MCU 上行，下行急停和复位指令始终走独立的透明通道。
enum class FaultMode {
    kPassthrough, kDrop, kBitflip, kSticky, kFragment, kJitter, kBlackout, kFakeSof
};

struct FaultConfig {
    FaultMode mode = FaultMode::kPassthrough;
    double rate = 0.3;
    uint32_t sticky_count = 3;
    uint32_t fragment_delay_ms = 1;
    uint32_t jitter_min_ms = 5, jitter_max_ms = 30;
    uint32_t blackout_duration_ms = 400;
    uint32_t seed = 42;
};

// 字节按两侧入口计数，帧按上行完整帧计数。转发表示引擎接受转发，
// 包括仍在等待定时器的帧，不能据此推断物理串口已写完。
struct FaultStats {
    uint64_t mcu_to_gw_bytes = 0, gw_to_mcu_bytes = 0;
    uint64_t frames_seen = 0, frames_forwarded = 0, frames_dropped = 0;
    uint64_t frames_bitflipped = 0, frames_sticky_flushed = 0;
    uint64_t frames_fragmented = 0, frames_jittered = 0;
    uint64_t blackouts_triggered = 0, fake_sof_injected = 0;
};

struct ScheduledChunk {
    uint64_t due_ms;
    Bytes bytes;
};

// 时钟由调用者提供，单测可以直接跨过黑洞窗口，无需 sleep 或真实串口。
class FaultEngine {
public:
    using Chunks = std::vector<Bytes>;
    explicit FaultEngine(FaultConfig config = {}, uint64_t now_ms = 0);
    // 切换时返回上一场景的尾包，调用方立即发送，避免旧延迟包穿插新帧。
    Chunks configure(FaultConfig config, uint64_t now_ms);
    const FaultConfig& config() const { return config_; }
    const FaultStats& stats() const { return stats_; }
    void reset_stats() { stats_ = {}; }

    void on_mcu_bytes(const uint8_t* data, size_t len, uint64_t now_ms);
    void on_gw_bytes(size_t len) { stats_.gw_to_mcu_bytes += len; }
    Chunks tick(uint64_t now_ms);
    Chunks flush_all();
    size_t pending_chunks() const { return pending_.size(); }

private:
    void expire(uint64_t now_ms);
    void process(Bytes frame, uint64_t now_ms);
    void schedule(Bytes bytes, uint64_t due_ms);
    void release_sticky(uint64_t now_ms);
    Chunks take_due(uint64_t now_ms);

    FaultConfig config_;
    FaultStats stats_;
    std::mt19937 random_;
    uint64_t blackout_end_ = 0, next_byte_ = 0;
    // 透传时半帧也立即发出，保留副本只为跨 read 统计边界。
    Bytes input_, sticky_;
    uint32_t sticky_frames_ = 0;
    std::deque<ScheduledChunk> pending_;
};

}  // namespace fault_and_bench
