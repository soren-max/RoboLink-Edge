// 四种 Linux IPC 使用同一个父发子收循环。只替换传输层，避免把建连、建环和 fork 算进吞吐。
#include "shm_ring_buffer.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <csignal>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <optional>
#include <poll.h>
#include <string_view>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <system_error>
#include <vector>

namespace {
using Sample = ipc_core::TelemetrySample;
using Channel = ipc_core::ShmChannel<Sample, 1024>;
using Ring = Channel::BufferType;
struct Options {
    uint64_t count = 100000, rtt = 100000, warmup = 1000;
    std::string json;
};

// 允许关闭预热，但两项正式测量都需要非空样本，防止分母为零和分位数越界。
Options parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; i += 2) {
        std::string_view key = argv[i];
        if (i + 1 >= argc || !*argv[i + 1]) throw std::invalid_argument("缺少参数值");
        std::string_view value = argv[i + 1];
        if (key == "--json") {
            o.json = value;
            continue;
        }
        uint64_t n{};
        auto r = std::from_chars(value.begin(), value.end(), n);
        if (r.ec != std::errc{} || r.ptr != value.end() || (!n && key != "--warmup"))
            throw std::invalid_argument("消息数必须为正整数，预热次数可为零");
        if (key == "--count") o.count = n;
        else if (key == "--rtt-count") o.rtt = n;
        else if (key == "--warmup") o.warmup = n;
        else throw std::invalid_argument("未知选项 " + std::string(key));
    }
    return o;
}

// 保留系统调用失败时的 errno，便于在板端区分资源耗尽、对端断开和权限问题。
int checked(int result, const char* op) {
    if (result < 0) throw std::system_error(errno, std::generic_category(), op);
    return result;
}

uint64_t now_ns() {
    timespec t{};
    checked(clock_gettime(CLOCK_MONOTONIC_RAW, &t), "clock_gettime");
    return t.tv_sec * 1000000000ULL + t.tv_nsec;
}

// 禁止复制所有权。fork 后每进程都有自己的描述符表，必须各自关闭不用的端点才能收到 EOF。
struct Fd {
    int fd = -1;
    Fd() = default;
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd() { reset(); }
    void reset() {
        if (fd >= 0) close(fd);
        fd = -1;
    }
};

void make_pipe(Fd& reader, Fd& writer) {
    int pair[2];
    checked(pipe(pair), "pipe");
    reader.fd = pair[0];
    writer.fd = pair[1];
}

// 字节流不保留消息边界，即使发送固定长度也可能短读、短写，信号中断后从原偏移继续。
template<bool Writing>
void transfer(int fd, void* data, size_t size) {
    auto* pos = static_cast<unsigned char*>(data);
    while (size) {
        const auto n = Writing ? write(fd, pos, size) : read(fd, pos, size);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) throw std::system_error(errno, std::generic_category(), Writing ? "write" : "read");
        if (!n) throw std::runtime_error("对端提前关闭");
        pos += n;
        size -= n;
    }
}

// 在 fork 前完成回环握手，监听队列允许客户端先连接再 accept。端口零让内核分配空闲端口。
void tcp_pair(Fd& client, Fd& server) {
    Fd listener;
    listener.fd = checked(socket(AF_INET, SOCK_STREAM, 0), "socket");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(0);
    auto* sa = reinterpret_cast<sockaddr*>(&addr);
    socklen_t len = sizeof(addr);
    checked(bind(listener.fd, sa, len), "bind");
    checked(listen(listener.fd, 1), "listen");
    checked(getsockname(listener.fd, sa, &len), "getsockname");
    client.fd = checked(socket(AF_INET, SOCK_STREAM, 0), "socket");
    checked(connect(client.fd, sa, len), "connect");
    server.fd = checked(accept(listener.fd, nullptr, nullptr), "accept");
    // 两端都会发送短包，均禁用 Nagle 聚合，避免等待确认时引入额外的往返延迟。
    const int on = 1;
    for (int fd : {client.fd, server.fd})
        checked(setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on)), "TCP_NODELAY");
}

struct Endpoint {
    Fd input, output;
    Ring* tx = nullptr;
    Ring* rx = nullptr;
    int monitor = -1;

    void close_unused() { input.reset(); output.reset(); }

    // 环内的 acquire/release 负责发布和可见性。满时重试同一个样本，不走丢新包策略。
    // 仅长时间无进展时在父端探测确认管道挂断，防止子进程异常退出后一直空转。
    template<bool Writing>
    void exchange(Sample& sample) const {
        if (!tx) {
            const int fd = Writing && output.fd >= 0 ? output.fd : input.fd;
            transfer<Writing>(fd, &sample, sizeof(sample));
            return;
        }
        unsigned spins = 0;
        while (!(Writing ? tx->push(sample) : rx->pop(sample))) {
            if (monitor >= 0 && (++spins & 0xffffU) == 0) {
                pollfd p{monitor, 0, 0};
                int result = poll(&p, 1, 0);
                if (result < 0 && errno == EINTR) continue;
                checked(result, "poll");
                // 子进程可能刚写完最后一条就退出，挂断时再读一次以免误判。
                if (p.revents) {
                    if (!Writing && rx->pop(sample)) return;
                    throw std::runtime_error("共享内存对端异常退出");
                }
            }
        }
    }
};

enum class Kind { Pipe, Unix, Tcp, Shm };
struct Transport {
    Endpoint parent, child;
    Fd ack_read, ack_write;
    std::optional<Channel> req, rsp;

    explicit Transport(Kind kind) {
        // 四组都用独立匿名管道发一字节确认，控制字节不占用遥测槽位。
        make_pipe(ack_read, ack_write);
        switch (kind) {
        case Kind::Pipe:
            make_pipe(child.input, parent.output);
            make_pipe(parent.input, child.output);
            break;
        case Kind::Unix: {
            // socketpair 已经双向连通，不需要绑定文件系统路径，退出后没有套接字文件。
            int pair[2];
            checked(socketpair(AF_UNIX, SOCK_STREAM, 0, pair), "socketpair");
            parent.input.fd = pair[0];
            child.input.fd = pair[1];
            break;
        }
        case Kind::Tcp:
            tcp_pair(parent.input, child.input);
            break;
        case Kind::Shm: {
            // fork 继承 MAP_SHARED 映射，名字可以立即移除。两个方向各自始终只有一写一读。
            auto pid = std::to_string(getpid());
            auto attach = [&](std::optional<Channel>& channel, const std::string& name) {
                channel.emplace(name, true);
                checked(shm_unlink(name.c_str()), "shm_unlink");
                return channel->buffer();
            };
            parent.tx = child.rx = attach(req, "/robolink_ipc_req_" + pid);
            parent.rx = child.tx = attach(rsp, "/robolink_ipc_rsp_" + pid);
            parent.monitor = ack_read.fd;
            break;
        }
        }
    }

    // 每个阶段单独编号，子进程逐个验证，不能仅凭总字节数推断没有丢包。
    void receive(uint64_t n, bool echo) const {
        Sample sample{};
        for (uint64_t i = 0; i < n; ++i) {
            child.exchange<false>(sample);
            if (sample.mcu_seq != static_cast<uint32_t>(i)) throw std::runtime_error("序号不连续");
            if (echo) child.exchange<true>(sample);
        }
    }

    void serve(const Options& o, pid_t owner) {
        // 父进程若意外死亡，不能留下一个永久自旋的孤儿。设置后再检查一次以覆盖竞态。
        checked(prctl(PR_SET_PDEATHSIG, SIGKILL), "prctl");
        if (getppid() != owner) _exit(1);
        parent.close_unused();
        ack_read.reset();
        char ack = 1;
        receive(o.warmup, false);
        transfer<true>(ack_write.fd, &ack, 1);
        receive(o.count, false);
        transfer<true>(ack_write.fd, &ack, 1);
        receive(o.warmup, true);
        receive(o.rtt, true);
    }

    void stream(uint64_t n) const {
        Sample sample{};
        for (uint64_t i = 0; i < n; ++i) {
            sample.mcu_seq = static_cast<uint32_t>(i);
            parent.exchange<true>(sample);
        }
        // 确认后才停表，避免把写进内核缓冲区的速度当成端到端吞吐。
        char ack{};
        transfer<false>(ack_read.fd, &ack, 1);
        if (ack != 1) throw std::runtime_error("接收确认失败");
    }

    void ping(uint64_t n, uint64_t* times) const {
        Sample sample{}, echo{};
        for (uint64_t i = 0; i < n; ++i) {
            sample.mcu_seq = static_cast<uint32_t>(i);
            const auto start = now_ns();
            parent.exchange<true>(sample);
            parent.exchange<false>(echo);
            const auto end = now_ns();
            if (echo.mcu_seq != sample.mcu_seq) throw std::runtime_error("回显序号错误");
            if (times) times[i] = end - start;
        }
    }
};

// 父端异常时先终止仍在等待数据的子进程，再回收退出状态，避免死锁和僵尸进程。
int reap(pid_t pid) {
    int status{};
    pid_t result;
    do { result = waitpid(pid, &status, 0); } while (result < 0 && errno == EINTR);
    checked(result, "waitpid");
    return status;
}

struct Result {
    const char* name;
    const char* mode;
    double elapsed_ms, rate;
    std::array<uint64_t, 4> quantiles;
    bool verified;
};

Result measure(Kind kind, const char* name, const Options& o) {
    Transport t(kind);
    // 提前分配并触页，逐次记录原始纳秒数，排序和格式化留到计时结束以后。
    std::vector<uint64_t> times(o.rtt);
    const auto owner = getpid();
    const auto pid = checked(fork(), "fork");
    if (!pid) {
        try {
            t.serve(o, owner);
            // 内核关闭子进程描述符和映射，不重复刷新继承的标准流或执行创建者析构。
            _exit(0);
        } catch (const std::exception& e) {
            dprintf(STDERR_FILENO, "%s 子进程: %s\n", name, e.what());
            _exit(1);
        }
    }
    uint64_t duration{};
    try {
        t.child.close_unused();
        t.ack_write.reset();
        t.stream(o.warmup);
        const auto start = now_ns();
        t.stream(o.count);
        duration = now_ns() - start;
        t.ping(o.warmup, nullptr);
        t.ping(o.rtt, times.data());
    } catch (...) {
        kill(pid, SIGKILL);
        reap(pid);
        throw;
    }
    const auto status = reap(pid);
    const bool verified = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if (!verified || !duration) throw std::runtime_error("子进程校验失败或计时无效");

    // 最近秩法取第 ceil(N*p/100) 个实测值，分开商和余数避免大样本乘法溢出。
    std::sort(times.begin(), times.end());
    auto percentile = [&](size_t p) {
        const auto n = times.size();
        return times[n / 100 * p + (n % 100 * p + 99) / 100 - 1];
    };
    return {name, kind == Kind::Shm ? "userspace_spin" : "kernel_blocking",
            duration / 1e6, o.count * 1e9 / duration,
            {percentile(50), percentile(95), percentile(99), times.back()}, verified};
}

// 单向估计假设去程和回程对称，直接将同一组 RTT 分位数折半，无需同步两个进程的时钟。
void latency_json(std::ostream& out, const Result& r, double divisor) {
    const auto& q = r.quantiles;
    out << "{\"p50\":" << q[0] / divisor << ",\"p95\":" << q[1] / divisor
        << ",\"p99\":" << q[2] / divisor << ",\"max\":" << q[3] / divisor << '}';
}

void report(const Options& o, const std::array<Result, 4>& rows) {
    std::cout << "消息字节数=" << sizeof(Sample) << " count=" << o.count << " rtt_count=" << o.rtt
              << " warmup=" << o.warmup << " 单向估算=RTT/2\n"
              << "机制             等待方式            总耗时(ms)       msg/s     RTT µs (P50 P95 P99 Max)"
                 "                 单向 µs (P50 P95 P99 Max)             校验\n";
    for (const auto& r : rows) {
        std::cout << std::left << std::setw(17) << r.name << std::setw(17) << r.mode << std::right
                  << std::fixed << std::setprecision(4) << std::setw(13) << r.elapsed_ms
                  << std::setprecision(1) << std::setw(14) << r.rate << std::setprecision(4);
        for (double divisor : {1000.0, 2000.0})
            for (auto ns : r.quantiles) std::cout << ' ' << std::setw(9) << ns / divisor;
        std::cout << (r.verified ? " PASS\n" : " FAIL\n");
    }
    if (o.json.empty()) return;
    // 检查打开、写入和关闭错误，避免磁盘满时将截断的 JSON 当成成功报告。
    std::ofstream out;
    out.exceptions(std::ios::badbit | std::ios::failbit);
    out.open(o.json);
    out << std::boolalpha << std::setprecision(15) << "{\"count\":" << o.count
        << ",\"rtt_count\":" << o.rtt << ",\"warmup\":" << o.warmup
        << ",\"message_size_bytes\":" << sizeof(Sample) << ",\"results\":[";
    for (const auto& r : rows) {
        if (&r != rows.data()) out << ',';
        out << "\n{\"mechanism\":\"" << r.name << "\",\"wait_mode\":\"" << r.mode
            << "\",\"message_size_bytes\":" << sizeof(Sample) << ",\"elapsed_ms\":" << r.elapsed_ms
            << ",\"throughput_msg_s\":" << r.rate << ",\"verified\":" << r.verified << ",\"rtt_us\":";
        latency_json(out, r, 1000.0);
        out << ",\"one_way_us\":";
        latency_json(out, r, 2000.0);
        out << '}';
    }
    out << "]}\n";
    out.close();
}
}  // namespace

int main(int argc, char** argv) try {
    // 将断管转为可处理的 EPIPE，让父进程有机会回收子进程和释放资源。
    if (std::signal(SIGPIPE, SIG_IGN) == SIG_ERR) throw std::runtime_error("无法屏蔽 SIGPIPE");
    const auto o = parse(argc, argv);
    report(o, {measure(Kind::Pipe, "pipe", o), measure(Kind::Unix, "unix_socket", o),
               measure(Kind::Tcp, "tcp_loopback", o), measure(Kind::Shm, "posix_shm_spsc", o)});
    return 0;
} catch (const std::exception& e) {
    std::cerr << "bench_ipc_compare: " << e.what() << '\n';
    return 1;
}
