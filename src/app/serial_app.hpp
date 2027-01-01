#pragma once
#include "epoll_loop.hpp"
#include "frame_codec.hpp"
#include "serial_port.hpp"
#include <charconv>
#include <csignal>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace serial_app {
// 信号处理器只设置标志，日志、释放共享内存和等待线程退出都留给普通代码。
inline volatile std::sig_atomic_t running = 1;
inline void stop(int) { running = 0; }
inline void install_signals() {
    struct sigaction action{};
    action.sa_handler = stop;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, nullptr) || sigaction(SIGTERM, &action, nullptr))
        throw std::runtime_error("注册退出信号失败");
}

// 两个应用共用严格整数解析，拒绝负数、溢出和尾随字符。
inline int positive(std::string_view value, int limit) {
    int number = 0;
    const auto end = value.data() + value.size();
    const auto result = std::from_chars(value.data(), end, number);
    if (result.ec != std::errc{} || result.ptr != end || number <= 0 || number > limit)
        throw std::invalid_argument("命令行数值超出范围");
    return number;
}

// 串口只归 epoll 线程所有。每次入队立即尝试发送，内核写满后才订阅可写边沿。
struct SerialEndpoint {
    hal_linux::EpollLoop loop;
    hal_linux::SerialPort serial;
    hal_linux::AsyncTxQueue tx;
    protocol_core::FrameParser parser;
    uint8_t sequence = 0;
    bool writable_interest = false;

    void open(const std::string& path, int baud) {
        serial.open(path, baud);
        loop.add_fd_et(serial.fd());
    }
    void disconnect() {
        loop.del_fd(serial.fd());
        serial.close();
        tx = hal_linux::AsyncTxQueue{}; // 旧连接的半帧不能在新连接上续发
        parser.reset();
        writable_interest = false;
    }
    void flush() {
        bool pending = tx.flush_to_fd(serial.fd());
        if (pending != writable_interest) {
            loop.mod_fd(serial.fd(), EPOLLIN | EPOLLET | (pending ? EPOLLOUT : 0u));
            writable_interest = pending;
        }
    }
    void send(protocol_core::FrameType type, protocol_core::Bytes payload) {
        auto bytes = protocol_core::encode_frame({static_cast<uint8_t>(type), sequence++, std::move(payload)});
        if (!tx.enqueue(bytes, type == protocol_core::FrameType::kCmdVel))
            throw std::runtime_error("串口发送队列已满");
        flush();
    }
};
}  // namespace serial_app
