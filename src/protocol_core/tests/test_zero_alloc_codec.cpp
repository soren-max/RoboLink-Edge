#include "zero_alloc_codec.hpp"
#include <gtest/gtest.h>
#include <numeric>

namespace {
using namespace protocol_core;

// 用旧实现作为独立参照，比较完整余数，覆盖每一位。
void check_crc(const Bytes& bytes) {
    uint16_t crc = 0xffff;
    for (auto byte : bytes) crc = crc16_ccitt_step(crc, byte);
    const auto expected = crc16_ccitt(bytes.data(), bytes.size());
    EXPECT_EQ(crc, expected);
    EXPECT_EQ(crc16_ccitt_lut(bytes.data(), bytes.size()), expected);
}
TEST(ZeroCodec, Empty) { check_crc({}); }
TEST(ZeroCodec, Single) {
    for (int i = 0; i < 256; ++i) check_crc({uint8_t(i)});
}
TEST(ZeroCodec, Full) {
    Bytes data(256);
    std::iota(data.begin(), data.end(), 0);
    check_crc(data);
}

// 每种合法长度都用刚好够大的缓冲区，逐字节核对线上格式。
TEST(ZeroCodec, Wire) {
    StaticFrame f{1, 9};
    std::iota(f.payload.begin(), f.payload.end(), 0);
    for (; f.len <= kMaxPayloadLen; ++f.len) {
        Bytes out(8 + f.len);
        EXPECT_EQ(encode_frame_into(f, out.data(), out.size()), out.size());
        EXPECT_EQ(out, encode_frame({1, 9, Bytes(f.payload.begin(), f.payload.begin()+f.len)}));
    }
}
// 拒绝时连帧头也不能写入。
TEST(ZeroCodec, ShortBuffer) {
    Bytes out(8, 42);
    EXPECT_EQ(encode_frame_into(StaticFrame{}, out.data(), 7), 0u);
    EXPECT_EQ(out, Bytes(8, 42));
}
TEST(ZeroCodec, Oversize) {
    Bytes out(265, 42);
    EXPECT_EQ(encode_frame_into(StaticFrame{1, 2, 257}, out.data(), out.size()), 0u);
    EXPECT_EQ(out, Bytes(265, 42));
}

// 统一检查交付次数、顺序和内容，避免仅凭统计值判定成功。
const Bytes wire = encode_frame({1, 7, {3, 4}});
ZeroAllocParserStats parse(const Bytes& data, bool split = false, unsigned count = 1) {
    ZeroAllocFrameParser parser;
    unsigned seen = 0;
    auto check = [&](const StaticFrame& f) {
        EXPECT_EQ(f.type, 1);
        EXPECT_EQ(f.seq, 7 + seen);
        ++seen;
        ASSERT_EQ(f.len, 2);
        EXPECT_EQ(f.payload[0], 3);
        EXPECT_EQ(f.payload[1], 4);
    };
    if (split) {
        for (auto b : data) parser.feed(&b, 1, check);
    } else parser.feed(data.data(), data.size(), check);
    EXPECT_EQ(seen, count);
    EXPECT_EQ(parser.stats().valid_frames, count);
    return parser.stats();
}
TEST(ZeroCodec, Joined) {
    Bytes data = wire;
    auto next = encode_frame({1, 8, {3, 4}});
    data.insert(data.end(), next.begin(), next.end());
    parse(data, false, 2);
}
TEST(ZeroCodec, Fragmented) { parse(wire, true); }
TEST(ZeroCodec, DoubleAA) {
    Bytes data{0xaa};
    data.insert(data.end(), wire.begin(), wire.end());
    parse(data);
}
TEST(ZeroCodec, InvalidLengthReplay) {
    // 真帧头被误读为假帧长度，只有回扫才能找回。
    Bytes data{0xaa, 0x55, 1, 2};
    data.insert(data.end(), wire.begin(), wire.end());
    auto stats = parse(data, true);
    EXPECT_EQ(stats.invalid_len_errors, 1u);
    EXPECT_GE(stats.resync_recoveries, 1u);
}
// 每层都把上一层完整包入负载，再翻转校验位，逼近单帧空间上限。
void nested(unsigned depth) {
    Bytes data = wire;
    for (unsigned i = 0; i < depth; ++i) {
        data = encode_frame({2, 3, data});
        data.back() ^= 1;
    }
    auto stats = parse(data);
    EXPECT_EQ(stats.crc_errors, depth);
    EXPECT_GE(stats.resync_recoveries, 1u);
}
TEST(ZeroCodec, BadCrcReplay) { nested(1); }
TEST(ZeroCodec, DeepReplay) { nested(31); }

// 显式归还可重复调用，离开作用域自动归还，峰值保留。
TEST(ZeroCodec, Lifetime) {
    FixedFramePool pool(2);
    {
        auto a = pool.acquire();
        auto b = pool.acquire();
        EXPECT_EQ(pool.in_use(), 2u);
        a.reset();
        a.reset();
        EXPECT_EQ(pool.in_use(), 1u);
    }
    EXPECT_EQ(pool.in_use(), 0u);
    EXPECT_EQ(pool.peak_in_use(), 2u);
}
TEST(ZeroCodec, Move) {
    FixedFramePool pool(2);
    auto a = pool.acquire();
    auto ptr = a.get();
    auto b = std::move(a);
    auto c = pool.acquire();
    c = std::move(b);  // 覆盖前须释放原槽位。
    EXPECT_FALSE(a);
    EXPECT_FALSE(b);
    EXPECT_EQ(c.get(), ptr);
    EXPECT_EQ(pool.in_use(), 1u);
}
TEST(ZeroCodec, Exhaustion) {
    FixedFramePool pool(1);
    auto a = pool.acquire();
    EXPECT_FALSE(pool.acquire());
    EXPECT_EQ(pool.exhausted_count(), 1u);
    a.reset();
    EXPECT_TRUE(pool.acquire());
}
TEST(ZeroCodec, Pooled) {
    // 模拟异步下游持有唯一槽位，确认只丢中间一帧。
    FixedFramePool pool(1);
    ZeroAllocFrameParser parser;
    PooledFrame held;
    int seen = 0;
    auto send = [&] {
        parser.feed_pooled(wire.data(), wire.size(), pool, [&](PooledFrame f) {
            held = std::move(f);
            ++seen;
        });
    };
    send();
    ASSERT_TRUE(held);
    EXPECT_EQ(held->payload[1], 4);
    send();
    EXPECT_EQ(seen, 1);
    held.reset();
    send();
    EXPECT_EQ(seen, 2);
    EXPECT_EQ(parser.stats().valid_frames, 3u);
    EXPECT_EQ(parser.stats().pool_exhausted, 1u);
    EXPECT_EQ(pool.exhausted_count(), 1u);
}
}  // 匿名命名空间
