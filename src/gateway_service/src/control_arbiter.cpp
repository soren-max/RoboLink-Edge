#include "control_arbiter.hpp"
#include <algorithm>
#include <cmath>
#include <utility>

namespace gateway_service {
using protocol_core::FrameType;

bool ControlArbiter::owns(const std::string& id, uint64_t now) const {
    return !owner_.empty() && owner_ == id && now < expires_;
}

// 抢权、过期和主动释放共用归零路径，新租户不能继承旧租户的运动指令。
void ControlArbiter::revoke() {
    owner_.clear();
    priority_ = 0;
    expires_ = 0;
    if (target_.linear || target_.angular) {
        target_ = {};
        action_ = ControlAction{FrameType::kCmdVel};
    }
}

bool ControlArbiter::acquire_lease(const std::string& id, int priority, uint64_t ttl, uint64_t now) {
    if (id.empty() || !ttl || ttl > UINT64_MAX - now) return false;
    if (!owns(id, now)) {
        if (owns(owner_, now) && priority <= priority_) return false;
        revoke();
    }
    owner_ = id;
    priority_ = priority;
    expires_ = now + ttl;
    return true;
}

bool ControlArbiter::renew_lease(const std::string& id, uint64_t ttl, uint64_t now) {
    if (!owns(id, now) || !ttl || ttl > UINT64_MAX - now) return false;
    expires_ = now + ttl;
    return true;
}

bool ControlArbiter::release_lease(const std::string& id, uint64_t now) {
    if (!owns(id, now)) return false;
    revoke();
    return true;
}

void ControlArbiter::tick(uint64_t now, LinkState state) {
    if (!owner_.empty() && now >= expires_) revoke();
    // 只在进入超时状态的边沿触发，恢复链路不会自动解除硬件锁存。
    if (state == LinkState::ESTOP && previous_ != state) {
        trigger_estop("watchdog", 1, now);
    } else if (state != LinkState::OK && (target_.linear || target_.angular)) {
        target_ = {};
        action_ = ControlAction{FrameType::kCmdVel};
    }
    previous_ = state;
}

// 来源和时间保留给审计，急停路径故意不检查租约。
bool ControlArbiter::trigger_estop(const std::string&, uint8_t reason, uint64_t) {
    latched_ = true;
    target_ = {};
    action_ = ControlAction{FrameType::kCmdEstop, {}, {1, reason}};
    return true;
}

bool ControlArbiter::clear_estop(const std::string& id, LinkState state, uint64_t now) {
    if (state != LinkState::OK || !owns(id, now)) return false;
    latched_ = false;
    target_ = {};
    action_ = ControlAction{FrameType::kCmdEstop, {}, {0, 0}};
    return true;
}

bool ControlArbiter::submit_cmd_vel(const std::string& id, float linear, float angular,
                                    LinkState state, uint64_t now) {
    // NaN 会绕过普通大小比较，必须在限幅之前显式拒绝。
    if (latched_ || state != LinkState::OK || !owns(id, now) ||
        !std::isfinite(linear) || !std::isfinite(angular)) return false;
    target_ = {std::clamp(linear, -2.f, 2.f), std::clamp(angular, -3.14f, 3.14f)};
    action_ = ControlAction{FrameType::kCmdVel, target_};
    return true;
}

std::optional<ControlAction> ControlArbiter::take_action() {
    return std::exchange(action_, std::nullopt);
}
}  // namespace gateway_service
