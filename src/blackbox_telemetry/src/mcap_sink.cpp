#include "mcap_sink.hpp"
#include <foxglove/channel.hpp>
#include <foxglove/context.hpp>
#include <foxglove/mcap.hpp>
#include <foxglove/websocket.hpp>
#include <hv/json.hpp>
#include <algorithm>
#include <filesystem>
#include <iostream>
#include <map>
#include <stdexcept>
#include <system_error>
#include <cstdio>
#include <fcntl.h>

namespace blackbox_telemetry {
namespace {
namespace fg = foxglove;
namespace fs = std::filesystem;
using Json = nlohmann::json;

// 统一检查 SDK 返回值。后台线程捕获异常并记账，避免单次磁盘错误终止整个进程。
void check(fg::FoxgloveError error) {
    if (error != fg::FoxgloveError::Ok) throw std::runtime_error(fg::strerror(error));
}

template<class T>
T take(fg::FoxgloveResult<T> result) {
    if (!result) throw std::runtime_error(fg::strerror(result.error()));
    return std::move(*result);
}

// 描述字段类型供 Studio 识别数值曲线。常量具有静态生命周期，SDK 取字节视图时不会悬空。
constexpr std::string_view telemetry_schema = R"({
 "type":"object","properties":{
 "timestamp_ms":{"type":"integer"},"mcu_seq":{"type":"integer"},
 "linear_vel":{"type":"number"},"angular_vel":{"type":"number"},
 "cmd_linear_vel":{"type":"number"},"cmd_angular_vel":{"type":"number"},
 "link_state":{"type":"integer"},"estop_latched":{"type":"integer"},
 "mcu_state":{"type":"integer"},"crc_error_count":{"type":"integer"},
 "shm_drop_count":{"type":"integer"}}})";
constexpr std::string_view event_schema = R"({
 "type":"object","properties":{
 "trigger_reason":{"type":"string"},"trigger_ms":{"type":"integer"},
 "pre_frames":{"type":"integer"},"post_frames":{"type":"integer"},
 "span_ms":{"type":"integer"}}})";

fg::RawChannel channel(const fg::Context& context, const char* topic, const char* name,
                       std::string_view schema) {
    fg::Schema descriptor{name, "jsonschema", reinterpret_cast<const std::byte*>(schema.data()),
                          schema.size()};
    return take(fg::RawChannel::create(topic, "json", descriptor, context));
}

fg::RawChannel telemetry(const fg::Context& context) {
    return channel(context, "/robolink/telemetry", "RoboLinkTelemetry", telemetry_schema);
}

// 每个输出流独立维护时间下界，防止系统校时或缺失实时时钟造成回放倒退。
uint64_t timestamp(const Sample& s, uint64_t& last) {
    const uint64_t ns = s.wall_time_ns ? s.wall_time_ns : s.timestamp_ms * 1000000ULL;
    last = std::max(last, ns);
    return last;
}

void send_json(fg::RawChannel& target, const Json& value, uint64_t time) {
    const auto bytes = value.dump();
    check(target.log(reinterpret_cast<const std::byte*>(bytes.data()), bytes.size(), time));
}

// 实时与回放共用同一编码器，字段、单位和数值类型保持一致。
void send_sample(fg::RawChannel& target, const Sample& s, uint64_t time) {
    send_json(target, {{"timestamp_ms", s.timestamp_ms}, {"mcu_seq", s.mcu_seq},
        {"linear_vel", s.linear_vel}, {"angular_vel", s.angular_vel},
        {"cmd_linear_vel", s.cmd_linear_vel}, {"cmd_angular_vel", s.cmd_angular_vel},
        {"link_state", s.link_state}, {"estop_latched", s.estop_latched},
        {"mcu_state", s.mcu_state}, {"crc_error_count", s.crc_error_count},
        {"shm_drop_count", s.shm_drop_count}}, time);
}

std::string write_dump(const std::string& dir, const BlackboxDumpJob& job) {
    fs::create_directories(dir);
    const std::string reason = reason_name(job.reason);
    const auto path = (fs::path(dir) / ("blackbox_" + reason + "_" +
                                       std::to_string(job.trigger_ms) + ".mcap")).string();
    const auto tmp = path + ".tmp";
    // 每个文件单独建上下文，确保实时发布不会串入回放，历史帧也不会广播到客户端。
    fg::McapWriterOptions options;
    options.context = fg::Context::create();
    options.path = tmp;
    options.compression = fg::McapCompression::Zstd;
    auto writer = take(fg::McapWriter::create(options));
    try {
        auto data = telemetry(options.context);
        auto event = channel(options.context, "/robolink/fault_event", "RoboLinkFault", event_schema);
        const std::map<std::string, std::string> meta{
            {"platform", "linux-x86_64"}, {"trigger_reason", reason},
            {"pre_ms", std::to_string(job.pre_ms)}, {"post_ms", std::to_string(job.post_ms)},
            {"sample_count", std::to_string(job.samples.size())}};
        check(writer.writeMetadata("robolink", meta.begin(), meta.end()));

        // 在前后窗口交界处插入事件，手动触发断流时也能单独留下事件记录。
        uint64_t last = 0;
        for (size_t i = 0; i < job.pre_frames; ++i)
            send_sample(data, job.samples[i], timestamp(job.samples[i], last));
        uint64_t event_ns = job.trigger_ms * 1000000ULL;
        if (job.post_frames()) {
            const auto& first = job.samples[job.pre_frames];
            // 手动信号可能领先于积压样本，时间差不得发生无符号下溢。
            const auto delta = (std::max(first.timestamp_ms, job.trigger_ms) - job.trigger_ms)
                               * 1000000ULL;
            if (first.wall_time_ns > delta) event_ns = first.wall_time_ns - delta;
        } else if (job.pre_frames) {
            event_ns = last + (job.trigger_ms - job.samples.back().timestamp_ms) * 1000000ULL;
        }
        last = std::max(last, event_ns);
        send_json(event, {{"trigger_reason", reason}, {"trigger_ms", job.trigger_ms},
            {"pre_frames", job.pre_frames}, {"post_frames", job.post_frames()},
            {"span_ms", job.span_ms()}}, last);
        for (size_t i = job.pre_frames; i < job.samples.size(); ++i)
            send_sample(data, job.samples[i], timestamp(job.samples[i], last));

        // 先关闭以写完索引和尾部，再在同一目录原子改名。重名时保护已有故障文件。
        check(writer.close());
        if (::renameat2(AT_FDCWD, tmp.c_str(), AT_FDCWD, path.c_str(), RENAME_NOREPLACE))
            throw std::system_error(errno, std::generic_category(), "发布 MCAP 失败");
    } catch (...) {
        std::error_code ignored;
        fs::remove(tmp, ignored);
        throw;
    }
    return path;
}
}  // namespace

AsyncMcapBlackboxWriter::AsyncMcapBlackboxWriter(std::string dir, size_t capacity)
    : out_dir_(std::move(dir)), capacity_(capacity), worker_(&AsyncMcapBlackboxWriter::run, this) {}

AsyncMcapBlackboxWriter::~AsyncMcapBlackboxWriter() { shutdown(); }

bool AsyncMcapBlackboxWriter::enqueue(DumpJob job) {
    if (!job) return false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_ || jobs_.size() >= capacity_) {
            ++stats_.failed_dumps;
            return false;
        }
        jobs_.push_back(std::move(job));
    }
    wake_.notify_one();
    return true;
}

WriterStats AsyncMcapBlackboxWriter::stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

void AsyncMcapBlackboxWriter::shutdown(DumpJob final_job) {
    {
        std::unique_lock<std::mutex> lock(mutex_);
        if (final_job && !stopping_ && capacity_) {
            // 此时消费循环已经结束，允许等待慢盘，不占用额外的队列槽位。
            wake_.wait(lock, [this] { return jobs_.size() < capacity_; });
            jobs_.push_back(std::move(final_job));
        } else if (final_job) {
            ++stats_.failed_dumps;
        }
        stopping_ = true;
    }
    // 锁外等待线程排空任务，避免工作线程取锁与主线程等待互相死锁。
    wake_.notify_one();
    if (worker_.joinable()) worker_.join();
}

void AsyncMcapBlackboxWriter::run() {
    for (;;) {
        DumpJob job;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            // 谓词处理虚假唤醒，停机时仍优先取完队列里的现场。
            wake_.wait(lock, [this] { return stopping_ || !jobs_.empty(); });
            if (jobs_.empty()) return;
            job = std::move(jobs_.front());
            jobs_.pop_front();
        }
        wake_.notify_one();
        // 压缩、文件操作和日志全部放在锁外，慢盘不会拖住共享内存消费者。
        try {
            auto path = write_dump(out_dir_, *job);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                stats_.last_output_path = path;
                ++stats_.completed_dumps;
            }
            std::cout << "[BLACKBOX] DUMPED path=" << path << " reason=" << reason_name(job->reason)
                      << " frames=" << job->samples.size() << " span_ms=" << job->span_ms() << std::endl;
        } catch (const std::exception& e) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                ++stats_.failed_dumps;
            }
            std::cerr << "[BLACKBOX] FAILED " << e.what() << std::endl;
        }
    }
}

struct FoxgloveLiveBridge::Impl {
    fg::Context context = fg::Context::create();
    fg::WebSocketServer server;
    fg::RawChannel data;
    uint64_t last = 0;

    // 只绑定本机回环地址，避免未经配置就在外部网络公开遥测。
    static fg::WebSocketServerOptions configure(uint16_t port, const fg::Context& context) {
        fg::WebSocketServerOptions opts;
        opts.context = context;
        opts.host = "127.0.0.1";
        opts.port = port;
        return opts;
    }
    explicit Impl(uint16_t port)
        : server(take(fg::WebSocketServer::create(configure(port, context)))),
          data(telemetry(context)) {}
    ~Impl() { server.stop(); }
};

FoxgloveLiveBridge::FoxgloveLiveBridge(uint16_t port) : impl_(std::make_unique<Impl>(port)) {}
FoxgloveLiveBridge::~FoxgloveLiveBridge() = default;

void FoxgloveLiveBridge::publish(const Sample& sample) {
    // 没有订阅者时跳过 JSON 编码，节省嵌入式设备的 CPU 时间。
    if (impl_->data.hasSinks())
        send_sample(impl_->data, sample, timestamp(sample, impl_->last));
}
}  // namespace blackbox_telemetry
