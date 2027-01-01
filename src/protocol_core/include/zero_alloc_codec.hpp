#pragma once

#include "frame_codec.hpp"
#include <array>
#include <utility>

namespace protocol_core {

// 线上固定开销为双字节帧头、类型、序号、两字节长度和两字节校验。
inline constexpr size_t kMaxFrameLen = 8 + kMaxPayloadLen;

// 编译期展开一个字节的八轮移位，板端用 512 字节只读表换取更少的分支。
inline constexpr auto kCrc16Table = [] {
    std::array<uint16_t, 256> table{};
    for (size_t i = 0; i < table.size(); ++i) {
        uint16_t crc = static_cast<uint16_t>(i << 8);
        for (int bit = 0; bit < 8; ++bit)
            crc = static_cast<uint16_t>((crc << 1) ^ ((crc & 0x8000) ? 0x1021 : 0));
        table[i] = crc;
    }
    return table;
}();

// 高字节先参与运算，分片边界只需保留上一次的余数。
constexpr uint16_t crc16_ccitt_step(uint16_t crc, uint8_t byte) noexcept {
    return static_cast<uint16_t>((crc << 8) ^ kCrc16Table[(crc >> 8) ^ byte]);
}

constexpr uint16_t crc16_ccitt_lut(const uint8_t* data, size_t len) noexcept {
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; ++i) crc = crc16_ccitt_step(crc, data[i]);
    return crc;  // 与旧协议一致，末尾不异或。
}

// 固定空间消除扩容抖动。只有前 len 字节有效，结构体填充不能直接发到串口。
struct StaticFrame {
    uint8_t type{0};
    uint8_t seq{0};
    uint16_t len{0};
    std::array<uint8_t, kMaxPayloadLen> payload{};
};

class FixedFramePool;

// 独占句柄随队列元素移动。空句柄表示池耗尽，解引用前先判空。
class PooledFrame {
public:
    PooledFrame() noexcept = default;
    ~PooledFrame() { reset(); }
    PooledFrame(const PooledFrame&) = delete;
    PooledFrame& operator=(const PooledFrame&) = delete;
    PooledFrame(PooledFrame&& other) noexcept { *this = std::move(other); }
    PooledFrame& operator=(PooledFrame&& other) noexcept;
    void reset() noexcept;
    StaticFrame* get() const noexcept { return frame_; }
    StaticFrame* operator->() const noexcept { return frame_; }
    StaticFrame& operator*() const noexcept { return *frame_; }
    explicit operator bool() const noexcept { return frame_ != nullptr; }

private:
    friend class FixedFramePool;
    PooledFrame(FixedFramePool* pool, StaticFrame* frame) noexcept : pool_(pool), frame_(frame) {}
    FixedFramePool* pool_ = nullptr;
    StaticFrame* frame_ = nullptr;
};

// 单线程池必须比所有句柄长寿。跨线程转交时，借还和统计读取需由外部同步。
// 禁止移动池本身，保证句柄内的池地址和槽位地址稳定。
class FixedFramePool {
public:
    explicit FixedFramePool(size_t capacity = 64);
    FixedFramePool(const FixedFramePool&) = delete;
    FixedFramePool& operator=(const FixedFramePool&) = delete;
    PooledFrame acquire() noexcept;
    size_t capacity() const noexcept { return storage_.size(); }
    size_t in_use() const noexcept { return used_; }
    size_t peak_in_use() const noexcept { return peak_; }
    uint64_t exhausted_count() const noexcept { return exhausted_; }

private:
    friend class PooledFrame;
    void release(StaticFrame* frame) noexcept;
    std::vector<StaticFrame> storage_;
    std::vector<uint32_t> free_indices_;
    size_t used_ = 0, peak_ = 0;
    uint64_t exhausted_ = 0;
};

// 输入输出区不重叠。长度越界、输出不足或必要指针为空时返回 0，不写半帧。
size_t encode_frame_into(uint8_t type, uint8_t seq, const uint8_t* payload, uint16_t len,
                         uint8_t* out_buf, size_t out_cap) noexcept;
size_t encode_frame_into(const StaticFrame& frame, uint8_t* out_buf, size_t out_cap) noexcept;

struct ZeroAllocParserStats {
    uint64_t valid_frames = 0;  // 通过校验即计数，池满丢弃另计。
    uint64_t crc_errors = 0;
    uint64_t invalid_len_errors = 0;
    uint64_t resync_recoveries = 0;  // 回扫发现首字节且最终校验成功的帧数。
    uint64_t pool_exhausted = 0;
};

class ZeroAllocFrameParser {
public:
    const ZeroAllocParserStats& stats() const noexcept { return stats_; }
    void reset() noexcept { size_ = 0; }  // 与旧版一样，只清半包，保留累计计数。

    // 模板直接调用回调，避免大捕获对象触发动态分配。引用仅在回调内有效，
    // 同一解析器不可重入。正常串口流量不需要复制到回扫栈。
    template <typename Callback>
    void feed(const uint8_t* data, size_t len, Callback&& cb) {
        if (!data) return;
        for (size_t i = 0; i < len; ++i) {
            const auto result = consume(data[i], false);
            if (result == Result::valid) cb(std::as_const(frame_));
            else if (result == Result::bad) replay(cb);
        }
    }

    // 池满时只丢当前帧，不阻塞串口读循环。下游可移动句柄延长帧的寿命。
    template <typename Callback>
    void feed_pooled(const uint8_t* data, size_t len, FixedFramePool& pool, Callback&& cb) {
        feed(data, len, [&](const StaticFrame& frame) {
            auto handle = pool.acquire();
            if (!handle) {
                ++stats_.pool_exhausted;
                return;
            }
            *handle = frame;
            cb(std::move(handle));
        });
    }

private:
    enum class Result { more, valid, bad };
    Result consume(uint8_t byte, bool replaying) noexcept;

    // 逆序压栈、正序重放。嵌套坏帧只放回刚弹出的字节减一，待处理量
    // 严格减少，最长不超过一帧。这样既保留后续字节，也避免递归耗尽线程栈。
    template <typename Callback>
    void replay(Callback& cb) {
        std::array<uint8_t, kMaxFrameLen> pending;
        size_t count = 0;
        bool retry;
        do {
            retry = false;
            for (size_t i = size_; i > 1; --i) pending[count++] = raw_buf_[i - 1];
            reset();
            while (count) {
                const auto result = consume(pending[--count], true);
                if (result == Result::bad) { retry = true; break; }
                if (result == Result::valid) cb(std::as_const(frame_));
            }
        } while (retry);
    }

    StaticFrame frame_{};
    std::array<uint8_t, kMaxFrameLen> raw_buf_{};
    size_t size_ = 0;
    uint16_t running_crc_ = 0xFFFF;
    bool recovered_ = false;
    ZeroAllocParserStats stats_{};
};

}  // namespace protocol_core
