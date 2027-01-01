#pragma once

#include "shm_ring_buffer.hpp"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace blackbox_telemetry {
using Sample = ipc_core::TelemetrySample;

struct PreTriggerConfig {
    uint32_t pre_trigger_ms = 5000;
    uint32_t post_trigger_ms = 3000;
    uint32_t cooldown_ms = 2000;
    size_t max_pre_frames = 8192;
};

// 原因只允许固定枚举，避免外部字符串被当作文件路径的一部分。
enum class TriggerReason { ESTOP, CRC, MANUAL };
const char* reason_name(TriggerReason reason);

struct BlackboxDumpJob {
    TriggerReason reason;
    uint64_t trigger_ms;
    uint32_t pre_ms, post_ms;
    size_t pre_frames;
    // 触发帧算作第一帧后触发数据，手动触发或断流时后半段可以为空。
    std::vector<Sample> samples;
    size_t post_frames() const { return samples.size() - pre_frames; }
    uint64_t span_ms() const {
        return samples.empty() ? 0 : samples.back().timestamp_ms - samples.front().timestamp_ms;
    }
};

// 单一所有者移交不可变快照，避免排队时反复复制大块内存或引用已覆盖的环槽。
using DumpJob = std::unique_ptr<const BlackboxDumpJob>;

class PreTriggerRecorder {
public:
    enum class State { IDLE, POST_TRIGGER };
    explicit PreTriggerRecorder(PreTriggerConfig config = {});
    State state() const { return active_ ? State::POST_TRIGGER : State::IDLE; }

    // 所有时间都来自同一单调时钟。返回空指针代表本次没有完成的任务。
    DumpJob push(const Sample& sample);
    DumpJob tick(uint64_t now_ms);
    DumpJob manual_trigger(uint64_t now_ms);
    DumpJob force_flush();

private:
    void expire(uint64_t now);
    void start(TriggerReason reason, uint64_t now);
    DumpJob finish(uint64_t now);

    PreTriggerConfig config_;
    std::vector<Sample> ring_;
    size_t head_ = 0, size_ = 0;
    bool estop_ = false, have_crc_ = false;
    uint32_t crc_ = 0;
    uint64_t ready_ms_ = 0, last_ms_ = 0;
    std::unique_ptr<BlackboxDumpJob> active_;
};
}  // namespace blackbox_telemetry
