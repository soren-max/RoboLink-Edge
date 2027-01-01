#include <fcntl.h>
#include <cerrno>
#include <stdexcept>
#include <gtest/gtest.h>
#include <pty.h>     // openpty（和 socat 底层用的一模一样的内核虚拟串口机制）
#include <unistd.h>
#include <vector>
#include "epoll_loop.hpp"
#include "serial_port.hpp"

using namespace hal_linux;

// 用例：测试 Raw 模式不会改坏 \n/\r/0x00 等二进制字节，且 epoll ET 能一口气读空 2000 字节
TEST(HalLinuxTest, SerialRawModeAndEpollEtDrain) {
    int master_fd = -1;
    int slave_fd = -1;
    char slave_name[128] = {0};

    // 1. 让内核凭空变出一对互联的虚拟串口（master 模拟单片机，slave 接我们的 SerialPort）
    ASSERT_EQ(::openpty(&master_fd, &slave_fd, slave_name, nullptr, nullptr), 0);

    SerialPort port;
    ASSERT_NO_THROW(port.open(slave_name, 115200));
    ::close(slave_fd);  // SerialPort 已经自己打开了 slave_name，把多余的句柄关掉

    // 2. 把串口挂到 epoll ET 事件循环上
    EpollLoop loop;
    ASSERT_NO_THROW(loop.add_fd_et(port.fd()));

    // 3. 构造 2000 字节“毒丸”二进制数据（故意包含 0x00, 0x0A(\n), 0x0D(\r), 0xAA, 0x55）
    // 如果 termios 没设对 Raw 模式，里面的 \n 会被偷偷改成 \r\n，测试就会立刻抓包！
    std::vector<uint8_t> tx(2000);
    for (size_t i = 0; i < tx.size(); ++i) {
        tx[i] = static_cast<uint8_t>(i & 0xFF);
    }

    // 4. 从单片机端（master_fd）把 2000 字节一口气发过去
    size_t sent = 0;
    while (sent < tx.size()) {
        ssize_t n = ::write(master_fd, tx.data() + sent, tx.size() - sent);
        ASSERT_GT(n, 0);
        sent += static_cast<size_t>(n);
    }

    // 5. 用 epoll ET 等门铃响，并一口气抽干直到收齐 2000 字节
    std::vector<uint8_t> rx;
    rx.reserve(tx.size());
    for (int round = 0; round < 10 && rx.size() < tx.size(); ++round) {
        int ready = loop.wait_once(200, [&](int fd, uint32_t /*events*/) {
            EXPECT_EQ(fd, port.fd());
            EXPECT_TRUE(drain_nonblocking_fd(fd, rx));
        });
        if (ready == 0) break;
    }

    // 6. 逐字节比对：2000 字节必须一字不差！
    EXPECT_EQ(rx, tx);

    ::close(master_fd);
}

// 使用有效伪串口隔离参数错误，避免设备不存在掩盖波特率校验。
TEST(HalLinuxTest, InvalidBaud) {
    int master, slave;
    char path[128]{};
    ASSERT_EQ(openpty(&master, &slave, path, nullptr, nullptr), 0);
    SerialPort port;
    EXPECT_THROW(port.open(path, 12345), std::invalid_argument);
    close(master);
    close(slave);
}

// 合并通知后必须读空计数器，否则水平触发会让事件循环空转。
TEST(HalLinuxTest, EventDrain) {
    EventFd event;
    EpollLoop loop;
    loop.add_fd(event.fd(), EPOLLIN);
    event.notify();
    event.notify();
    EXPECT_EQ(loop.wait_once(500, [&](int fd, uint32_t events) {
        EXPECT_EQ(fd, event.fd());
        EXPECT_TRUE(events & EPOLLIN);
        event.drain();
    }), 1);
    EXPECT_EQ(loop.wait_once(0, [](int, uint32_t) {}), 0);
}

// 连续等待两轮，防止误配为单次定时器导致巡检停止。
TEST(HalLinuxTest, PeriodicTimer) {
    TimerFd timer;
    EpollLoop loop;
    loop.add_fd_et(timer.fd());
    timer.arm_periodic(10);
    for (int i = 0; i < 2; ++i) {
        EXPECT_EQ(loop.wait_once(1000, [&](int fd, uint32_t events) {
            EXPECT_EQ(fd, timer.fd());
            EXPECT_TRUE(events & EPOLLIN);
            timer.drain();
        }), 1);
    }
}

// 填满非阻塞管道制造背压，验证写不动时保留旧帧，恢复后逐字节核对。
TEST(HalLinuxTest, TxBackpressure) {
    int p[2];
    ASSERT_EQ(pipe2(p, O_NONBLOCK), 0);
    std::vector<uint8_t> pad(4096);
    while (write(p[1], pad.data(), pad.size()) > 0) {}
    ASSERT_EQ(errno, EAGAIN);
    AsyncTxQueue q(3);
    ASSERT_TRUE(q.enqueue({1, 2, 3}));
    EXPECT_FALSE(q.enqueue({4}));
    EXPECT_TRUE(q.flush_to_fd(p[1]));
    EXPECT_TRUE(q.has_pending());
    while (read(p[0], pad.data(), pad.size()) > 0) {}
    EXPECT_FALSE(q.flush_to_fd(p[1]));
    EXPECT_FALSE(q.has_pending());
    std::vector<uint8_t> bytes;
    EXPECT_TRUE(drain_nonblocking_fd(p[0], bytes));
    EXPECT_EQ(bytes, (std::vector<uint8_t>{1, 2, 3}));
    close(p[0]);
    close(p[1]);
}

// 拔掉伪串口主端，断联不能误判成暂时没有数据。
TEST(HalLinuxTest, PtyHangup) {
    int master, slave;
    ASSERT_EQ(openpty(&master, &slave, nullptr, nullptr, nullptr), 0);
    ASSERT_EQ(fcntl(slave, F_SETFL, O_NONBLOCK), 0);
    EpollLoop loop;
    loop.add_fd_et(slave);
    close(master);
    EXPECT_EQ(loop.wait_once(500, [&](int fd, uint32_t events) {
        EXPECT_EQ(fd, slave);
        EXPECT_TRUE(events & EPOLLHUP);
        std::vector<uint8_t> bytes;
        EXPECT_FALSE(drain_nonblocking_fd(fd, bytes));
    }), 1);
    close(slave);
}
