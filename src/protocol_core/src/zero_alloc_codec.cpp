#include "zero_alloc_codec.hpp"

#include <algorithm>
#include <cstring>
#include <numeric>
#include <stdexcept>

namespace protocol_core {

FixedFramePool::FixedFramePool(size_t capacity) {
    // 先检查再分配，避免 64 位主机上的槽号截断为 32 位后重复借出。
    if (capacity > UINT32_MAX) throw std::length_error("frame pool capacity exceeds uint32_t");
    storage_.resize(capacity);
    free_indices_.resize(capacity);
    std::iota(free_indices_.begin(), free_indices_.end(), uint32_t{0});
}

PooledFrame FixedFramePool::acquire() noexcept {
    // 空闲栈占据 [used_, capacity)，只移动栈顶，不调用容器扩容函数。
    if (used_ == capacity()) {
        ++exhausted_;
        return {};
    }
    auto& slot = storage_[free_indices_[used_++]];
    peak_ = std::max(peak_, used_);
    slot.len = 0;  // 旧负载无效，不必每次清空整块内存。
    slot.type = slot.seq = 0;
    return {this, &slot};
}

void FixedFramePool::release(StaticFrame* frame) noexcept {
    // 连续数组内的指针差就是下标，允许消费者任意顺序归还。
    free_indices_[--used_] = static_cast<uint32_t>(frame - storage_.data());
}

void PooledFrame::reset() noexcept {
    if (frame_) pool_->release(frame_);
    frame_ = nullptr;
    pool_ = nullptr;
}

PooledFrame& PooledFrame::operator=(PooledFrame&& other) noexcept {
    // 先归还目标原有槽位，再清空源句柄，避免移动赋值时泄漏或重复归还。
    if (this != &other) {
        reset();
        pool_ = std::exchange(other.pool_, nullptr);
        frame_ = std::exchange(other.frame_, nullptr);
    }
    return *this;
}

size_t encode_frame_into(uint8_t type, uint8_t seq, const uint8_t* payload, uint16_t len,
                         uint8_t* out_buf, size_t out_cap) noexcept {
    const size_t total = 8u + len;
    if (len > kMaxPayloadLen || !out_buf || out_cap < total || (len && !payload)) return 0;

    // 逐字节写小端字段，避免 ARM 上未对齐的 16 位访问。
    out_buf[0] = kSof1;
    out_buf[1] = kSof2;
    out_buf[2] = type;
    out_buf[3] = seq;
    out_buf[4] = static_cast<uint8_t>(len);
    out_buf[5] = static_cast<uint8_t>(len >> 8);
    if (len) std::memcpy(out_buf + 6, payload, len);
    const auto crc = crc16_ccitt_lut(out_buf + 2, len + 4);
    out_buf[total - 2] = static_cast<uint8_t>(crc);
    out_buf[total - 1] = static_cast<uint8_t>(crc >> 8);
    return total;
}

size_t encode_frame_into(const StaticFrame& frame, uint8_t* out_buf, size_t out_cap) noexcept {
    return encode_frame_into(frame.type, frame.seq, frame.payload.data(), frame.len, out_buf, out_cap);
}

ZeroAllocFrameParser::Result ZeroAllocFrameParser::consume(uint8_t byte, bool replaying) noexcept {
    // 用已收字节数作为状态。连续 AA 时保留最后一个，回扫末尾的 AA 也可跨包。
    if (size_ < 2) {
        if (byte == kSof1) {
            raw_buf_[0] = byte;
            size_ = 1;
            recovered_ = replaying;
        } else if (size_ == 1 && byte == kSof2) {
            raw_buf_[size_++] = byte;
            running_crc_ = 0xFFFF;
        } else {
            reset();
        }
        return Result::more;
    }

    // 长度字段一齐就检查，保证后续写入最多到 kMaxFrameLen - 1。
    const size_t pos = size_++;
    raw_buf_[pos] = byte;
    if (pos < 6 || pos < 6u + frame_.len) {
        running_crc_ = crc16_ccitt_step(running_crc_, byte);
        if (pos == 5) {
            frame_.len = static_cast<uint16_t>(raw_buf_[4] | (byte << 8));
            if (frame_.len > kMaxPayloadLen) {
                ++stats_.invalid_len_errors;
                return Result::bad;
            }
        }
        return Result::more;
    }

    // 两个 CRC 字节自身不参与运算。失败时保留原始候选帧供上层回扫。
    if (pos == 6u + frame_.len) return Result::more;
    if (running_crc_ != (raw_buf_[pos - 1] | (byte << 8))) {
        ++stats_.crc_errors;
        return Result::bad;
    }

    // 只交付校验通过的负载；原始缓存可立即复用，无需构造校验临时向量。
    frame_.type = raw_buf_[2];
    frame_.seq = raw_buf_[3];
    std::memcpy(frame_.payload.data(), raw_buf_.data() + 6, frame_.len);
    ++stats_.valid_frames;
    if (recovered_) ++stats_.resync_recoveries;
    reset();
    return Result::valid;
}

}  // namespace protocol_core
