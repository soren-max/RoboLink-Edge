#include "pretrigger_buffer.hpp"
#include <algorithm>

namespace blackbox_telemetry {
const char* reason_name(TriggerReason reason) {
    switch (reason) {
        case TriggerReason::ESTOP: return "ESTOP";
        case TriggerReason::CRC: return "CRC";
        case TriggerReason::MANUAL: return "MANUAL";
    }
    return "UNKNOWN";
}

// 提前分配环槽，平时只改下标，不申请堆内存，也不打开任何文件。
PreTriggerRecorder::PreTriggerRecorder(PreTriggerConfig config)
    : config_(config), ring_(config.max_pre_frames) {}

void PreTriggerRecorder::expire(uint64_t now) {
    // 保留左端点。先比较再做无符号减法，避免刚启动时窗口下界回绕。
    while (size_ && now >= ring_[head_].timestamp_ms &&
           now - ring_[head_].timestamp_ms > config_.pre_trigger_ms) {
        head_ = (head_ + 1) % ring_.size();
        --size_;
    }
}

void PreTriggerRecorder::start(TriggerReason reason, uint64_t now) {
    // 仅在触发边沿按时间顺序复制一次，后续环槽继续滚动，供下一次事件使用。
    active_.reset(new BlackboxDumpJob{reason, now, config_.pre_trigger_ms,
                                     config_.post_trigger_ms, size_, {}});
    active_->samples.reserve(size_ + 1024);
    for (size_t i = 0; i < size_; ++i)
        active_->samples.push_back(ring_[(head_ + i) % ring_.size()]);
}

DumpJob PreTriggerRecorder::finish(uint64_t now) {
    ready_ms_ = now + config_.cooldown_ms;
    return std::move(active_);
}

DumpJob PreTriggerRecorder::push(const Sample& sample) {
    const auto now = sample.timestamp_ms;
    last_ms_ = now;
    expire(now);
    // 稀疏采样可能直接跨过截止点，超时后的第一帧不能混入旧文件。
    DumpJob done;
    if (active_ && now > active_->trigger_ms + config_.post_trigger_ms)
        done = finish(active_->trigger_ms + config_.post_trigger_ms);

    // 冷却期也跟踪边沿。首次读到的累计错误只作基线，计数器清零不算新增。
    const bool stop = sample.link_state == 1 || sample.estop_latched == 1;
    const bool rising = stop && !estop_;
    const bool error = have_crc_ && sample.crc_error_count > crc_;
    estop_ = stop;
    crc_ = sample.crc_error_count;
    have_crc_ = true;
    if (!active_ && now >= ready_ms_ && (rising || error))
        start(rising ? TriggerReason::ESTOP : TriggerReason::CRC, now);

    if (active_) active_->samples.push_back(sample);
    // 环满时写指针恰好落在最旧槽位，覆盖后同步移动队首。
    if (!ring_.empty()) {
        ring_[(head_ + size_) % ring_.size()] = sample;
        if (size_ == ring_.size()) head_ = (head_ + 1) % ring_.size();
        else ++size_;
    }
    // 极端高频或时钟停滞时提前封存，限制单个任务占用，避免有界队列仍然耗尽内存。
    if (active_ && active_->post_frames() >= 65536) return finish(now);
    return done ? std::move(done) : tick(now);
}

DumpJob PreTriggerRecorder::tick(uint64_t now) {
    expire(now);
    if (active_ && now >= active_->trigger_ms + config_.post_trigger_ms)
        return finish(active_->trigger_ms + config_.post_trigger_ms);
    return {};
}

DumpJob PreTriggerRecorder::manual_trigger(uint64_t now) {
    // 人工取证允许跳过自动冷却，但不能覆盖一个尚未完成的现场。
    expire(now);
    if (!active_) start(TriggerReason::MANUAL, now);
    return tick(now);
}

DumpJob PreTriggerRecorder::force_flush() {
    if (!active_) return {};
    return finish(std::max(last_ms_, active_->trigger_ms));
}
}  // namespace blackbox_telemetry
