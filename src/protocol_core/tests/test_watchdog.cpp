#include <gtest/gtest.h>
#include "watchdog.hpp"

using namespace protocol_core;

// 用例 1：心跳按时到达时，必须稳稳保持 OK，不误触发急停
TEST(WatchdogTest, StaysOkWhileHeartbeatsArrive) {
    Watchdog wd;
    wd.on_heartbeat(0);
    EXPECT_EQ(wd.tick(100), LinkState::OK);
    wd.on_heartbeat(150);
    EXPECT_EQ(wd.tick(300), LinkState::OK);
    EXPECT_EQ(wd.stats().estop_count, 0u);
}

// 用例 2：199ms 时还活着，一到 200ms 边界立刻触发 ESTOP
TEST(WatchdogTest, TriggersEstopOnTimeout) {
    WatchdogConfig cfg{200, 100, 2000, 3};
    Watchdog wd(cfg);
    wd.on_heartbeat(0);

    EXPECT_EQ(wd.tick(199), LinkState::OK);     // 差 1ms 还没超时
    EXPECT_EQ(wd.tick(200), LinkState::ESTOP);  // 正好超时，拍急停！
    EXPECT_TRUE(wd.is_estop());
    EXPECT_EQ(wd.stats().estop_count, 1u);
    EXPECT_EQ(wd.stats().current_backoff_ms, 100u);
}

// 用例 3：冷静期内忽略心跳；冷静期满后必须连续 3 次心跳才回 OK
TEST(WatchdogTest, IgnoresHeartbeatDuringBackoffThenRecovers) {
    WatchdogConfig cfg{200, 100, 2000, 3};
    Watchdog wd(cfg);
    wd.on_heartbeat(0);
    ASSERT_EQ(wd.tick(200), LinkState::ESTOP);  // t=200 急停，冷静期到 t=300

    wd.on_heartbeat(250);                       // 冷静期没到，不能放行
    EXPECT_EQ(wd.state(), LinkState::ESTOP);

    wd.on_heartbeat(300);                       // 第 1 次有效恢复心跳 -> 黄灯
    EXPECT_EQ(wd.state(), LinkState::RECOVERING);
    wd.on_heartbeat(320);                       // 第 2 次 -> 还在黄灯
    EXPECT_EQ(wd.state(), LinkState::RECOVERING);
    wd.on_heartbeat(340);                       // 第 3 次 -> 绿灯放行！
    EXPECT_EQ(wd.state(), LinkState::OK);
    EXPECT_EQ(wd.stats().recovery_count, 1u);
}

// 用例 4：反复断线时，冷静时间指数翻倍（100 -> 200 -> 封顶 300）
TEST(WatchdogTest, ExponentialBackoffOnRepeatedFailures) {
    WatchdogConfig cfg{200, 100, 300, 3};
    Watchdog wd(cfg);
    wd.on_heartbeat(0);

    // 第 1 次急停：冷静 100ms
    ASSERT_EQ(wd.tick(200), LinkState::ESTOP);
    EXPECT_EQ(wd.stats().current_backoff_ms, 100u);

    // 熬过 100ms 进黄灯，但只活了 1 下又断了 -> 第 2 次急停：冷静 200ms
    wd.on_heartbeat(300);
    ASSERT_EQ(wd.state(), LinkState::RECOVERING);
    ASSERT_EQ(wd.tick(500), LinkState::ESTOP);
    EXPECT_EQ(wd.stats().current_backoff_ms, 200u);

    // 第 3 次急停：本来该 400ms，但被 max_backoff_ms=300 封顶
    wd.on_heartbeat(700);
    ASSERT_EQ(wd.tick(900), LinkState::ESTOP);
    EXPECT_EQ(wd.stats().current_backoff_ms, 300u);
    EXPECT_EQ(wd.stats().estop_count, 3u);
}

// 用例 5：时钟意外倒退时（无符号防下溢），绝不能误触发急停
TEST(WatchdogTest, HandlesClockRollbackSafely) {
    Watchdog wd;
    wd.on_heartbeat(500);
    EXPECT_EQ(wd.tick(400), LinkState::OK);  // 传入更小的时间戳，依然安全
}
