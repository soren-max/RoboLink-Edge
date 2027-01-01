#include "fault_engine.hpp"
#include "../app/serial_app.hpp"
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <fcntl.h>
#include <sstream>
#include <string>
#include <system_error>
#include <unistd.h>

namespace {
using namespace fault_and_bench;
using namespace hal_linux;

// 与 TimerFd 一样使用单调时间，系统校时不会延长黑洞。
uint64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

struct Options {
    std::string mcu, gw;
    int baud = 115200;
    bool control = false;
    FaultConfig config;
};

// 命令行与在线控制共用数值校验，拒绝负数、尾随字符和溢出。
template<class T>
T number(std::string_view s) {
    T value{};
    const auto end = s.data() + s.size();
    auto r = std::from_chars(s.data(), end, value);
    if (r.ec != std::errc{} || r.ptr != end) throw std::invalid_argument("无效数值");
    return value;
}

uint32_t count(std::string_view s) {
    // 限制单个粘包批次的内存，防止错误参数让进程一直积压数据。
    return serial_app::positive(s, 65536);
}

FaultMode mode_of(std::string_view name) {
    static constexpr struct { const char* cli; const char* command; FaultMode mode; } modes[] = {
        {"passthrough", "PASSTHROUGH", FaultMode::kPassthrough},
        {"drop", "DROP", FaultMode::kDrop}, {"bitflip", "BITFLIP", FaultMode::kBitflip},
        {"sticky", "STICKY", FaultMode::kSticky}, {"fragment", "FRAGMENT", FaultMode::kFragment},
        {"jitter", "JITTER", FaultMode::kJitter}, {"blackout", "BLACKOUT", FaultMode::kBlackout},
        {"fake_sof", "FAKE_SOF", FaultMode::kFakeSof}
    };
    for (auto m : modes) if (name == m.cli || name == m.command) return m.mode;
    throw std::invalid_argument("未知故障模式");
}

Options parse(int argc, char** argv) {
    Options opt;
    auto& c = opt.config;
    for (int i = 1; i < argc; ++i) {
        std::string_view key = argv[i];
        if (key == "--stdin-control") {
            opt.control = true;
            continue;
        }
        if (++i == argc) throw std::invalid_argument("缺少参数值");
        std::string_view v = argv[i];
        if (key == "--mcu") opt.mcu = v;
        else if (key == "--gw") opt.gw = v;
        else if (key == "--baud") opt.baud = serial_app::positive(v, 921600);
        else if (key == "--mode") c.mode = mode_of(v);
        else if (key == "--rate") c.rate = number<double>(v);
        else if (key == "--sticky-count") c.sticky_count = count(v);
        else if (key == "--fragment-delay-ms") c.fragment_delay_ms = number<uint32_t>(v);
        else if (key == "--jitter-min-ms") c.jitter_min_ms = number<uint32_t>(v);
        else if (key == "--jitter-max-ms") c.jitter_max_ms = number<uint32_t>(v);
        else if (key == "--blackout-duration-ms") c.blackout_duration_ms = number<uint32_t>(v);
        else if (key == "--seed") c.seed = number<uint32_t>(v);
        else throw std::invalid_argument("未知命令行选项");
    }
    if (opt.mcu.empty() || opt.gw.empty() || opt.mcu == opt.gw)
        throw std::invalid_argument("请指定不同的 --mcu 和 --gw 串口");
    return opt;
}

// 每个方向独立排队。电平触发允许每轮只读一块，避免持续流量饿死控制和定时器。
struct Endpoint {
    SerialPort port;
    AsyncTxQueue tx{64 * 1024 * 1024};
    uint32_t events = EPOLLIN;

    void send(const Bytes& bytes) {
        if (!tx.enqueue(bytes)) throw std::runtime_error("串口发送队列超限");
    }
    void send(const FaultEngine::Chunks& chunks) {
        for (const auto& bytes : chunks) send(bytes);
    }
    void update(EpollLoop& loop, bool read_enabled) {
        // 写不完才订阅可写事件。对端积压时暂停读，交给内核施加背压。
        uint32_t mask = (read_enabled ? EPOLLIN : 0u) | (tx.has_pending() ? EPOLLOUT : 0u);
        if (mask != events) {
            loop.mod_fd(port.fd(), mask);
            events = mask;
        }
    }
};

void print_stats(const FaultStats& s) {
    // 固定字段名方便脚本直接按键取值，64 位计数避免长期压测回绕。
    std::printf(R"({"ok":true,"cmd":"STATS","mcu_to_gw_bytes":%)" PRIu64
                R"(,"gw_to_mcu_bytes":%)" PRIu64 R"(,"frames_seen":%)" PRIu64
                R"(,"frames_forwarded":%)" PRIu64 R"(,"frames_dropped":%)" PRIu64
                R"(,"frames_bitflipped":%)" PRIu64 R"(,"frames_sticky_flushed":%)" PRIu64
                R"(,"frames_fragmented":%)" PRIu64 R"(,"frames_jittered":%)" PRIu64
                R"(,"blackouts_triggered":%)" PRIu64 R"(,"fake_sof_injected":%)" PRIu64 "}\n",
                s.mcu_to_gw_bytes, s.gw_to_mcu_bytes, s.frames_seen, s.frames_forwarded,
                s.frames_dropped, s.frames_bitflipped, s.frames_sticky_flushed,
                s.frames_fragmented, s.frames_jittered, s.blackouts_triggered, s.fake_sof_injected);
}

class Proxy {
    EpollLoop loop_;
    TimerFd timer_;
    Endpoint mcu_, gw_;
    FaultEngine engine_;
    std::string line_;
    bool too_long_ = false;
    int stdin_flags_ = -1;

    void command() {
        // 先在副本上解析整行，错误命令不得冲掉当前场景的延时队列。
        std::istringstream in(line_);
        auto token = [&] {
            std::string value;
            if (!(in >> value)) throw std::invalid_argument("缺少命令参数");
            return value;
        };
        auto cmd = token();
        auto c = engine_.config();
        if (cmd != "STATS" && cmd != "RESET_STATS" && cmd != "QUIT") {
            c.mode = mode_of(cmd);
            switch (c.mode) {
            case FaultMode::kDrop:
            case FaultMode::kBitflip:
            case FaultMode::kFakeSof: c.rate = number<double>(token()); break;
            case FaultMode::kSticky: c.sticky_count = count(token()); break;
            case FaultMode::kFragment: c.fragment_delay_ms = number<uint32_t>(token()); break;
            case FaultMode::kJitter:
                c.jitter_min_ms = number<uint32_t>(token());
                c.jitter_max_ms = number<uint32_t>(token());
                break;
            case FaultMode::kBlackout: c.blackout_duration_ms = number<uint32_t>(token()); break;
            case FaultMode::kPassthrough: break;
            }
        }
        std::string extra;
        if (in >> extra) throw std::invalid_argument("参数过多");
        if (cmd == "STATS") return print_stats(engine_.stats());
        if (cmd == "RESET_STATS") engine_.reset_stats();
        else if (cmd == "QUIT") serial_app::running = 0;
        else {
            gw_.send(engine_.configure(c, now_ms()));
            gw_.tx.flush_to_fd(gw_.port.fd());
        }
        // cmd 已经过固定词表检查，未知输入不会破坏 JSON 转义。
        std::printf("{\"ok\":true,\"cmd\":\"%s\"}\n", cmd.c_str());
    }

    void control() {
        char buf[1024];
        auto n = ::read(STDIN_FILENO, buf, sizeof(buf));
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
        if (n <= 0) {
            // 管道关闭会持续报告 HUP，必须注销，串口代理仍继续工作。
            loop_.del_fd(STDIN_FILENO);
            return;
        }
        for (ssize_t i = 0; i < n && serial_app::running; ++i) {
            if (buf[i] != '\n') {
                if (line_.size() < 1024) line_ += buf[i];
                else too_long_ = true;
                continue;
            }
            try {
                if (too_long_) throw std::invalid_argument("命令过长");
                command();
            } catch (const std::invalid_argument&) {
                std::puts(R"({"ok":false,"error":"invalid command or arguments"})");
            }
            std::fflush(stdout); // 管道默认全缓冲，脚本逐条等待回执不能等到缓冲区满
            line_.clear();
            too_long_ = false;
        }
    }

    void receive(Endpoint& source) {
        uint8_t buf[4096];
        auto n = source.port.read_some(buf, sizeof(buf));
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
        if (n <= 0) {
            loop_.del_fd(source.port.fd());
            serial_app::running = 0;
        } else if (&source == &mcu_) {
            engine_.on_mcu_bytes(buf, n, now_ms());
        } else {
            engine_.on_gw_bytes(n);
            mcu_.send(Bytes(buf, buf + n));
        }
    }

    void dispatch(int fd, uint32_t events) {
        if (!serial_app::running) return;
        if (fd == STDIN_FILENO && stdin_flags_ >= 0) control();
        else if (events & (EPOLLERR | EPOLLHUP)) {
            loop_.del_fd(fd); // 拔线后不再轮询失效句柄，同批剩余事件也跳过
            serial_app::running = 0;
            return;
        } else if (fd == timer_.fd()) timer_.drain();
        else if (events & EPOLLIN) receive(fd == mcu_.port.fd() ? mcu_ : gw_);
        if (!serial_app::running) return;

        // 收到数据立即交付零延迟包，空闲时靠 2ms 定时器推进，不在回调里睡眠。
        gw_.send(engine_.tick(now_ms()));
        mcu_.tx.flush_to_fd(mcu_.port.fd());
        gw_.tx.flush_to_fd(gw_.port.fd());
        mcu_.update(loop_, !gw_.tx.has_pending() && engine_.pending_chunks() < 65536);
        gw_.update(loop_, !mcu_.tx.has_pending());
    }

public:
    ~Proxy() {
        // O_NONBLOCK 属于打开文件描述，终端可能与父进程共享，退出时恢复。
        if (stdin_flags_ >= 0) ::fcntl(STDIN_FILENO, F_SETFL, stdin_flags_);
    }
    void run(const Options& opt) {
        if (opt.control) {
            stdin_flags_ = ::fcntl(STDIN_FILENO, F_GETFL);
            if (stdin_flags_ < 0 || ::fcntl(STDIN_FILENO, F_SETFL, stdin_flags_ | O_NONBLOCK) < 0)
                throw std::system_error(errno, std::generic_category(), "配置标准输入");
            loop_.add_fd(STDIN_FILENO, EPOLLIN);
        }
        mcu_.port.open(opt.mcu, opt.baud);
        gw_.port.open(opt.gw, opt.baud);
        loop_.add_fd(mcu_.port.fd(), EPOLLIN);
        loop_.add_fd(gw_.port.fd(), EPOLLIN);
        timer_.arm_periodic(2);
        loop_.add_fd(timer_.fd(), EPOLLIN);
        engine_.configure(opt.config, now_ms());
        while (serial_app::running)
            loop_.wait_once(-1, [this](int fd, uint32_t events) { dispatch(fd, events); });
    }
};
}  // namespace

int main(int argc, char** argv) try {
    // 复用 sigaction，只在信号上下文修改 sig_atomic_t，资源由主线程析构。
    serial_app::install_signals();
    Proxy{}.run(parse(argc, argv));
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "[注入器] %s\n", e.what());
    return 1;
}
