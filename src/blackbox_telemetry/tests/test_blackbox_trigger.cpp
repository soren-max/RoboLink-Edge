#include "mcap_sink.hpp"
#include <gtest/gtest.h>
#include <cstdlib>
#include <filesystem>
#include <fstream>

namespace {
using namespace blackbox_telemetry;
using State = PreTriggerRecorder::State;
namespace fs = std::filesystem;

// 用可控的毫秒时钟造帧，避免线程调度抖动掩盖窗口差一帧的问题。
Sample frame(uint64_t ms, bool stop = false, uint32_t crc = 0) {
    Sample s{};
    s.timestamp_ms = ms;
    s.wall_time_ns = 1700000000000000000ULL + ms * 1000000ULL;
    s.estop_latched = stop;
    s.crc_error_count = crc;
    return s;
}

// 正常期只跑内存状态机，不接写盘器。最后手动取快照检查五秒左端点。
TEST(Blackbox, IdleWindow) {
    PreTriggerRecorder r;
    for (unsigned t = 0; t <= 15000; t += 100) {
        ASSERT_FALSE(r.push(frame(t)));
        ASSERT_EQ(r.state(), State::IDLE);
    }
    EXPECT_FALSE(r.force_flush());
    EXPECT_FALSE(r.manual_trigger(15000));
    auto j = r.force_flush();
    ASSERT_TRUE(j);
    ASSERT_EQ(j->pre_frames, 51u);
    EXPECT_EQ(j->samples.front().timestamp_ms, 10000u);
    EXPECT_EQ(j->span_ms(), 5000u);
}

// 同一毫秒灌入十万帧，让时间淘汰失效，单独验证容量和回绕顺序。
TEST(Blackbox, Capacity) {
    PreTriggerRecorder r({5000, 0, 0, 7});
    auto s = frame(1);
    for (; s.mcu_seq < 100000; ++s.mcu_seq) ASSERT_FALSE(r.push(s));
    auto j = r.manual_trigger(1);
    ASSERT_TRUE(j);
    ASSERT_EQ(j->samples.size(), 7u);
    for (unsigned i = 0; i < 7; ++i) EXPECT_EQ(j->samples[i].mcu_seq, 99993 + i);
}

// 环容量为零时不能取模，仍须保留触发帧。
TEST(Blackbox, ZeroCapacity) {
    PreTriggerRecorder r({100, 0, 0, 0});
    EXPECT_FALSE(r.push(frame(1)));
    auto j = r.push(frame(2, true));
    ASSERT_TRUE(j);
    EXPECT_EQ(j->pre_frames, 0u);
    EXPECT_EQ(j->post_frames(), 1u);
}

// 后续写入覆盖环槽也不能改变冻结现场，截止点上的帧归入后窗口。
TEST(Blackbox, FrozenWindow) {
    PreTriggerRecorder r({20, 20, 0, 2});
    EXPECT_FALSE(r.push(frame(10)));
    EXPECT_FALSE(r.push(frame(20)));
    EXPECT_FALSE(r.push(frame(30, true)));
    EXPECT_EQ(r.state(), State::POST_TRIGGER);
    EXPECT_FALSE(r.push(frame(40)));
    auto j = r.push(frame(50));
    ASSERT_TRUE(j);
    EXPECT_EQ(j->reason, TriggerReason::ESTOP);
    EXPECT_EQ(j->trigger_ms, 30u);
    ASSERT_EQ(j->pre_frames, 2u);
    ASSERT_EQ(j->post_frames(), 3u);
    EXPECT_EQ(j->samples[2].estop_latched, 1);
    EXPECT_EQ(j->span_ms(), 40u);
    EXPECT_EQ(r.state(), State::IDLE);
}

// 首次累计值、相等值和清零均非新增故障，防止重启误报。
TEST(Blackbox, CrcDelta) {
    PreTriggerRecorder r({100, 0, 0, 8});
    EXPECT_FALSE(r.push(frame(1, false, 7)));
    auto j = r.push(frame(2, false, 9));
    ASSERT_TRUE(j);
    EXPECT_EQ(j->reason, TriggerReason::CRC);
    EXPECT_FALSE(r.push(frame(3, false, 9)));
    EXPECT_FALSE(r.push(frame(4)));
    EXPECT_TRUE(r.push(frame(5, false, 1)));
}

// 链路急停与校验错误同帧时，故障原因应优先标记急停。
TEST(Blackbox, LinkStopPriority) {
    PreTriggerRecorder r({100, 0, 0, 8});
    EXPECT_FALSE(r.push(frame(1)));
    auto s = frame(2, false, 1);
    s.link_state = 1;
    auto j = r.push(s);
    ASSERT_TRUE(j);
    EXPECT_EQ(j->reason, TriggerReason::ESTOP);
}

// 冷却期内的边沿也要记住，否则持续高电平会在冷却结束时重复刷盘。
TEST(Blackbox, Cooldown) {
    PreTriggerRecorder r({100, 0, 10, 8});
    EXPECT_TRUE(r.push(frame(1, true)));
    EXPECT_FALSE(r.push(frame(2)));
    EXPECT_FALSE(r.push(frame(10, true)));
    EXPECT_FALSE(r.push(frame(11, true)));
    EXPECT_FALSE(r.push(frame(20, true)));
    EXPECT_FALSE(r.push(frame(21)));
    EXPECT_TRUE(r.push(frame(22, true)));
}

// 拔线后没有新帧，定时器必须准时且仅封存一次。
TEST(Blackbox, SilentDeadline) {
    PreTriggerRecorder r;
    EXPECT_FALSE(r.push(frame(1, true)));
    EXPECT_FALSE(r.tick(3000));
    auto j = r.tick(3001);
    ASSERT_TRUE(j);
    EXPECT_EQ(j->post_frames(), 1u);
    EXPECT_FALSE(r.tick(3002));
}

// 跨过截止时间才恢复通信，迟到帧不能污染旧现场。
TEST(Blackbox, LateSample) {
    PreTriggerRecorder r;
    EXPECT_FALSE(r.push(frame(1, true)));
    auto j = r.push(frame(3002));
    ASSERT_TRUE(j);
    ASSERT_EQ(j->samples.size(), 1u);
    EXPECT_EQ(j->samples.front().timestamp_ms, 1u);
}

// 退出时保存半截窗口，重复清理不能再交付同一任务。
TEST(Blackbox, EarlyShutdown) {
    PreTriggerRecorder r;
    EXPECT_FALSE(r.push(frame(1)));
    EXPECT_FALSE(r.push(frame(2, true)));
    EXPECT_FALSE(r.push(frame(3)));
    auto j = r.force_flush();
    ASSERT_TRUE(j);
    EXPECT_EQ(j->pre_frames, 1u);
    EXPECT_EQ(j->post_frames(), 2u);
    EXPECT_FALSE(r.force_flush());
}

// 真实异步落盘，用析构守卫覆盖断言提前返回路径，防止残留临时文件。
TEST(Blackbox, AsyncFile) {
    char dir[] = "/tmp/blackbox-test-XXXXXX";
    ASSERT_NE(::mkdtemp(dir), nullptr);
    struct Cleanup {
        fs::path path;
        ~Cleanup() {
            std::error_code ec;
            fs::remove_all(path, ec);
            EXPECT_FALSE(ec);
        }
    } cleanup{dir};
    PreTriggerRecorder r;
    EXPECT_FALSE(r.push(frame(1)));
    EXPECT_FALSE(r.push(frame(2, true)));
    AsyncMcapBlackboxWriter writer(dir);
    ASSERT_TRUE(writer.enqueue(r.force_flush()));
    writer.shutdown();  // 等工作线程排空，避免固定睡眠导致偶发失败。
    const auto stats = writer.stats();
    EXPECT_EQ(stats.completed_dumps, 1u);
    EXPECT_EQ(stats.failed_dumps, 0u);
    size_t count = 0;
    for (const auto& entry : fs::directory_iterator(dir)) {
        ++count;
        EXPECT_EQ(entry.path().extension(), ".mcap");
        EXPECT_EQ(entry.path(), stats.last_output_path);
    }
    ASSERT_EQ(count, 1u);
    // 同时检查尾魔数，避免只写了文件头的截断文件蒙混过关。
    std::ifstream file(stats.last_output_path, std::ios::binary);
    char bytes[8];
    for (auto offset : {0, -8}) {
        file.seekg(offset, offset ? std::ios::end : std::ios::beg);
        ASSERT_TRUE(file.read(bytes, 8));
        EXPECT_EQ(std::string(bytes, 8), "\x89MCAP0\r\n");
    }
}
}  // namespace
