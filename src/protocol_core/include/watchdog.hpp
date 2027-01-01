#pragma once

#include <cstdint>

namespace protocol_core {

// 机器人的链路健康状态（像红绿灯一样只有 3 种）
enum class LinkState {
    OK,          // 绿灯：心跳正常，允许控制电机运动
    ESTOP,       // 红灯：超时断联，已触发安全急停（禁止动）
    RECOVERING   // 黄灯：冷静期已过，正在观察心跳稳不稳，还没完全放行
};

// 看门狗的“脾气参数”（全部可配置，方便不同机器人微调）
struct WatchdogConfig {
    uint64_t timeout_ms = 200;               // 超过 200ms 没收到心跳，立刻拍急停
    uint64_t base_backoff_ms = 100;          // 第一次急停后，至少冷静 100ms 才允许尝试恢复
    uint64_t max_backoff_ms = 2000;          // 冷静时间最多翻倍到 2000ms 封顶，不能无限等下去
    uint32_t recovery_heartbeats_needed = 3; // 恢复时必须连续收到 3 次心跳才放绿灯（防止线接触不良一闪一闪）
};

// 统计面板：面试演示和压测报告时，用来证明“急停了多少次、恢复了多少次”
struct WatchdogStats {
    uint64_t estop_count = 0;        // 累计触发急停的次数
    uint64_t recovery_count = 0;     // 累计成功恢复到 OK 的次数
    uint64_t current_backoff_ms = 0; // 当前这次急停被罚站（冷静）了多少毫秒
};

class Watchdog {
public:
    // 同时支持类作用域和原有命名空间写法，避免两套状态枚举。
    using LinkState = protocol_core::LinkState;
    explicit Watchdog(WatchdogConfig cfg = {});

    // 收到一条合法心跳帧时调用
    // 【面试加分点】不在这里调系统时间/sleep，而是让外部把当前时间戳 now_ms 传进来，
    // 这样单元测试 0.01 秒就能模拟完几分钟的断线重连，不依赖真实时间！
    void on_heartbeat(uint64_t now_ms);

    // 定时检查有没有超时（比如主循环每 10ms 调一次），返回最新状态
    LinkState tick(uint64_t now_ms);

    // 只读查询接口
    LinkState state() const { return state_; }
    bool is_estop() const { return state_ == LinkState::ESTOP; }
    const WatchdogStats& stats() const { return stats_; }

private:
    // 内部工具：切换进急停状态，并算好下一次允许恢复的“解禁时间”
    void enter_estop(uint64_t now_ms);

    // 内部工具：计算指数退避时间（100 -> 200 -> 400 ... 封顶 max_backoff_ms）
    uint64_t compute_backoff_ms() const;

    WatchdogConfig cfg_;
    LinkState state_ = LinkState::OK;
    bool started_ = false;           // 是否已经开始计时（避免刚开机还没收包就误报超时）
    uint64_t last_heartbeat_ms_ = 0; // 上一次收到心跳的时间戳
    uint64_t next_retry_ms_ = 0;     // 冷静期结束的时间点（不到这个点，来心跳也不放行）
    uint32_t backoff_attempt_ = 0;   // 连续失败次数（用来算 2 的几次方退避）
    uint32_t recovery_streak_ = 0;   // 恢复期已经连续收到几次心跳
    WatchdogStats stats_{};
};

}  // namespace protocol_core
