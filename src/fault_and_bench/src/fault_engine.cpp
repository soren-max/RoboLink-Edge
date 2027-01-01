#include "fault_engine.hpp"
#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

namespace fault_and_bench {
using namespace protocol_core;

FaultEngine::FaultEngine(FaultConfig config, uint64_t now_ms) : random_(config.seed) {
    configure(config, now_ms);
}

FaultEngine::Chunks FaultEngine::configure(FaultConfig config, uint64_t now_ms) {
    // 先校验再改状态，拒绝 NaN、反向区间和永远凑不齐的空批次。
    if (!(config.rate >= 0 && config.rate <= 1) || !config.sticky_count ||
        config.jitter_min_ms > config.jitter_max_ms)
        throw std::invalid_argument("故障参数越界");
    auto tail = flush_all();
    if (config.seed != config_.seed) random_.seed(config.seed);
    config_ = config;
    next_byte_ = now_ms;
    if (config.mode == FaultMode::kBlackout) {
        ++stats_.blackouts_triggered;
        blackout_end_ = now_ms + config.blackout_duration_ms;
        expire(now_ms);
    }
    return tail;
}

// 用半开区间，恰好在截止时间到达的数据无需等下一次定时唤醒。
void FaultEngine::expire(uint64_t now_ms) {
    if (config_.mode == FaultMode::kBlackout && now_ms >= blackout_end_) {
        input_.clear(); // 断联期间收到的半帧不能在恢复后补发
        config_.mode = FaultMode::kPassthrough;
    }
}

void FaultEngine::schedule(Bytes bytes, uint64_t due_ms) {
    // 抖动可能让后帧先到期。相同期限按入队顺序发，拆包常走队尾快路径。
    ScheduledChunk chunk{due_ms, std::move(bytes)};
    if (pending_.empty() || pending_.back().due_ms <= due_ms) {
        pending_.push_back(std::move(chunk));
    } else {
        auto pos = std::upper_bound(pending_.begin(), pending_.end(), due_ms,
            [](uint64_t t, const ScheduledChunk& c) { return t < c.due_ms; });
        pending_.insert(pos, std::move(chunk));
    }
}

void FaultEngine::release_sticky(uint64_t now_ms) {
    if (!sticky_frames_) return;
    stats_.frames_sticky_flushed += sticky_frames_; // 计帧数，非 write 次数
    schedule(std::move(sticky_), now_ms);
    sticky_.clear();
    sticky_frames_ = 0;
}

void FaultEngine::process(Bytes frame, uint64_t now_ms) {
    ++stats_.frames_seen;
    const auto mode = config_.mode;
    auto hit = [&] { return std::bernoulli_distribution(config_.rate)(random_); };
    if (mode == FaultMode::kBlackout || (mode == FaultMode::kDrop && hit())) {
        ++stats_.frames_dropped;
        return;
    }
    ++stats_.frames_forwarded;
    switch (mode) {
    case FaultMode::kPassthrough:
        return; // 原始读块已整体排队，不能重复发送
    case FaultMode::kBitflip:
        if (hit()) {
            // 跳过六字节头，空载荷仍有两字节 CRC 可选，绝不重算校验码。
            auto i = std::uniform_int_distribution<size_t>(6, frame.size() - 1)(random_);
            auto bit = std::uniform_int_distribution<unsigned>(0, 7)(random_);
            frame[i] ^= (1u << bit);
            ++stats_.frames_bitflipped;
        }
        break;
    case FaultMode::kSticky:
        sticky_.insert(sticky_.end(), frame.begin(), frame.end());
        if (++sticky_frames_ == config_.sticky_count) release_sticky(now_ms);
        return;
    case FaultMode::kFragment:
        // 同一次 read 可能含多帧，下一帧必须接在上一帧末尾，避免字节交织。
        next_byte_ = std::max(next_byte_, now_ms);
        for (auto byte : frame) {
            schedule({byte}, next_byte_);
            next_byte_ += config_.fragment_delay_ms;
        }
        ++stats_.frames_fragmented;
        return;
    case FaultMode::kJitter:
        now_ms += std::uniform_int_distribution<uint32_t>(
            config_.jitter_min_ms, config_.jitter_max_ms)(random_);
        ++stats_.frames_jittered;
        break;
    case FaultMode::kFakeSof:
        if (hit()) {
            // 0xffff 超出协议上限，接收方应立即重新搜索紧随其后的真帧头。
            frame.insert(frame.begin(), {kSof1, kSof2, 1, 0, 0xff, 0xff});
            ++stats_.fake_sof_injected;
        }
        break;
    default:
        break;
    }
    schedule(std::move(frame), now_ms);
}

void FaultEngine::on_mcu_bytes(const uint8_t* data, size_t len, uint64_t now_ms) {
    expire(now_ms);
    if (!len) return;
    stats_.mcu_to_gw_bytes += len;
    const auto mode = config_.mode;
    if (mode == FaultMode::kPassthrough) schedule(Bytes(data, data + len), now_ms);
    input_.insert(input_.end(), data, data + len);

    // read 边界与协议无关。按小端长度切分，保留末尾单个 AA 和不完整帧。
    // 不经解码再编码，否则会吞掉链路上原本存在的坏 CRC。
    size_t pos = 0, noise = 0;
    auto forward_noise = [&] {
        if (noise == pos || mode == FaultMode::kPassthrough || mode == FaultMode::kBlackout) return;
        release_sticky(now_ms);
        schedule(Bytes(input_.begin() + noise, input_.begin() + pos),
                 mode == FaultMode::kFragment ? std::max(now_ms, next_byte_) : now_ms);
    };
    while (pos < input_.size()) {
        const auto* p = input_.data() + pos;
        const auto left = input_.size() - pos;
        if (p[0] != kSof1 || (left >= 2 && p[1] != kSof2)) {
            ++pos;
            continue;
        }
        if (left < 6) break;
        const size_t payload = p[4] | (unsigned(p[5]) << 8);
        if (payload > kMaxPayloadLen) {
            ++pos; // 只跳一个字节，防止漏掉重叠的真帧头
            continue;
        }
        if (left < payload + 8) break;
        forward_noise();
        process(Bytes(p, p + payload + 8), now_ms);
        pos += payload + 8;
        noise = pos;
    }
    forward_noise();
    input_.erase(input_.begin(), input_.begin() + pos);
}

FaultEngine::Chunks FaultEngine::take_due(uint64_t now_ms) {
    Chunks out;
    while (!pending_.empty() && pending_.front().due_ms <= now_ms) {
        out.push_back(std::move(pending_.front().bytes));
        pending_.pop_front();
    }
    return out;
}

FaultEngine::Chunks FaultEngine::tick(uint64_t now_ms) {
    expire(now_ms);
    return take_due(now_ms);
}

FaultEngine::Chunks FaultEngine::flush_all() {
    // 强制排空时保留原有定时顺序，粘包不足一组也要交付。
    constexpr auto last = std::numeric_limits<uint64_t>::max();
    release_sticky(last);
    if (!input_.empty() && config_.mode != FaultMode::kPassthrough &&
        config_.mode != FaultMode::kBlackout)
        schedule(std::move(input_), last);
    input_.clear();
    next_byte_ = 0;
    return take_due(last);
}

}  // namespace fault_and_bench
