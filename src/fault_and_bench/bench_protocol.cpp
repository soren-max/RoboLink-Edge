#include "zero_alloc_codec.hpp"

#include <sys/resource.h>
#include <time.h>
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <new>
#include <stdexcept>
#include <string_view>
#include <thread>

// GCC 和 Clang 使用不同的检测宏。ASan 下完全移除替换符号，避免抢占其分配器。
#if defined(__has_feature)
#  if __has_feature(address_sanitizer)
#    define BENCH_CLANG_ASAN 1
#  endif
#endif

namespace {
// 压测进程单线程执行，全局计数器只在测量窗口内启用，不在钩子里打印或分配。
bool alloc_hook_enabled = false;
uint64_t alloc_count = 0, alloc_bytes = 0;
volatile uint64_t checksum_sink = 0;
}

#if !defined(__SANITIZE_ADDRESS__) && !defined(BENCH_CLANG_ASAN)
constexpr bool hook_available = true;

// 记录调用方请求的字节数，零字节请求也计一次。对齐分配使用 POSIX 接口，
// 这样所有形式的 delete 都能用 free 归还，避免统计代码递归调用 new。
static void* allocate_bytes(size_t bytes, size_t alignment = 0) {
    if (alloc_hook_enabled) {
        ++alloc_count;
        alloc_bytes += bytes;
    }
    const size_t size = bytes ? bytes : 1;
    void* p = nullptr;
    if (alignment) {
        if (posix_memalign(&p, alignment, size)) throw std::bad_alloc();
    } else {
        p = std::malloc(size);
        if (!p) throw std::bad_alloc();
    }
    return p;
}

void* operator new(size_t n) { return allocate_bytes(n); }
void* operator new[](size_t n) { return allocate_bytes(n); }
void* operator new(size_t n, std::align_val_t a) { return allocate_bytes(n, size_t(a)); }
void* operator new[](size_t n, std::align_val_t a) { return allocate_bytes(n, size_t(a)); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete[](void* p, size_t) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, size_t, std::align_val_t) noexcept { std::free(p); }
#else
constexpr bool hook_available = false;
#endif

namespace {
using namespace protocol_core;
using namespace std::chrono;

struct Options {
    std::string_view mode = "all", impl = "both";
    uint32_t hz = 1000, paced = 5000, burst = 200000, bytes = 64, warmup = 500;
    const char* json = nullptr;
};

// 严格解析无符号整数，避免负数被转换成巨大的预分配容量。
Options parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string_view key = argv[i];
        if (key == "--help") {
            std::cout << "bench_protocol [--mode paced|burst|all] [--impl baseline|zero_alloc|both]"
                         " [--hz N] [--paced-count N] [--burst-count N] [--payload-bytes 0..256]"
                         " [--warmup N] [--json PATH]\n";
            std::exit(0);
        }
        if (++i == argc) throw std::invalid_argument("缺少参数值");
        const char* value = argv[i];
        if (key == "--mode") o.mode = value;
        else if (key == "--impl") o.impl = value;
        else if (key == "--json") o.json = value;
        else {
            uint32_t n = 0;
            const auto end = value + std::strlen(value);
            const auto r = std::from_chars(value, end, n);
            if (r.ec != std::errc{} || r.ptr != end) throw std::invalid_argument("需要无符号整数");
            if (key == "--hz") o.hz = n;
            else if (key == "--paced-count") o.paced = n;
            else if (key == "--burst-count") o.burst = n;
            else if (key == "--payload-bytes") o.bytes = n;
            else if (key == "--warmup") o.warmup = n;
            else throw std::invalid_argument("未知参数，请查看 --help");
        }
    }
    if ((o.mode != "all" && o.mode != "paced" && o.mode != "burst") ||
        (o.impl != "both" && o.impl != "baseline" && o.impl != "zero_alloc") ||
        !o.hz || o.hz > 1000000000 || !o.paced || !o.burst || o.bytes > kMaxPayloadLen)
        throw std::invalid_argument("参数超出范围，请查看 --help");
    return o;
}

// RAW 时钟不受系统校时的频率修正影响；节拍休眠另用单调时钟。
uint64_t raw_ns() {
    timespec t{};
    if (clock_gettime(CLOCK_MONOTONIC_RAW, &t)) throw std::runtime_error("clock_gettime");
    return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
}

uint64_t cpu_us() {
    rusage r{};
    if (getrusage(RUSAGE_SELF, &r)) throw std::runtime_error("getrusage");
    return uint64_t(r.ru_utime.tv_sec + r.ru_stime.tv_sec) * 1000000 +
           r.ru_utime.tv_usec + r.ru_stime.tv_usec;
}

// 内核高水位是进程启动以来的峰值，比较独立内存峰值时应分进程运行。
uint64_t hwm_kb() {
    std::ifstream status("/proc/self/status");
    std::string key;
    uint64_t kb;
    while (status >> key) {
        if (key == "VmHWM:" && status >> kb) return kb;
        std::getline(status, key);
    }
    throw std::runtime_error("无法读取 VmHWM");
}

struct Result {
    const char* mode;
    const char* impl;
    uint64_t frames = 0, checksum = 0, allocations = 0, bytes = 0, wall = 0, cpu = 0, hwm = 0;
    uint64_t minimum = 0, p50 = 0, p95 = 0, p99 = 0, p999 = 0, maximum = 0;
    double mean = 0;
};

// 编译期选择实现，避免每帧经过虚函数。两路使用同一负载、序号和三段切分，
// 第一段只给 AA，第二段跨过长度字段，最后一段总能补齐 CRC。
template <bool pooled>
Result measure(const Options& o, bool paced) {
    const uint32_t count = paced ? o.paced : o.burst;
    Result r{paced ? "paced" : "burst", pooled ? "zero_alloc" : "baseline"};
    StaticFrame input;
    input.type = static_cast<uint8_t>(FrameType::kTelemetry);
    input.len = o.bytes;
    for (size_t i = 0; i < input.len; ++i) input.payload[i] = uint8_t(i * 37 + 11);
    Frame legacy;
    if constexpr (!pooled)
        legacy.payload.assign(input.payload.begin(), input.payload.begin() + input.len);
    FrameParser baseline;
    ZeroAllocFrameParser parser;
    FixedFramePool pool(pooled ? 64 : 0);
    std::array<uint8_t, kMaxFrameLen> buffer;
    std::vector<uint64_t> latencies;
    latencies.reserve(count);

    auto run = [&](uint32_t index) {
        input.seq = static_cast<uint8_t>(index);
        // 对照原始输入逐帧检查，单独运行任一路也能发现错序、丢包和数据损坏。
        auto consume = [&](uint8_t type, uint8_t seq, const uint8_t* payload, size_t len) {
            if (type != input.type || seq != input.seq || len != input.len ||
                (len && std::memcmp(payload, input.payload.data(), len)))
                throw std::runtime_error("解码内容不一致");
            uint64_t sum = (uint64_t(type) << 8) | seq;
            for (size_t i = 0; i < len; ++i) sum += payload[i];
            r.checksum = r.checksum * 131 + sum;
            ++r.frames;
        };
        auto split = [&](const uint8_t* data, size_t len) {
            if (len != 8u + input.len) throw std::runtime_error("编码长度错误");
            const size_t cut = 6 + input.len / 2;
            auto feed = [&](const uint8_t* part, size_t n) {
                if constexpr (pooled) {
                    parser.feed_pooled(part, n, pool, [&](PooledFrame f) {
                        consume(f->type, f->seq, f->payload.data(), f->len);
                    });
                } else {
                    for (const auto& f : baseline.feed(part, n))
                        consume(f.type, f.seq, f.payload.data(), f.payload.size());
                }
            };
            feed(data, 1);
            feed(data + 1, cut - 1);
            feed(data + cut, len - cut);
        };
        if constexpr (pooled) {
            const auto n = encode_frame_into(input, buffer.data(), buffer.size());
            split(buffer.data(), n);
        } else {
            legacy.type = input.type;
            legacy.seq = input.seq;
            const auto wire = encode_frame(legacy);
            split(wire.data(), wire.size());
        }
        if (r.frames != uint64_t(index) + 1) throw std::runtime_error("帧数错误");
        checksum_sink = r.checksum;
    };

    for (uint32_t i = 0; i < o.warmup; ++i) run(i);
    r.frames = r.checksum = 0;
    alloc_count = alloc_bytes = 0;
    const auto cpu_start = cpu_us();
    const auto start = raw_ns();
    const auto epoch = steady_clock::now();
    alloc_hook_enabled = hook_available;
    for (uint32_t i = 0; i < count; ++i) {
        const auto before = raw_ns();
        run(i);
        latencies.push_back(raw_ns() - before);
        // 绝对截止时间避免逐帧累积漂移。末帧也补齐周期，休眠计入墙钟而不计入延迟。
        if (paced) std::this_thread::sleep_until(epoch + nanoseconds((i + 1ULL) * 1000000000 / o.hz));
    }
    alloc_hook_enabled = false;
    r.wall = raw_ns() - start;
    r.cpu = cpu_us() - cpu_start;
    r.allocations = alloc_count;
    r.bytes = alloc_bytes;
    r.hwm = hwm_kb();

    // 最近秩法取真实样本，向上取整后换算为从零开始的下标，小样本也不会越界。
    std::sort(latencies.begin(), latencies.end());
    auto rank = [&](uint64_t p) { return latencies[(p * count + 999) / 1000 - 1]; };
    r.minimum = latencies.front();
    r.maximum = latencies.back();
    r.p50 = rank(500);
    r.p95 = rank(950);
    r.p99 = rank(990);
    r.p999 = rank(999);
    for (auto ns : latencies) r.mean += ns;
    r.mean /= count;
    return r;
}

// 标准输出与文件共用一份 JSON 格式。检测器占用分配钩子时用 null 表示未测量。
void report(std::ostream& out, const Options& o, const std::vector<Result>& rows) {
    out.precision(12);
    out << R"({"hz":)" << o.hz << R"(,"paced_count":)" << o.paced
        << R"(,"burst_count":)" << o.burst << R"(,"payload_bytes":)" << o.bytes
        << R"(,"warmup":)" << o.warmup << R"(,"alloc_hook_enabled":)"
        << std::boolalpha << hook_available << R"(,"results":[)";
    bool first = true;
    for (const auto& r : rows) {
        if (!first) out << ',';
        first = false;
        out << '\n' << R"({"mode":")" << r.mode << R"(","impl":")" << r.impl
            << R"(","frames":)" << r.frames << R"(,"checksum":)" << r.checksum
            << R"(,"alloc_count":)" << (hook_available ? std::to_string(r.allocations) : "null")
            << R"(,"alloc_bytes":)" << (hook_available ? std::to_string(r.bytes) : "null")
            << R"(,"wall_ns":)" << r.wall << R"(,"cpu_us":)" << r.cpu
            << R"(,"cpu_percent":)" << r.cpu * 100000.0 / r.wall
            << R"(,"vm_hwm_kb":)" << r.hwm << R"(,"fps":)" << r.frames * 1e9 / r.wall
            << R"(,"latency_ns":{"min":)" << r.minimum << R"(,"p50":)" << r.p50
            << R"(,"p95":)" << r.p95 << R"(,"p99":)" << r.p99 << R"(,"p999":)" << r.p999
            << R"(,"max":)" << r.maximum << R"(,"mean":)" << r.mean << "}}";
    }
    out << "\n]}\n";
}
}  // namespace

int main(int argc, char** argv) {
    try {
        const auto o = parse(argc, argv);
        std::vector<Result> rows;
        for (bool paced : {true, false}) {
            if (o.mode != "all" && o.mode != (paced ? "paced" : "burst")) continue;
            if (o.impl != "zero_alloc") rows.push_back(measure<false>(o, paced));
            if (o.impl != "baseline") {
                auto result = measure<true>(o, paced);
                // 同台时再比一次有序校验和，防止单路消费逻辑出现偏差。
                if (o.impl == "both" && (rows.back().frames != result.frames ||
                                         rows.back().checksum != result.checksum))
                    throw std::runtime_error("两路解码结果不一致");
                rows.push_back(result);
            }
        }
        report(std::cout, o, rows);
        if (o.json) {
            std::ofstream file;
            file.exceptions(std::ios::failbit | std::ios::badbit);
            file.open(o.json);
            report(file, o, rows);
            file.close();
        }
        // 保留异常分配的实测结果，同时让自动化门禁能识别退化。
        for (const auto& r : rows)
            if (std::string_view(r.impl) == "zero_alloc" && r.allocations) return 2;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
