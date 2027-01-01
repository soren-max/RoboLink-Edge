#include "watchdog.hpp"

#include <algorithm>  // std::min

namespace protocol_core {

Watchdog::Watchdog(WatchdogConfig cfg) : cfg_(cfg) {}

uint64_t Watchdog::compute_backoff_ms() const {
    // 指数退避算法：
    // 第 0 次失败：base (100ms)
    // 第 1 次失败：base * 2 (200ms)
    // 第 2 次失败：base * 4 (400ms) ... 直到被 max_backoff_ms 封顶
    uint64_t backoff = cfg_.base_backoff_ms;
    for (uint32_t i = 0; i < backoff_attempt_; ++i) {
        // 提前判断是否已经封顶，防止大数一直乘 2 导致 uint64 溢出
        if (backoff >= cfg_.max_backoff_ms) {
            return cfg_.max_backoff_ms;
        }
        backoff = std::min(backoff * 2, cfg_.max_backoff_ms);
    }
    return backoff;
}

void Watchdog::enter_estop(uint64_t now_ms) {
    state_ = LinkState::ESTOP;   // 立刻切红灯急停
    recovery_streak_ = 0;        // 之前攒的恢复连续次数清零
    ++stats_.estop_count;        // 统计急停 +1

    // 算好这次要冷静多久，并记下“解禁时刻”
    const uint64_t backoff = compute_backoff_ms();
    stats_.current_backoff_ms = backoff;
    next_retry_ms_ = now_ms + backoff;

    // 失败次数 +1（上限卡在 16，防止长时间断线时无意义累加）
    if (backoff_attempt_ < 16) {
        ++backoff_attempt_;
    }
}

void Watchdog::on_heartbeat(uint64_t now_ms) {
    // 第一次收到心跳，标记看门狗正式上岗
    if (!started_) {
        started_ = true;
    }
    // 刷新最近一次“听到呼吸”的时间
    last_heartbeat_ms_ = now_ms;

    // 情况 1：本来就是绿灯，记下时间就可以直接走了
    if (state_ == LinkState::OK) {
        return;
    }

    // 情况 2：目前在红灯急停状态
    if (state_ == LinkState::ESTOP) {
        // 【防抖关键】如果还没熬过冷静期，就算收到心跳也坚决不放行！
        if (now_ms < next_retry_ms_) {
            return;
        }
        // 冷静期熬过了，且收到了第一声心跳 -> 切到黄灯观察期，计数记为 1
        state_ = LinkState::RECOVERING;
        recovery_streak_ = 1;
    }
    // 情况 3：已经在黄灯观察期 -> 连续心跳次数 +1
    else if (state_ == LinkState::RECOVERING) {
        ++recovery_streak_;
    }

    // 检查是否攒够了连续 N 次心跳（默认 3 次）
    if (recovery_streak_ >= cfg_.recovery_heartbeats_needed) {
        state_ = LinkState::OK;         // 正式放回绿灯！
        backoff_attempt_ = 0;           // 退避惩罚清零（下次再断重新从 100ms 算）
        stats_.current_backoff_ms = 0;
        recovery_streak_ = 0;
        ++stats_.recovery_count;        // 恢复次数 +1
    }
}

LinkState Watchdog::tick(uint64_t now_ms) {
    // 如果开机后第一次调 tick 还没收过心跳，先以当前时间作为起跑线
    if (!started_) {
        started_ = true;
        last_heartbeat_ms_ = now_ms;
        return state_;
    }

    // 【防坑】计算距离上次心跳已经过了多久；
    // 如果外部时钟意外倒退（now_ms < last_heartbeat_ms_），按 0 处理，
    // 绝不能让无符号整数相减下溢变成一个天文数字，导致误急停！
    const uint64_t elapsed = (now_ms >= last_heartbeat_ms_)
                                 ? (now_ms - last_heartbeat_ms_)
                                 : 0;

    // 无论在绿灯还是黄灯观察期，只要超时没心跳，一律立刻打回红灯急停
    if (state_ == LinkState::OK || state_ == LinkState::RECOVERING) {
        if (elapsed >= cfg_.timeout_ms) {
            enter_estop(now_ms);
        }
    }
    return state_;
}

}  // namespace protocol_core
