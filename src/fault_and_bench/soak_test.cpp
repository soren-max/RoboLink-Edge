// 用同一进程的两个独立映射模拟生产者和消费者，逐帧检查协议到共享内存的完整链路。
#include "shm_ring_buffer.hpp"
#include "watchdog.hpp"
#include "zero_alloc_codec.hpp"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <string_view>
#include <system_error>

namespace {
using Channel = ipc_core::ShmChannel<ipc_core::TelemetrySample, 1024>;
struct Options {
    uint64_t frames = 1000000, interval = 100000;
    std::string json;
};

// 严格拒绝负数、溢出和尾随字符，尤其不能让采样间隔为零导致取模异常。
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
        auto result = std::from_chars(value.begin(), value.end(), n);
        if (result.ec != std::errc{} || result.ptr != value.end() || !n)
            throw std::invalid_argument("帧数和间隔必须是正整数");
        if (key == "--frames") o.frames = n;
        else if (key == "--sample-interval") o.interval = n;
        else throw std::invalid_argument("未知选项 " + std::string(key));
    }
    return o;
}

// 模拟时间只驱动看门狗，性能统计使用不受系统校时影响的硬件单调时钟。
uint64_t now_ns() {
    timespec t{};
    if (clock_gettime(CLOCK_MONOTONIC_RAW, &t))
        throw std::system_error(errno, std::generic_category(), "clock_gettime");
    return t.tv_sec * 1000000000ULL + t.tv_nsec;
}

struct Memory { double rss, hwm; };

// 每次重新打开 proc 虚拟文件获取当前快照。缺字段就报错，不能把读取失败当作零内存。
Memory memory() {
    std::ifstream status("/proc/self/status");
    std::string line;
    long rss = -1, hwm = -1;
    while (std::getline(status, line)) {
        std::sscanf(line.c_str(), "VmRSS: %ld", &rss);
        std::sscanf(line.c_str(), "VmHWM: %ld", &hwm);
        if (rss >= 0 && hwm >= 0) return {rss / 1024.0, hwm / 1024.0};
    }
    throw std::runtime_error("无法读取 VmRSS 或 VmHWM");
}

struct Pipeline {
    protocol_core::FixedFramePool pool;
    protocol_core::ZeroAllocFrameParser parser;
    protocol_core::Watchdog watchdog;
    Channel& producer;
    Channel& consumer;
    uint64_t rx = 0, popped = 0, mismatches = 0, empty = 0;
    bool healthy = true;

    Pipeline(Channel& tx, Channel& rx_channel) : producer(tx), consumer(rx_channel) {}

    // 帧头序号每 256 帧回绕，测试载荷用小端四字节携带完整 MCU 序号。
    // 固定栈缓冲区和预分配帧池避免在每帧路径上申请堆内存。
    void step(uint64_t index) {
        const auto seq = static_cast<uint32_t>(index);
        constexpr auto type = static_cast<uint8_t>(protocol_core::FrameType::kTelemetry);
        std::array<uint8_t, 4> payload{};
        for (size_t i = 0; i < payload.size(); ++i)
            payload[i] = static_cast<uint8_t>(seq >> (8 * i));
        std::array<uint8_t, protocol_core::kMaxFrameLen> wire;
        const auto size = protocol_core::encode_frame_into(type, static_cast<uint8_t>(seq),
            payload.data(), payload.size(), wire.data(), wire.size());
        if (!size) throw std::runtime_error("编码失败");

        // 解析器完成 LUT 校验后才会借出句柄，回调返回（含提前返回）时自动归还。
        parser.feed_pooled(wire.data(), size, pool, [&](protocol_core::PooledFrame frame) {
            ++rx;
            if (frame->type != type || frame->len != payload.size() ||
                frame->seq != static_cast<uint8_t>(seq)) {
                ++mismatches;
                return;
            }
            ipc_core::TelemetrySample sample{};
            for (size_t i = 0; i < payload.size(); ++i)
                sample.mcu_seq |= uint32_t(frame->payload[i]) << (8 * i);

            // 每帧模拟前进一毫秒，记录曾经发生的异常，避免恢复后掩盖短暂掉线。
            const uint64_t sim_ms = index + 1;
            watchdog.on_heartbeat(sim_ms);
            const auto state = watchdog.tick(sim_ms);
            healthy = healthy && state == protocol_core::LinkState::OK;
            sample.timestamp_ms = sim_ms;
            sample.link_state = static_cast<uint8_t>(state);
            sample.rx_total = static_cast<uint32_t>(rx);

            // 满环由通道本身计数。读端从另一映射取数，和输入序号及累计弹出数双重核对。
            if (!producer.push(sample)) return;
            ipc_core::TelemetrySample out{};
            if (!consumer.buffer()->pop(out)) {
                ++empty;
                return;
            }
            if (out.mcu_seq != seq || out.mcu_seq != static_cast<uint32_t>(popped))
                ++mismatches;
            ++popped;
        });
    }

    // 区分 CRC/长度错误与下游丢包，避免重复计算同一次满环。
    uint64_t errors() const { return parser.stats().crc_errors + parser.stats().invalid_len_errors; }
    uint64_t drops() const { return producer.drop_count() + parser.stats().pool_exhausted + empty; }
    bool passed(uint64_t n) const {
        return rx == n && parser.stats().valid_frames == n && popped == n && !drops() &&
               !errors() && !mismatches && healthy && !pool.in_use() && !consumer.buffer()->size();
    }
};

int run(const Options& o) {
    const std::string name = "/robolink_soak_" + std::to_string(getpid());
    Channel tx(name, true), reader(name, false);
    // 两端映射持有内核引用，提前删除名字，即使烤机中途被终止也不会留下文件。
    if (shm_unlink(name.c_str())) throw std::system_error(errno, std::generic_category(), "shm_unlink");
    Pipeline p(tx, reader);
    std::ofstream json;
    if (!o.json.empty()) {
        json.exceptions(std::ios::badbit | std::ios::failbit);
        json.open(o.json);
        json << std::boolalpha << std::setprecision(15) << "{\"frames\":" << o.frames
             << ",\"sample_interval\":" << o.interval << ",\"samples\":[";
    }
    std::cout << "frames elapsed_ms frames/s VmRSS_MiB VmHWM_MiB watchdog drops parse_errors\n"
              << std::fixed << std::setprecision(6);
    // 边采样边写出，避免样本数组随运行时间增长干扰 RSS。首个非零采样点作为稳定基线。
    const uint64_t baseline = std::min(o.interval, o.frames);
    double stable = 0, elapsed = 0, rate = 0;
    Memory mem{};
    const auto start = now_ns();
    auto report = [&](uint64_t done) {
        const auto ns = now_ns() - start;
        elapsed = ns / 1e6;
        rate = ns ? done * 1e9 / ns : 0;
        mem = memory();
        if (done == baseline) stable = mem.rss;
        const auto state = p.watchdog.state();
        const char* label = state == protocol_core::LinkState::OK ? "OK" :
                            state == protocol_core::LinkState::ESTOP ? "ESTOP" : "RECOVERING";
        std::cout << done << ' ' << elapsed << ' ' << rate << ' ' << mem.rss << ' ' << mem.hwm
                  << ' ' << label << ' ' << p.drops() << ' ' << p.errors() << '\n';
        if (json.is_open())
            json << (done ? ",\n" : "\n") << "{\"frames\":" << done << ",\"elapsed_ms\":" << elapsed
                 << ",\"throughput_fps\":" << rate << ",\"rss_mib\":" << mem.rss
                 << ",\"vm_hwm_mib\":" << mem.hwm << ",\"watchdog_state\":\"" << label
                 << "\",\"watchdog_ok\":" << p.healthy << ",\"drops\":" << p.drops()
                 << ",\"parse_errors\":" << p.errors() << ",\"crc_errors\":" << p.parser.stats().crc_errors << '}';
    };
    report(0);
    for (uint64_t i = 0; i < o.frames; ++i) {
        p.step(i);
        // 不足一个采样周期的尾段也要记录，保证末点就是实际完成帧数。
        if ((i + 1) % o.interval == 0 || i + 1 == o.frames) report(i + 1);
    }
    const bool ok = p.passed(o.frames);
    if (json.is_open()) {
        json << "],\"rx_frames\":" << p.rx << ",\"shm_popped\":" << p.popped
             << ",\"drops\":" << p.drops() << ",\"crc_errors\":" << p.parser.stats().crc_errors
             << ",\"parse_errors\":" << p.errors() << ",\"mismatches\":" << p.mismatches
             << ",\"watchdog_ok\":" << p.healthy << ",\"rss_baseline_frame\":" << baseline
             << ",\"rss_delta_mib\":" << mem.rss - stable << ",\"vm_hwm_mib\":" << mem.hwm
             << ",\"elapsed_ms\":" << elapsed << ",\"throughput_fps\":" << rate
             << ",\"passed\":" << ok << "}\n";
        json.close();
    }
    std::cout << (ok ? "PASS" : "FAIL") << " rx_frames=" << p.rx << " shm_popped=" << p.popped
              << " mismatches=" << p.mismatches << " rss_delta_mib=" << mem.rss - stable
              << " baseline_frame=" << baseline << '\n';
    return ok ? 0 : 1;
}
}  // namespace

// 异常退出也经过栈展开，确保共享映射和输出文件被释放。
int main(int argc, char** argv) try {
    return run(parse(argc, argv));
} catch (const std::exception& e) {
    std::cerr << "soak_test: " << e.what() << '\n';
    return 1;
}
