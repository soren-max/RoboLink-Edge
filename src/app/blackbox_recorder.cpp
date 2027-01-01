#include "mcap_sink.hpp"
#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <ctime>
#include <iostream>
#include <string_view>

namespace {
using namespace blackbox_telemetry;
using namespace std::chrono_literals;

// 信号可能送到 SDK 工作线程。只用无锁原子传递请求，避免在处理函数中加锁或分配内存。
static_assert(std::atomic<bool>::is_always_lock_free);
std::atomic<bool> stopping{false}, manual{false};
void handle_signal(int signal) {
    if (signal == SIGUSR1) manual.store(true);
    else stopping.store(true);
}

void install_signals() {
    struct sigaction action{};
    action.sa_handler = handle_signal;
    sigemptyset(&action.sa_mask);
    for (int signal : {SIGINT, SIGTERM, SIGUSR1})
        if (sigaction(signal, &action, nullptr)) throw std::runtime_error("注册信号失败");
}

// 和网关使用同一时基，即使断流或系统校时也能按期结束后触发窗口。
uint64_t now_ms() {
    timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) throw std::runtime_error("读取单调时钟失败");
    return uint64_t(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

struct Options {
    std::string shm = "/robolink_telemetry", dir = "./blackbox_out";
    PreTriggerConfig config;
    uint32_t wait_ms = 5000;
    uint16_t port = 8765;
};

// from_chars 不依赖语言环境，同时检查溢出和尾随字符，防止错误参数被静默截断。
template<class T>
T number(std::string_view value) {
    T n{};
    auto end = value.data() + value.size();
    auto result = std::from_chars(value.data(), end, n);
    if (result.ec != std::errc{} || result.ptr != end)
        throw std::invalid_argument("无效数值 " + std::string(value));
    return n;
}

Options parse(int argc, char** argv) {
    Options o;
    bool no_ws = false;
    for (int i = 1; i < argc; ++i) {
        std::string_view key = argv[i];
        if (key == "--no-ws") {
            no_ws = true;
            continue;
        }
        if (++i == argc || !*argv[i]) throw std::invalid_argument("缺少参数值 " + std::string(key));
        if (key == "--shm") o.shm = argv[i];
        else if (key == "--out-dir") o.dir = argv[i];
        else if (key == "--pre-ms") o.config.pre_trigger_ms = number<uint32_t>(argv[i]);
        else if (key == "--post-ms") o.config.post_trigger_ms = number<uint32_t>(argv[i]);
        else if (key == "--cooldown-ms") o.config.cooldown_ms = number<uint32_t>(argv[i]);
        else if (key == "--wait-shm-ms") o.wait_ms = number<uint32_t>(argv[i]);
        else if (key == "--ws-port") o.port = number<uint16_t>(argv[i]);
        else throw std::invalid_argument("未知参数 " + std::string(key));
    }
    if (no_ws) o.port = 0;
    return o;
}

int run(const Options& o) {
    // 网关是唯一创建者，本进程是 SPSC 环唯一消费者，启动顺序交给挂载超时处理。
    ipc_core::ShmChannel<Sample, 1024> shm(o.shm, false, o.wait_ms);
    PreTriggerRecorder recorder(o.config);
    AsyncMcapBlackboxWriter writer(o.dir);
    std::unique_ptr<FoxgloveLiveBridge> live;
    if (o.port) {
        try {
            live = std::make_unique<FoxgloveLiveBridge>(o.port);
        } catch (const std::exception& e) {
            // 端口冲突只影响可选的实时观察，仍然保留故障取证能力。
            std::cerr << "[BLACKBOX] 实时服务启动失败 " << e.what() << std::endl;
        }
    }
    std::cout << "[BLACKBOX] READY shm=" << o.shm << " ws_port=" << (live ? o.port : 0) << std::endl;
    auto submit = [&](DumpJob job) {
        if (job) writer.enqueue(std::move(job));
    };
    Sample sample;
    while (!stopping.load()) {
        if (shm.buffer()->pop(sample)) {
            submit(recorder.push(sample));
            // 积压时按当前消费到的帧定时，避免越过队列中尚未读取的历史帧。
            if (manual.exchange(false)) submit(recorder.manual_trigger(sample.timestamp_ms));
            if (live) {
                try {
                    live->publish(sample);
                } catch (const std::exception& e) {
                    std::cerr << "[BLACKBOX] 实时推送失败 " << e.what() << std::endl;
                    live.reset();
                }
            }
        } else {
            // 无帧时仍推进截止时间，防止拔线后永远等不到最后一帧。
            const auto now = now_ms();
            submit(recorder.tick(now));
            if (manual.exchange(false)) submit(recorder.manual_trigger(now));
            std::this_thread::sleep_for(1ms);
        }
    }
    // 先交接尚未收齐的现场，再排空队列，最后才允许主线程退出。
    writer.shutdown(recorder.force_flush());
    auto stats = writer.stats();
    std::cout << "[BLACKBOX] completed_dumps=" << stats.completed_dumps
              << " failed_dumps=" << stats.failed_dumps << std::endl;
    return stats.failed_dumps ? 1 : 0;
}
}  // namespace

int main(int argc, char** argv) try {
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--help") {
            std::cout << R"(用法 blackbox_recorder [选项]
  --shm <name>        网关共享内存名，默认 /robolink_telemetry
  --out-dir <dir>     首次落盘时创建，默认 ./blackbox_out
  --pre-ms <ms>       触发前窗口，默认 5000
  --post-ms <ms>      触发后窗口，默认 3000
  --cooldown-ms <ms>  自动触发冷却时间，默认 2000
  --ws-port <port>    本机 Foxglove 端口，默认 8765，0 关闭
  --no-ws             关闭实时推送
  --wait-shm-ms <ms>  等待网关挂载，默认 5000
  --help              显示帮助
SIGUSR1 手动触发，SIGINT 或 SIGTERM 保存当前现场并退出。
)";
            return 0;
        }
    }
    install_signals();
    return run(parse(argc, argv));
} catch (const std::exception& e) {
    std::cerr << "[BLACKBOX] " << e.what() << std::endl;
    return 1;
}
