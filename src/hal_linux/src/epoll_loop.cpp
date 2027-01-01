#include "epoll_loop.hpp"

#include <cerrno>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <system_error>
#include <cstring>
#include <stdexcept>
#include <sys/epoll.h>
#include <unistd.h>

namespace hal_linux {

EpollLoop::EpollLoop() {
    // EPOLL_CLOEXEC：防止后续 fork/exec 子进程意外继承这个 epoll 句柄
    epoll_fd_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd_ < 0) {
        throw std::runtime_error("epoll_create1 失败");
    }
}

EpollLoop::~EpollLoop() {
    if (epoll_fd_ >= 0) {
        ::close(epoll_fd_);
        epoll_fd_ = -1;
    }
}

void EpollLoop::add_fd_et(int fd) {
    add_fd(fd, EPOLLIN | EPOLLET);
}

// 统一处理注册失败，避免程序误以为内核已开始监听。
static void control(int ep, int op, int fd, uint32_t events) {
    epoll_event ev{};
    ev.events = events;
    ev.data.fd = fd;
    if (::epoll_ctl(ep, op, fd, &ev) < 0)
        throw std::system_error(errno, std::generic_category(), "epoll_ctl");
}

void EpollLoop::add_fd(int fd, uint32_t events) { control(epoll_fd_, EPOLL_CTL_ADD, fd, events); }
void EpollLoop::mod_fd(int fd, uint32_t events) { control(epoll_fd_, EPOLL_CTL_MOD, fd, events); }
void EpollLoop::del_fd(int fd) { control(epoll_fd_, EPOLL_CTL_DEL, fd, 0); }
void EpollLoop::remove_fd(int fd) { del_fd(fd); }

// 两种内核计数器都要求一次读满八字节。即使信号打断也要继续读到 EAGAIN。
static void drain_counter(int fd) {
    uint64_t count;
    for (;;) {
        if (::read(fd, &count, sizeof(count)) == sizeof(count)) continue;
        if (errno == EINTR) continue;
        if (errno == EAGAIN) return;
        throw std::system_error(errno, std::generic_category(), "读取内核计数器");
    }
}

EventFd::EventFd() : fd_(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)) {
    if (fd_ < 0) throw std::system_error(errno, std::generic_category(), "eventfd");
}
EventFd::~EventFd() { ::close(fd_); }
void EventFd::drain() const { drain_counter(fd_); }
void EventFd::notify() const {
    const uint64_t one = 1;
    while (::write(fd_, &one, sizeof(one)) < 0) {
        if (errno == EINTR) continue;
        if (errno == EAGAIN) return; // 计数已满意味着已有唤醒待处理
        throw std::system_error(errno, std::generic_category(), "通知事件循环");
    }
}

TimerFd::TimerFd() : fd_(::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC)) {
    if (fd_ < 0) throw std::system_error(errno, std::generic_category(), "timerfd");
}
TimerFd::~TimerFd() { ::close(fd_); }
void TimerFd::drain() const { drain_counter(fd_); }
void TimerFd::arm_periodic(uint32_t ms) {
    arm_periodic_ns(uint64_t(ms) * 1000000);
}
void TimerFd::arm_periodic_ns(uint64_t ns) {
    if (!ns) throw std::invalid_argument("定时周期必须为正");
    itimerspec spec{};
    // it_value 决定首次触发时间，留零会关闭定时器。
    spec.it_value = {static_cast<time_t>(ns / 1000000000), static_cast<long>(ns % 1000000000)};
    spec.it_interval = spec.it_value;
    if (::timerfd_settime(fd_, 0, &spec, nullptr) < 0)
        throw std::system_error(errno, std::generic_category(), "timerfd_settime");
}

int EpollLoop::wait_once(int timeout_ms, const std::function<void(int, uint32_t)>& callback) {
    constexpr int kMaxEvents = 16;
    struct epoll_event events[kMaxEvents];

    int n = 0;
    while (true) {
        n = ::epoll_wait(epoll_fd_, events, kMaxEvents, timeout_ms);
        if (n < 0 && errno == EINTR) {
            continue;  // 被信号打断，重新等
        }
        break;
    }

    if (n < 0) {
        throw std::runtime_error(std::string("epoll_wait 失败: ") + std::strerror(errno));
    }

    for (int i = 0; i < n; ++i) {
        callback(events[i].data.fd, events[i].events);
    }
    return n;
}

bool drain_nonblocking_fd(int fd, std::vector<uint8_t>& out) {
    uint8_t tmp[512];
    while (true) {
        const ssize_t n = ::read(fd, tmp, sizeof(tmp));
        if (n > 0) {
            // 读到一批字节，追加进输出缓冲区，继续循环看还有没有！
            out.insert(out.end(), tmp, tmp + n);
        } else if (n == 0) {
            // 对端已经关闭连接（EOF）
            return false;
        } else {
            if (errno == EINTR) {
                continue;  // 被信号打断，继续读
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                // 内核缓冲区已经彻底抽干，安全收工！
                return true;
            }
            // 其他真正出错（如 EIO：虚拟串口对端拔线断开）
            return false;
        }
    }
}

}  // namespace hal_linux
