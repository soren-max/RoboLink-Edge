#include "serial_port.hpp"

#include <cerrno>
#include <cstring>
#include <fcntl.h>    // open, O_RDWR, O_NOCTTY, O_NONBLOCK
#include <stdexcept>
#include <termios.h>  // struct termios, cfmakeraw, tcgetattr, tcsetattr
#include <unistd.h>   // read, write, close

namespace hal_linux {

namespace {
// 把常用整数波特率转成 Linux termios 宏
speed_t to_baud_constant(int baudrate) {
    switch (baudrate) {
        case 9600:   return B9600;
        case 19200:  return B19200;
        case 38400:  return B38400;
        case 57600:  return B57600;
        case 115200: return B115200;
        case 230400: return B230400;
        case 460800: return B460800;
        case 921600: return B921600;
        default: throw std::invalid_argument("不支持的波特率");
    }
}
}  // namespace

SerialPort::~SerialPort() {
    close();
}

void SerialPort::open(const std::string& device_path, int baudrate) {
    close();

    const speed_t speed = to_baud_constant(baudrate);
    // O_RDWR     : 可读可写
    // O_NOCTTY   : 不让这个串口变成当前进程的控制终端（防止收到 Ctrl+C 字节把网关杀掉！）
    // O_NONBLOCK : 非阻塞模式，配合 epoll ET 铁律使用
    fd_ = ::open(device_path.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd_ < 0) {
        throw std::runtime_error("打开串口失败: " + device_path + " (" + std::strerror(errno) + ")");
    }

    struct termios tty {};
    if (::tcgetattr(fd_, &tty) != 0) {
        close();
        throw std::runtime_error("读取串口 termios 配置失败");
    }

    // 【核心】设为原始二进制模式（Raw Mode）：
    // 关闭回显、关闭回车换行自动转换、关闭特殊控制字符，保证二进制帧一字不差！
    ::cfmakeraw(&tty);

    // 设置收发波特率（默认 115200）
    if (::cfsetispeed(&tty, speed) || ::cfsetospeed(&tty, speed)) {
        close();
        throw std::runtime_error("设置波特率失败");
    }
    tty.c_cflag &= ~CRTSCTS; // 三线串口没有握手线，继承硬件流控可能一直发不出去

    // 标准 8N1：8 位数据位、无奇偶校验、1 位停止位
    tty.c_cflag |= (CLOCAL | CREAD);  // 忽略调制解调器状态线 + 开启接收器
    tty.c_cflag &= ~PARENB;           // 无奇偶校验
    tty.c_cflag &= ~CSTOPB;           // 1 位停止位
    tty.c_cflag &= ~CSIZE;
    tty.c_cflag |= CS8;               // 8 位数据位

    // 非阻塞读取参数：有数据立刻返回，不等待
    tty.c_cc[VMIN] = 1;  // 配 O_NONBLOCK：读空时返回 EAGAIN，而非 0
    tty.c_cc[VTIME] = 0;

    // 重连时丢弃旧会话残留，避免把旧指令当成当前帧。
    if (::tcsetattr(fd_, TCSANOW, &tty) != 0 || ::tcflush(fd_, TCIOFLUSH) != 0) {
        close();
        throw std::runtime_error("应用串口 termios 配置失败");
    }
}

void SerialPort::close() {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

// 串口和发送队列共用短写语义，真正断联时交给事件循环重连。
static ssize_t write_once(int fd, const uint8_t* data, size_t len) {
    for (;;) {
        ssize_t n = ::write(fd, data, len);
        if (n > 0 || !len) return n;
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        throw std::runtime_error("串口写入失败");
    }
}

ssize_t SerialPort::write_some(const uint8_t* data, size_t len) const {
    return write_once(fd_, data, len);
}

size_t SerialPort::write_all(const uint8_t* data, size_t len) const {
    size_t total = 0;
    while (total < len) {
        auto n = write_some(data + total, len - total);
        if (!n) break;
        total += n;
    }
    return total;
}

bool AsyncTxQueue::enqueue(const std::vector<uint8_t>& bytes, bool replaceable) {
    if (bytes.empty()) return true;
    // 若队尾已经部分写出，绝不能覆盖，否则接收方会拼出两条指令的混合帧。
    if (replaceable && tail_replaceable_ && frames_.size() > (offset_ ? 1u : 0u)) {
        const auto retained = used_ - frames_.back().size();
        if (bytes.size() > capacity_ - retained) return false;
        frames_.back() = bytes;
        used_ = retained + bytes.size();
        return true;
    }
    if (bytes.size() > capacity_ - used_) return false;
    frames_.push_back(bytes);
    tail_replaceable_ = replaceable;
    used_ += bytes.size();
    return true;
}

void AsyncTxQueue::discard_unsent() {
    while (frames_.size() > (offset_ ? 1u : 0u)) {
        used_ -= frames_.back().size();
        frames_.pop_back();
    }
}

bool AsyncTxQueue::flush_to_fd(int fd) {
    while (has_pending()) {
        const auto& bytes = frames_.front();
        auto n = write_once(fd, bytes.data() + offset_, bytes.size() - offset_);
        if (!n) return true;
        offset_ += n;
        if (offset_ == bytes.size()) {
            used_ -= bytes.size();
            frames_.pop_front();
            offset_ = 0;
        }
    }
    return false;
}

ssize_t SerialPort::read_some(uint8_t* buf, size_t max_len) const {
    return ::read(fd_, buf, max_len);
}

}  // namespace hal_linux
