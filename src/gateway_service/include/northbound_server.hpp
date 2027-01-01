#pragma once
#include "command_queue.hpp"
#include "shm_ring_buffer.hpp"

namespace gateway_service {
// 将遥测和租约放在同一份快照中，避免读到不同时间的速度和持有人。
struct GatewayStatus {
    ipc_core::TelemetrySample sample{};
    std::string owner;
    int priority = 0;
    uint64_t expires_ms = 0;
    uint8_t watchdog_state = 2;
    uint32_t ack_count = 0;
    uint8_t ack_type = 0, ack_seq = 0, ack_status = 0;
};
class GatewayStatusSnapshot {
public:
    void publish(const GatewayStatus& value) {
        std::lock_guard<std::mutex> guard(lock_);
        value_ = value;
    }
    GatewayStatus read() const {
        std::lock_guard<std::mutex> guard(lock_);
        return value_; // 返回副本，序列化和网络发送均在锁外完成
    }
private:
    mutable std::mutex lock_;
    GatewayStatus value_;
};

// 隐藏 libhv 类型，析构时先停网络线程，再销毁回调依赖的队列和快照。
class NorthboundServer {
public:
    NorthboundServer(int port, CommandQueue<ControlCommand>& queue,
                     hal_linux::EventFd& event, const GatewayStatusSnapshot& snapshot);
    ~NorthboundServer();
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}  // namespace gateway_service
