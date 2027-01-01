#pragma once
#include "frame_codec.hpp"
#include "watchdog.hpp"
#include <optional>
#include <string>

namespace gateway_service {
using protocol_core::LinkState;

// 动作只描述要发送的负载，串口序号和写入时机由唯一的 I/O 线程决定。
struct ControlAction {
    protocol_core::FrameType type;
    protocol_core::CmdVel velocity{};
    protocol_core::CmdEstop estop{};
};

// 所有调用由事件循环串行执行。注入单调时间，单测可以精确覆盖租约到期边界。
class ControlArbiter {
public:
    bool acquire_lease(const std::string& id, int priority, uint64_t ttl_ms, uint64_t now_ms);
    bool renew_lease(const std::string& id, uint64_t ttl_ms, uint64_t now_ms);
    bool release_lease(const std::string& id, uint64_t now_ms);
    void tick(uint64_t now_ms, LinkState state);
    bool trigger_estop(const std::string& source, uint8_t reason, uint64_t now_ms);
    bool clear_estop(const std::string& id, LinkState state, uint64_t now_ms);
    bool submit_cmd_vel(const std::string& id, float linear, float angular,
                        LinkState state, uint64_t now_ms);

    bool estop_latched() const { return latched_; }
    const std::string& lease_owner() const { return owner_; }
    int priority() const { return priority_; }
    uint64_t expires_ms() const { return expires_; }
    protocol_core::CmdVel target() const { return target_; }
    // 每次 tick 或处理一条命令后立即取走动作，防止重复下发复位。
    std::optional<ControlAction> take_action();

private:
    bool owns(const std::string& id, uint64_t now) const;
    void revoke();
    std::string owner_;
    int priority_ = 0;
    uint64_t expires_ = 0;
    bool latched_ = false;
    LinkState previous_ = LinkState::OK;
    protocol_core::CmdVel target_{};
    std::optional<ControlAction> action_;
};
}  // namespace gateway_service
