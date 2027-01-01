#include <future>
#include <gtest/gtest.h>
#include <sys/wait.h>  // waitpid
#include <unistd.h>    // fork, usleep, _exit
#include "shm_ring_buffer.hpp"

using namespace ipc_core;

// 用例 1：验证单进程下盘子空、塞满、再全端走的边界行为
TEST(SpscRingBufferTest, PushPopAndFullEmptyBoundary) {
    SpscRingBuffer<int, 4> rb;
    rb.init();

    int val = 0;
    EXPECT_FALSE(rb.pop(val));  // 刚初始化是空的，端不出东西

    // 连续塞 4 个刚好塞满
    EXPECT_TRUE(rb.push(10));
    EXPECT_TRUE(rb.push(20));
    EXPECT_TRUE(rb.push(30));
    EXPECT_TRUE(rb.push(40));
    EXPECT_FALSE(rb.push(50));  // 第 5 个塞不下，返回 false（不覆盖旧数据）
    EXPECT_EQ(rb.size(), 4u);

    // 先进先出（FIFO）依次端走
    ASSERT_TRUE(rb.pop(val)); EXPECT_EQ(val, 10);
    ASSERT_TRUE(rb.pop(val)); EXPECT_EQ(val, 20);
    ASSERT_TRUE(rb.pop(val)); EXPECT_EQ(val, 30);
    ASSERT_TRUE(rb.pop(val)); EXPECT_EQ(val, 40);
    EXPECT_FALSE(rb.pop(val));  // 又空了
}

// 用例 2：真实双进程（父进程写、子进程读）通过 POSIX 共享内存传输 10,000 条遥测数据
TEST(ShmChannelTest, CrossProcessTelemetry10kMessages) {
    // 加上当前进程 PID 命名，避免并行跑测试时名字撞车
    const std::string shm_name = "/robolink_test_" + std::to_string(::getpid());
    constexpr uint32_t kTotalMessages = 10000;

    // 父进程先建好共享内存“传菜窗口”（容量 256，故意比 10000 小，逼着它高速循环覆盖复用！）
    ShmChannel<TelemetrySample, 256> parent_chan(shm_name, /*is_creator=*/true);

    // fork() 生出一个独立的子进程，模拟另一个独立的黑匣子/监控程序
    pid_t pid = ::fork();
    ASSERT_GE(pid, 0) << "fork 失败";

    if (pid == 0) {
        // ====== 子进程（消费者）：只打开已有共享内存，疯狂端菜并逐条校验 ======
        ShmChannel<TelemetrySample, 256> child_chan(shm_name, /*is_creator=*/false);
        uint32_t expected_seq = 0;
        while (expected_seq < kTotalMessages) {
            TelemetrySample sample{};
            if (child_chan.buffer()->pop(sample)) {
                // 只要序号或内容有一丝错乱/撕裂，立刻异常退出报错
                if (sample.mcu_seq != expected_seq ||
                    sample.timestamp_ms != static_cast<uint64_t>(expected_seq) * 10) {
                    ::_exit(1);
                }
                ++expected_seq;
            }
        }
        // 子进程用 _exit(0) 干净退出（不干扰父进程的 GoogleTest 清理）
        ::_exit(0);
    } else {
        // ====== 父进程（生产者）：往共享内存狂写 10,000 条遥测数据 ======
        for (uint32_t i = 0; i < kTotalMessages; ++i) {
            TelemetrySample sample{};
            sample.timestamp_ms = static_cast<uint64_t>(i) * 10;
            sample.mcu_seq = i;
            sample.linear_vel = 1.5f;
            sample.angular_vel = 0.2f;
            sample.link_state = 0;

            // 如果盘子暂时满了，就稍等一微秒等子进程端走一点再放
            while (!parent_chan.buffer()->push(sample)) {
                ::usleep(1);
            }
        }

        // 等子进程跑完，检查它的退出码是不是 0（全对零丢包）
        int status = 0;
        ASSERT_EQ(::waitpid(pid, &status, 0), pid);
        ASSERT_TRUE(WIFEXITED(status));
        EXPECT_EQ(WEXITSTATUS(status), 0);
    }
}

namespace {
using Channel = ShmChannel<TelemetrySample, 2>;
using Layout = Channel::Layout;

// 独立映射检查发布屏障和版本拒绝路径，避免消费者读到半初始化或旧布局。
TEST(ShmChannelTest, PublishedV2) {
    const auto name = "/rg_header_" + std::to_string(getpid());
    Channel writer(name, true);
    int fd = shm_open(name.c_str(), O_RDWR, 0);
    ASSERT_GE(fd, 0);
    void* addr = mmap(nullptr, sizeof(Layout), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    ASSERT_NE(addr, MAP_FAILED);
    auto* header = static_cast<Layout*>(addr);
    EXPECT_EQ(header->ready.load(std::memory_order_acquire), 1u);
    EXPECT_EQ(header->magic, 0x524C494Eu);
    EXPECT_EQ(header->version, 2u);
    EXPECT_EQ(header->sample_size, 56u);
    EXPECT_EQ(header->capacity, 2u);
    header->ready.store(0);
    EXPECT_THROW(Channel(name, false, 0), std::runtime_error);
    header->version = 1;
    header->ready.store(1, std::memory_order_release);
    EXPECT_THROW(Channel(name, false, 0), std::runtime_error);
    header->ready.store(0);
    header->version = 2;
    header->ready.store(1, std::memory_order_release);
    munmap(addr, sizeof(Layout));

    // 用不同位宽的高位值检查字段错位和纳秒时间截断。
    Channel reader(name, false);
    TelemetrySample in{}, out{};
    in.wall_time_ns = 1700000000123456789ULL;
    in.mcu_seq = 0xFEDCBA98u;
    in.crc_error_count = 0xABCD1234u;
    ASSERT_TRUE(writer.push(in));
    ASSERT_TRUE(reader.buffer()->pop(out));
    EXPECT_EQ(out.wall_time_ns, in.wall_time_ns);
    EXPECT_EQ(out.mcu_seq, in.mcu_seq);
    EXPECT_EQ(out.crc_error_count, in.crc_error_count);
}

// 满载只丢新样本，跨映射核对每次计数和回绕后的先入先出顺序。
TEST(ShmChannelTest, SharedDropCount) {
    const auto name = "/rg_drop_" + std::to_string(getpid());
    Channel writer(name, true), reader(name, false);
    TelemetrySample s{};
    for (unsigned i = 1; i <= 5; ++i) {
        s.mcu_seq = i;
        EXPECT_EQ(writer.push(s), i <= 2);
        EXPECT_EQ(reader.drop_count(), i <= 2 ? 0u : i - 2);
    }
    ASSERT_TRUE(reader.buffer()->pop(s));
    EXPECT_EQ(s.mcu_seq, 1u);
    s.mcu_seq = 6;
    ASSERT_TRUE(writer.push(s));
    for (unsigned seq : {2u, 6u}) {
        ASSERT_TRUE(reader.buffer()->pop(s));
        EXPECT_EQ(s.mcu_seq, seq);
    }
    EXPECT_FALSE(reader.buffer()->pop(s));
    EXPECT_EQ(writer.drop_count(), 3u);
}

// 消费者先启动，检查缺失超时及生产者稍后上线时的自动重试。
TEST(ShmChannelTest, WaitForCreator) {
    const auto name = "/rg_wait_" + std::to_string(getpid());
    EXPECT_THROW(Channel(name, false, 5), std::runtime_error);
    auto pending = std::async(std::launch::async, [name] {
        return std::make_unique<Channel>(name, false, 2000);
    });
    EXPECT_EQ(pending.wait_for(std::chrono::milliseconds(30)), std::future_status::timeout);
    Channel writer(name, true);
    ASSERT_TRUE(writer.push({}));
    auto reader = pending.get();
    TelemetrySample sample{};
    EXPECT_TRUE(reader->buffer()->pop(sample));
}
}
