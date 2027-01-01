#pragma once

#include "pretrigger_buffer.hpp"
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

namespace blackbox_telemetry {
struct WriterStats {
    uint64_t completed_dumps = 0, failed_dumps = 0;
    std::string last_output_path;
};

class AsyncMcapBlackboxWriter {
public:
    explicit AsyncMcapBlackboxWriter(std::string out_dir, size_t capacity = 8);
    ~AsyncMcapBlackboxWriter();
    // 队满拒绝新任务并记失败，绝不等待磁盘。单一控制线程负责停机和回收。
    bool enqueue(DumpJob job);
    // 仅退出路径可以等待队列腾出空位，保证最后一份现场也由后台线程写完。
    void shutdown(DumpJob final_job = {});
    WriterStats stats() const;

private:
    void run();
    std::string out_dir_;
    size_t capacity_;
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<DumpJob> jobs_;
    bool stopping_ = false;
    WriterStats stats_;
    // 线程必须最后构造，否则可能在互斥锁或队列初始化前访问它们。
    std::thread worker_;
};

// 用不透明实现隐藏 SDK 头文件，调用方无需依赖第三方类型或了解销毁顺序。
class FoxgloveLiveBridge {
public:
    explicit FoxgloveLiveBridge(uint16_t port = 8765);
    ~FoxgloveLiveBridge();
    void publish(const Sample& sample);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}  // namespace blackbox_telemetry
