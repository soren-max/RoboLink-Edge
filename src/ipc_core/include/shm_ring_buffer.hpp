#pragma once

#include <atomic>
#include <chrono>
#include <thread>
#include <cerrno>
#include <sys/file.h>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>     // O_CREAT, O_RDWR
#include <new>         // placement new
#include <stdexcept>
#include <string>
#include <sys/mman.h>  // shm_open, mmap, munmap, shm_unlink
#include <sys/stat.h>  // 权限位 0666
#include <type_traits>
#include <unistd.h>    // ftruncate, close

namespace ipc_core {

// 机器人遥测数据包（固定大小、纯数据结构，不能包含 std::string/std::vector 等指针！）
// 【面试必考】为什么共享内存里不能放 std::string？
// 因为 std::string 内部存的是当前进程的堆内存地址，另一个进程拿到这个地址会直接段错误崩溃！
struct alignas(8) TelemetrySample {
    uint64_t timestamp_ms{0};     // 单调时钟用于计算间隔
    uint64_t wall_time_ns{0};     // 实时时钟用于黑匣子对时
    uint32_t mcu_seq{0};          // MCU 原始帧序号，允许回绕
    uint32_t rx_total{0};         // 网关累计有效收帧数
    float linear_vel{0}, angular_vel{0};         // 实测速度，单位 m/s 和 rad/s
    float cmd_linear_vel{0}, cmd_angular_vel{0}; // 仲裁后的目标速度
    uint32_t crc_error_count{0};  // 累计校验错误，便于检测增量
    uint32_t shm_drop_count{0};   // 共享内存满载丢弃计数
    uint8_t link_state{0};        // 0 正常，1 急停，2 恢复中
    uint8_t estop_latched{0};     // 手动或超时急停锁存
    uint8_t mcu_state{0};         // 下位机实际急停状态
    uint8_t reserved{0};
};
static_assert(std::is_trivially_copyable_v<TelemetrySample>);
static_assert(sizeof(TelemetrySample) == 56 && alignof(TelemetrySample) == 8);

// 单生产者-单消费者（SPSC）无锁环形缓冲区
// Capacity 必须是 2 的幂（如 1024），这样取余可以用极快的位运算 `idx & (Capacity - 1)` 代替除法 `%`
template <typename T, size_t Capacity>
class SpscRingBuffer {
    static_assert((Capacity & (Capacity - 1)) == 0 && Capacity >= 2,
                  "Capacity 必须是大于等于 2 的 2 的幂（例如 64, 1024）");
    static_assert(std::is_trivially_copyable_v<T>,
                  "放进共享内存的类型必须是纯数据（trivially copyable），不能含指针");
    static_assert(std::atomic<uint64_t>::is_always_lock_free,
                  "当前平台的 uint64_t 原子操作必须真正无锁");

public:
    static constexpr size_t kCapacity = Capacity;
    static constexpr size_t kMask = Capacity - 1;

    // 初始化读写指针（只在创建共享内存时调用一次）
    void init() {
        write_idx_.store(0, std::memory_order_relaxed);
        read_idx_.store(0, std::memory_order_relaxed);
    }

    // 【生产者调用】往旋转餐盘里放一道菜，盘子满就返回 false（绝不阻塞控制线程）
    bool push(const T& item) {
        // 只有生产者自己改 write_idx_，所以读自己用 relaxed（最快，不加多余屏障）
        const uint64_t w = write_idx_.load(std::memory_order_relaxed);
        // 读消费者改动的 read_idx_，用 acquire 确保能看到消费者已经端走旧菜
        const uint64_t r = read_idx_.load(std::memory_order_acquire);

        // 餐盘满判断：已写总数 - 已读总数 >= 容量
        if (w - r >= Capacity) {
            return false;
        }

        // 1. 先把菜稳稳摆进对应的格子
        slots_[w & kMask] = item;

        // 2. 再把写指针 +1 发布出去
        // 【面试高频】为什么用 memory_order_release？
        // 防止 CPU 乱序执行（先拨指针、后摆菜），保证消费者看到新指针时，菜一定已经摆完整，不会读到“半拉撕裂数据”！
        write_idx_.store(w + 1, std::memory_order_release);
        return true;
    }

    // 【消费者调用】从旋转餐盘里端一道菜，盘子空就返回 false
    bool pop(T& out) {
        // 只有消费者自己改 read_idx_，读自己用 relaxed
        const uint64_t r = read_idx_.load(std::memory_order_relaxed);
        // 读生产者发布的 write_idx_，用 acquire 与生产者的 release 配对，保证看到完整的菜
        const uint64_t w = write_idx_.load(std::memory_order_acquire);

        // 餐盘空判断：读写指针重合
        if (r == w) {
            return false;
        }

        // 1. 先把菜端走
        out = slots_[r & kMask];

        // 2. 再把读指针 +1 发布出去，告诉生产者这个格子空出来了
        read_idx_.store(r + 1, std::memory_order_release);
        return true;
    }

    // 当前盘子里还积压了多少条数据
    size_t size() const {
        const uint64_t w = write_idx_.load(std::memory_order_acquire);
        const uint64_t r = read_idx_.load(std::memory_order_acquire);
        return static_cast<size_t>(w - r);
    }

private:
    // 【面试加分王炸：alignas(64) 防止伪共享（False Sharing）】
    // CPU 缓存是按 64 字节一块同步的。把写指针和读指针各占独立的 64 字节，
    // 就像厨师和服务员各占桌子一头，两个 CPU 核心不会互相打架拖慢速度！
    alignas(64) std::atomic<uint64_t> write_idx_{0};
    alignas(64) std::atomic<uint64_t> read_idx_{0};
    alignas(64) T slots_[Capacity];
};

// 固定宽度的头部随环一起映射。跨进程原子必须由处理器直接支持。
template <typename T, size_t Capacity>
struct ShmLayout {
    static_assert(std::atomic<uint32_t>::is_always_lock_free && Capacity <= UINT32_MAX);
    uint32_t magic = 0x524C494E, version = 2;
    uint32_t sample_size = sizeof(T), capacity = Capacity;
    std::atomic<uint32_t> ready{0};
    std::atomic<uint64_t> drop_count{0};
    SpscRingBuffer<T, Capacity> ring;
};

template <typename T, size_t Capacity>
class ShmChannel {
public:
    using BufferType = SpscRingBuffer<T, Capacity>;
    using Layout = ShmLayout<T, Capacity>;

    // 单一创建者负责名字，旧映射仍属于原 inode，不能截短它，否则旧进程可能 SIGBUS。
    ShmChannel(const std::string& name, bool creator, uint32_t timeout_ms = 1000)
        : name_(name), creator_(creator) {
        if (creator && ::shm_unlink(name.c_str()) && errno != ENOENT)
            throw std::runtime_error("清理共享内存失败");
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            int fd = ::shm_open(name.c_str(), creator ? O_RDWR | O_CREAT | O_EXCL : O_RDWR, 0600);
            if (fd >= 0) {
                try {
                    map_channel(fd);
                } catch (...) {
                    ::close(fd);
                    if (creator) ::shm_unlink(name.c_str());
                    throw;
                }
                // mmap 也持有文件引用，必须显式解锁，否则消费者可能一直等到 munmap。
                if (layout_) ::flock(fd, LOCK_UN);
                ::close(fd);
                if (layout_) return;
            } else if (creator || errno != ENOENT) {
                throw std::runtime_error("打开共享内存失败 " + name);
            }
            if (std::chrono::steady_clock::now() >= deadline)
                throw std::runtime_error("共享内存挂载超时 " + name);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    ShmChannel(const ShmChannel&) = delete;
    ShmChannel& operator=(const ShmChannel&) = delete;
    ~ShmChannel() {
        ::munmap(layout_, sizeof(Layout));
        if (creator_) ::shm_unlink(name_.c_str());
    }

    BufferType* buffer() { return &layout_->ring; }
    uint64_t drop_count() const { return layout_->drop_count.load(std::memory_order_relaxed); }

    // 生产者只丢新样本。抢改 read_idx_ 会让正在复制旧槽位的消费者读到撕裂数据。
    bool push(const T& item) {
        if (buffer()->push(item)) return true;
        layout_->drop_count.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

private:
    void map_channel(int fd) {
        // 锁只覆盖初始化，保证消费端不会访问尚未 placement-new 的原子对象。
        // 消费者若抢先打开零长文件，立即释放共享锁并在外层重新尝试。
        if (creator_) {
            if (::flock(fd, LOCK_EX) || ::ftruncate(fd, sizeof(Layout)))
                throw std::runtime_error("初始化共享内存大小失败");
        } else {
            if (::flock(fd, LOCK_SH | LOCK_NB)) {
                if (errno == EWOULDBLOCK) return;
                throw std::runtime_error("共享内存加锁失败");
            }
            struct stat st{};
            if (::fstat(fd, &st)) throw std::runtime_error("检查共享内存失败");
            if (!st.st_size) return;
            if (st.st_size != sizeof(Layout)) throw std::runtime_error("共享内存尺寸不匹配");
        }
        void* addr = ::mmap(nullptr, sizeof(Layout), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (addr == MAP_FAILED) throw std::runtime_error("共享内存映射失败");
        if (creator_) {
            layout_ = new (addr) Layout{};
            layout_->ready.store(1, std::memory_order_release);
            return;
        }
        // acquire 与创建端发布配对，尺寸相同也要逐项检查版本和元素布局。
        auto* p = static_cast<Layout*>(addr);
        if (p->ready.load(std::memory_order_acquire) != 1) {
            ::munmap(addr, sizeof(Layout));
            return;
        }
        if (p->magic != 0x524C494E || p->version != 2 ||
            p->sample_size != sizeof(T) || p->capacity != Capacity) {
            ::munmap(addr, sizeof(Layout));
            throw std::runtime_error("共享内存 ABI 不匹配");
        }
        layout_ = p;
    }

    std::string name_;
    bool creator_;
    Layout* layout_ = nullptr;
};
}  // namespace ipc_core
