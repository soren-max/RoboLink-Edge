#pragma once

#include <cstdint>
#include <functional>
#include <vector>
#include <sys/epoll.h>

namespace hal_linux {

// Linux epoll 事件循环封装（默认使用高性能 ET 边缘触发模式）
class EpollLoop {
public:
    EpollLoop();
    ~EpollLoop();

    EpollLoop(const EpollLoop&) = delete;
    EpollLoop& operator=(const EpollLoop&) = delete;

    // 把一个文件描述符（如串口 fd）挂到 epoll 上，开启 EPOLLIN | EPOLLET（边缘触发）
    void add_fd_et(int fd);

    // 发送遇到背压才订阅可写事件，避免电平触发时空队列反复唤醒。
    void add_fd(int fd, uint32_t events);
    void mod_fd(int fd, uint32_t events);
    void del_fd(int fd);
    // 兼容旧调用方
    void remove_fd(int fd);

    // 等待事件就绪（最多等 timeout_ms 毫秒），收到就绪事件后调用 callback(fd, events)
    // 返回本次触发的事件数量（0 表示超时）
    int wait_once(int timeout_ms, const std::function<void(int, uint32_t)>& callback);

private:
    int epoll_fd_ = -1;
};

// 计数器可以合并多次唤醒，实际命令保存在队列里。禁止复制以免重复关闭。
class EventFd {
public:
    EventFd();
    ~EventFd();
    EventFd(const EventFd&) = delete;
    EventFd& operator=(const EventFd&) = delete;
    int fd() const { return fd_; }
    void notify() const;
    void drain() const;
private:
    int fd_;
};

// 单调时钟不受校时影响，定时事件和串口共用一个等待点。
class TimerFd {
public:
    TimerFd();
    ~TimerFd();
    TimerFd(const TimerFd&) = delete;
    TimerFd& operator=(const TimerFd&) = delete;
    int fd() const { return fd_; }
    void arm_periodic(uint32_t interval_ms);
    // 频率无法整除 1000 时保留纳秒精度，例如 60 Hz。
    void arm_periodic_ns(uint64_t interval_ns);
    void drain() const;
private:
    int fd_;
};

// 【面试必考模板】epoll ET 模式标准读空函数：
// 一旦门铃响，必须 while(true) 一口气读到 EAGAIN 才停手，否则剩余数据会被饿死！
// 返回 true 表示正常读空，返回 false 表示对端关闭（EOF）或发生错误
bool drain_nonblocking_fd(int fd, std::vector<uint8_t>& out);

}  // namespace hal_linux
