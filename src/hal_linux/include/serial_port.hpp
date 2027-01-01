#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <deque>
#include <vector>
#include <sys/types.h>  // ssize_t

namespace hal_linux {

// Linux 原生非阻塞串口封装（RAII：对象销毁时自动关闭文件描述符，绝不泄漏 fd）
class SerialPort {
public:
    SerialPort() = default;
    ~SerialPort();

    // 禁止拷贝，避免两个对象同时持有并重复 close 同一个 fd
    SerialPort(const SerialPort&) = delete;
    SerialPort& operator=(const SerialPort&) = delete;

    // 打开并配置串口（例如 "/dev/ttyUSB0" 或虚拟串口 "/dev/pts/3"），默认 115200 8N1 原始模式
    void open(const std::string& device_path, int baudrate = 115200);

    // 关闭串口
    void close();

    // 单次写，遇背压返回零，只有系统调用被信号打断才重试。
    ssize_t write_some(const uint8_t* data, size_t len) const;

    // 尽量写完，遇 EAGAIN 返回已写长度，调用者必须保留剩余部分。
    size_t write_all(const uint8_t* data, size_t len) const;

    // 非阻塞读一次（没数据时会返回 -1 且 errno == EAGAIN）
    ssize_t read_some(uint8_t* buf, size_t max_len) const;

    int fd() const { return fd_; }
    bool is_open() const { return fd_ >= 0; }

private:
    int fd_ = -1;
};

// 单线程按整帧排队，字节预算限制内存。短写后用偏移续传，不能重发帧头。
class AsyncTxQueue {
public:
    explicit AsyncTxQueue(size_t capacity = 65536) : capacity_(capacity) {}
    // 普通帧保持 FIFO。可替换的连续速度目标只保留最新值，避免租约到期后重放旧速度。
    bool enqueue(const std::vector<uint8_t>& bytes, bool replaceable = false);
    bool flush_to_fd(int fd); // 返回 true 表示仍需监听 EPOLLOUT
    bool has_pending() const { return !frames_.empty(); }
    // 急停可以撤销未开始的旧命令，已写出帧头的帧必须先补齐。
    void discard_unsent();
private:
    size_t capacity_, used_ = 0, offset_ = 0;
    std::deque<std::vector<uint8_t>> frames_;
    bool tail_replaceable_ = false;
};

}  // namespace hal_linux
