#include "fault_engine.hpp"
#include <gtest/gtest.h>
#include <bitset>

namespace {
using namespace fault_and_bench;
using Batch = FaultEngine::Chunks;

// 用生产编码器生成带校验的帧，虚拟毫秒时钟让边界断言不受线程调度影响。
const Bytes frame = protocol_core::encode_frame({1, 7, {1, 2, 3}});
void feed(FaultEngine& engine, uint64_t now = 0) {
    engine.on_mcu_bytes(frame.data(), frame.size(), now);
}

// 串口一次读取可能只有帧头，透传必须立即送出，统计则要等完整帧。
TEST(FaultEngine, Passthrough) {
    FaultEngine e;
    e.on_mcu_bytes(frame.data(), 1, 0);
    EXPECT_EQ(e.tick(0), Batch{{0xaa}});
    EXPECT_EQ(e.stats().frames_seen, 0u);
    e.on_mcu_bytes(frame.data()+1, frame.size()-1, 1);
    EXPECT_EQ(e.tick(1), Batch{Bytes(frame.begin()+1, frame.end())});
    EXPECT_EQ(e.stats().frames_seen, 1u);
    EXPECT_TRUE(e.flush_all().empty());
}

// 概率取端点消除运气因素，丢弃的帧不能同时记为转发。
TEST(FaultEngine, Drop) {
    FaultEngine e({FaultMode::kDrop, 1});
    feed(e);
    EXPECT_TRUE(e.flush_all().empty());
    EXPECT_EQ(e.stats().frames_dropped, 1u);
    EXPECT_EQ(e.stats().frames_forwarded, 0u);
}

// 异或后统计置位数，再交给真实拆包器，防止误把长度错误当成 CRC 拦截。
TEST(FaultEngine, Bitflip) {
    FaultEngine e({FaultMode::kBitflip, 1});
    for (int n = 0; n < 64; ++n) {
        feed(e);
        auto out = e.tick(0);
        ASSERT_EQ(out.size(), 1u);
        ASSERT_EQ(out.front().size(), frame.size());
        size_t bits = 0;
        for (size_t i = 0; i < frame.size(); ++i)
            bits += std::bitset<8>(frame[i] ^ out.front()[i]).count();
        EXPECT_EQ(bits, 1u);
        protocol_core::FrameParser parser;
        EXPECT_TRUE(parser.feed(out.front()).empty());
        EXPECT_EQ(parser.stats().crc_errors, 1u);
    }
    EXPECT_EQ(e.stats().frames_bitflipped, 64u);
}

// 三帧合为一次写入，计数单位仍然是帧。
TEST(FaultEngine, Sticky) {
    FaultEngine e({FaultMode::kSticky});
    Bytes all;
    for (int i = 0; i < 3; ++i) {
        EXPECT_TRUE(e.tick(0).empty());
        feed(e);
        all.insert(all.end(), frame.begin(), frame.end());
    }
    EXPECT_EQ(e.tick(0), Batch{all});
    EXPECT_EQ(e.stats().frames_sticky_flushed, 3u);
}

// 连续两帧共用发送时间线，避免相同截止时间导致字节交错。
TEST(FaultEngine, Fragment) {
    FaultEngine e({FaultMode::kFragment});
    feed(e);
    feed(e);
    for (size_t i = 0; i < frame.size()*2; ++i)
        EXPECT_EQ(e.tick(i), Batch{{frame[i % frame.size()]}});
    EXPECT_EQ(e.stats().frames_fragmented, 2u);
    EXPECT_EQ(e.pending_chunks(), 0u);
}

// 先查下限前无输出，再查上限处全部到齐，允许乱序到期。
TEST(FaultEngine, Jitter) {
    FaultConfig c{FaultMode::kJitter};
    FaultEngine e(c);
    for (int i = 0; i < 50; ++i) feed(e, 100);
    EXPECT_TRUE(e.tick(99+c.jitter_min_ms).empty());
    EXPECT_EQ(e.tick(100+c.jitter_max_ms).size(), 50u);
    EXPECT_EQ(e.stats().frames_jittered, 50u);
}

// 黑洞为左闭右开窗口，截止毫秒应直接放行。
TEST(FaultEngine, Blackout) {
    FaultEngine e({FaultMode::kBlackout}, 10);
    feed(e, 409);
    EXPECT_TRUE(e.tick(409).empty());
    feed(e, 410);
    EXPECT_EQ(e.tick(410), Batch{frame});
    EXPECT_EQ(e.config().mode, FaultMode::kPassthrough);
    EXPECT_EQ(e.stats().blackouts_triggered, 1u);
    EXPECT_EQ(e.stats().frames_dropped, 1u);
}

// 伪头长度越界后必须能重新同步到真帧。
TEST(FaultEngine, FakeSof) {
    FaultEngine e({FaultMode::kFakeSof, 1});
    feed(e);
    Bytes expected{0xaa, 0x55, 1, 0, 255, 255};
    expected.insert(expected.end(), frame.begin(), frame.end());
    auto out = e.tick(0);
    ASSERT_EQ(out, Batch{expected});
    protocol_core::FrameParser parser;
    EXPECT_EQ(parser.feed(out.front()).size(), 1u);
    EXPECT_EQ(e.stats().fake_sof_injected, 1u);
}

// 对比完整输出序列，保证现场问题能按种子重放。
TEST(FaultEngine, Seed) {
    FaultConfig c{FaultMode::kBitflip, 0.4};
    c.seed = 2027;
    FaultEngine a(c), b(c);
    for (int i = 0; i < 100; ++i) {
        feed(a);
        feed(b);
        EXPECT_EQ(a.tick(0), b.tick(0));
    }
    EXPECT_GT(a.stats().frames_bitflipped, 0u);
    EXPECT_LT(a.stats().frames_bitflipped, 100u);
}

// 上下行单独计量，清零计数器不应丢弃待发数据。
TEST(FaultEngine, Counters) {
    FaultEngine e;
    feed(e);
    e.on_gw_bytes(17);
    EXPECT_EQ(e.stats().mcu_to_gw_bytes, frame.size());
    EXPECT_EQ(e.stats().gw_to_mcu_bytes, 17u);
    EXPECT_EQ(e.stats().frames_forwarded, 1u);
    e.reset_stats();
    EXPECT_EQ(e.stats().frames_seen + e.stats().gw_to_mcu_bytes, 0u);
    EXPECT_EQ(e.flush_all(), Batch{frame});
}

// 退出时不足一组的粘包先发，半帧随后发，重复排空不能重复写串口。
TEST(FaultEngine, FlushTail) {
    FaultEngine e({FaultMode::kSticky});
    feed(e);
    e.on_mcu_bytes(frame.data(), 1, 0);
    EXPECT_EQ(e.flush_all(), (Batch{frame, {0xaa}}));
    EXPECT_TRUE(e.flush_all().empty());
}

// 切模式必须交还未到期数据，防止旧帧穿插到新场景。
TEST(FaultEngine, SwitchMode) {
    FaultEngine e({FaultMode::kJitter});
    feed(e);
    EXPECT_EQ(e.configure({}, 1), Batch{frame});
    EXPECT_TRUE(e.tick(100).empty());
}
}  // namespace
