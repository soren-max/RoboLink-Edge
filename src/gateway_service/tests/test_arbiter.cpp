#include <gtest/gtest.h>
#include "command_queue.hpp"
#include "control_arbiter.hpp"
#include <limits>
#include <set>
#include <thread>

namespace {
using namespace gateway_service;
using protocol_core::FrameType;
constexpr auto ok = LinkState::OK;

// 用虚拟毫秒精确控制到期边界，避免真实调度抖动改变测试结果。
class Lease : public testing::Test {
protected:
    ControlArbiter a;
    void SetUp() override { ASSERT_TRUE(a.acquire_lease("A", 10, 100, 0)); }
    void expect_stop() {
        EXPECT_EQ(a.target().linear, 0);
        EXPECT_EQ(a.target().angular, 0);
        auto cmd = a.take_action();
        ASSERT_TRUE(cmd);
        EXPECT_EQ(cmd->type, FrameType::kCmdVel);
        EXPECT_EQ(cmd->velocity.linear, 0);
        EXPECT_EQ(cmd->velocity.angular, 0);
    }
};

// 续期从当前时刻起算，释放时必须把停车帧送到硬件。
TEST_F(Lease, RenewAndRelease) {
    ASSERT_TRUE(a.renew_lease("A", 100, 90));
    EXPECT_EQ(a.expires_ms(), 190u);
    ASSERT_TRUE(a.submit_cmd_vel("A", 1, 1, ok, 101));
    ASSERT_TRUE(a.release_lease("A", 102));
    EXPECT_TRUE(a.lease_owner().empty());
    expect_stop();
}

// 非持有人不能延长或注销他人租约。
TEST_F(Lease, ForeignMutation) {
    EXPECT_FALSE(a.renew_lease("B", 500, 1));
    EXPECT_FALSE(a.release_lease("B", 2));
    EXPECT_EQ(a.expires_ms(), 100u);
    EXPECT_EQ(a.lease_owner(), "A");
}

// 时间加法回绕或零时长不能挤掉有效持有人。
TEST_F(Lease, InvalidDuration) {
    EXPECT_FALSE(a.acquire_lease("C", 20, 0, 1));
    EXPECT_FALSE(a.acquire_lease("C", 20, UINT64_MAX, 1));
    EXPECT_EQ(a.lease_owner(), "A");
}

// 高优先级接管时不能继承旧速度，旧客户端立即失权。
TEST_F(Lease, Preempt) {
    ASSERT_TRUE(a.submit_cmd_vel("A", 1, 1, ok, 1));
    ASSERT_TRUE(a.acquire_lease("C", 20, 100, 2));
    EXPECT_EQ(a.lease_owner(), "C");
    expect_stop();
    EXPECT_FALSE(a.submit_cmd_vel("A", 1, 1, ok, 3));
}

// 抢权必须严格大于原优先级，防止同级反复争抢。
TEST_F(Lease, LowerOrEqual) {
    EXPECT_FALSE(a.acquire_lease("B", 5, 200, 1));
    EXPECT_FALSE(a.acquire_lease("B", 10, 200, 2));
    EXPECT_EQ(a.lease_owner(), "A");
    EXPECT_EQ(a.expires_ms(), 100u);
}

// 到期当刻必须停车，原优先级不能继续阻挡新客户端。
TEST_F(Lease, Expiry) {
    ASSERT_TRUE(a.submit_cmd_vel("A", 1, 1, ok, 99));
    a.tick(100, ok);
    EXPECT_TRUE(a.lease_owner().empty());
    expect_stop();
    EXPECT_TRUE(a.acquire_lease("B", 1, 100, 100));
}

// 定时器尚未调度也不能让过期持有人续命或发车。
TEST_F(Lease, BeforeTick) {
    EXPECT_FALSE(a.renew_lease("A", 100, 100));
    EXPECT_FALSE(a.submit_cmd_vel("A", 1, 1, ok, 100));
    EXPECT_TRUE(a.acquire_lease("B", 1, 100, 100));
}

// 旁观者可急停，硬件锁存帧必须覆盖待发运动帧并保留原因码。
TEST_F(Lease, EmergencyOverride) {
    ASSERT_TRUE(a.submit_cmd_vel("A", 1, 1, ok, 1));
    ASSERT_TRUE(a.trigger_estop("D", 7, 2));
    EXPECT_TRUE(a.estop_latched());
    EXPECT_EQ(a.target().linear, 0);
    EXPECT_EQ(a.target().angular, 0);
    auto cmd = a.take_action();
    ASSERT_TRUE(cmd);
    EXPECT_EQ(cmd->type, FrameType::kCmdEstop);
    EXPECT_EQ(cmd->estop.active, 1);
    EXPECT_EQ(cmd->estop.reason, 7);
}

// 心跳恢复不能自行解锁，即便持有人也不能绕过急停。
TEST_F(Lease, WatchdogLatch) {
    a.tick(1, LinkState::ESTOP);
    a.tick(2, ok);
    EXPECT_TRUE(a.estop_latched());
    EXPECT_FALSE(a.submit_cmd_vel("A", 1, 1, ok, 3));
}

// 恢复中仍有掉线风险，两种异常链路都必须拒绝复位。
TEST_F(Lease, UnhealthyClear) {
    ASSERT_TRUE(a.trigger_estop("D", 1, 1));
    EXPECT_FALSE(a.clear_estop("A", LinkState::ESTOP, 2));
    EXPECT_FALSE(a.clear_estop("A", LinkState::RECOVERING, 3));
    EXPECT_TRUE(a.estop_latched());
}

// 触发急停不授予复位权，过期租约也不能复位。
TEST_F(Lease, UnauthorizedClear) {
    ASSERT_TRUE(a.trigger_estop("D", 1, 1));
    EXPECT_FALSE(a.clear_estop("D", ok, 2));
    EXPECT_FALSE(a.clear_estop("A", ok, 100));
    EXPECT_TRUE(a.estop_latched());
}

// 健康链路下由持有人显式复位，必须生成硬件解锁帧。
TEST_F(Lease, Clear) {
    ASSERT_TRUE(a.trigger_estop("D", 1, 1));
    ASSERT_TRUE(a.clear_estop("A", ok, 2));
    EXPECT_FALSE(a.estop_latched());
    auto cmd = a.take_action();
    ASSERT_TRUE(cmd);
    EXPECT_EQ(cmd->type, FrameType::kCmdEstop);
    EXPECT_EQ(cmd->estop.active, 0);
    EXPECT_TRUE(a.submit_cmd_vel("A", 1, 1, ok, 3));
}

// 两轴正负越界都检查实际下发值，避免只对快照限幅。
TEST_F(Lease, Clamp) {
    for (float sign : {-1.f, 1.f}) {
        ASSERT_TRUE(a.submit_cmd_vel("A", sign * 5, -sign * 6, ok, 1));
        auto cmd = a.take_action();
        ASSERT_TRUE(cmd);
        EXPECT_EQ(cmd->type, FrameType::kCmdVel);
        EXPECT_FLOAT_EQ(cmd->velocity.linear, sign * 2);
        EXPECT_FLOAT_EQ(cmd->velocity.angular, -sign * 3.14f);
    }
}

// 非有限数可能绕过普通比较，任何一轴异常都不能发帧。
TEST_F(Lease, NonFinite) {
    using F = std::numeric_limits<float>;
    for (float x : {F::quiet_NaN(), F::infinity(), -F::infinity()}) {
        EXPECT_FALSE(a.submit_cmd_vel("A", x, 0, ok, 1));
        EXPECT_FALSE(a.submit_cmd_vel("A", 0, x, ok, 1));
        EXPECT_FALSE(a.take_action());
    }
}

// 满队列丢新保旧，每次拒绝只计一次，腾出空间后能继续写。
TEST(CommandQueueTest, Full) {
    CommandQueue<int> q(1);
    hal_linux::EventFd event;
    ASSERT_TRUE(q.push_and_notify(1, event));
    EXPECT_FALSE(q.push_and_notify(2, event));
    EXPECT_FALSE(q.push_and_notify(3, event));
    EXPECT_EQ(q.drop_count(), 2u);
    int value;
    ASSERT_TRUE(q.try_pop(value));
    EXPECT_EQ(value, 1);
    EXPECT_TRUE(q.push_and_notify(4, event));
}

// 多生产者通知可能合并，边沿触发回调要取空队列，检查无重无漏。
TEST(CommandQueueTest, ConcurrentWakeup) {
    CommandQueue<int> q(256);
    hal_linux::EventFd event;
    hal_linux::EpollLoop loop;
    loop.add_fd_et(event.fd());
    std::vector<std::thread> workers;
    for (int i = 0; i < 4; ++i) {
        workers.emplace_back([&, i] {
            for (int j = 0; j < 64; ++j)
                EXPECT_TRUE(q.push_and_notify(i * 64 + j, event));
        });
    }
    for (auto& worker : workers) worker.join();
    std::set<int> seen;
    EXPECT_EQ(loop.wait_once(1000, [&](int fd, uint32_t events) {
        EXPECT_EQ(fd, event.fd());
        EXPECT_TRUE(events & EPOLLIN);
        event.drain();
        int value;
        while (q.try_pop(value)) EXPECT_TRUE(seen.insert(value).second);
    }), 1);
    EXPECT_EQ(seen.size(), 256u);
    EXPECT_EQ(q.drop_count(), 0u);
}
}
