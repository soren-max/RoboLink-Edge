#pragma once
#include "epoll_loop.hpp"
#include <atomic>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

namespace gateway_service {
enum class Operation { Acquire, Renew, Release, Velocity, Estop, Clear };

// 网络线程超时和串口线程取件之间用一次原子交换决定归属，避免超时后才执行旧速度。
struct Reply {
    std::atomic<bool> claimed{false};
    std::promise<int> result;
};
struct ControlCommand {
    Operation op{};
    std::string client_id;
    int priority = 0;
    uint32_t ttl_ms = 0;
    float linear = 0, angular = 0;
    uint8_t reason = 0;
    std::shared_ptr<Reply> reply = std::make_shared<Reply>();
};

// 多个生产者共享短临界区。互斥锁保证对象可见，eventfd 只负责唤醒。
template<class T>
class CommandQueue {
public:
    explicit CommandQueue(size_t capacity = 256) : capacity_(capacity) {}
    bool push_and_notify(T cmd, const hal_linux::EventFd& event) {
        {
            std::lock_guard<std::mutex> guard(lock_);
            if (queue_.size() >= capacity_) {
                ++drops_;
                return false;
            }
            queue_.push_back(std::move(cmd));
        }
        event.notify(); // 先入队再通知，避免消费者空醒后漏掉命令
        return true;
    }
    bool try_pop(T& cmd) {
        std::lock_guard<std::mutex> guard(lock_);
        if (queue_.empty()) return false;
        cmd = std::move(queue_.front());
        queue_.pop_front();
        return true;
    }
    uint64_t drop_count() const { return drops_.load(std::memory_order_relaxed); }
private:
    const size_t capacity_;
    std::mutex lock_;
    std::deque<T> queue_;
    std::atomic<uint64_t> drops_{0};
};
}  // namespace gateway_service
