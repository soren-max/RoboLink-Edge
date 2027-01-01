#include "control_arbiter.hpp"
#include "northbound_server.hpp"
#include "serial_app.hpp"
#include <algorithm>
#include <cmath>
#include <ctime>
#include <iostream>

namespace {
using namespace gateway_service;
using namespace protocol_core;
using namespace serial_app;

// 持续时间使用单调时钟，实时时钟仅记录在遥测里，校时不能改变租约有效期。
uint64_t clock_ns(clockid_t id) {
    timespec ts{};
    if (::clock_gettime(id, &ts)) throw std::runtime_error("读取系统时间失败");
    return uint64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}
uint64_t now_ms() { return clock_ns(CLOCK_MONOTONIC) / 1000000; }

struct Options {
    std::string device;
    std::string shm = "/robolink_telemetry";
    int port = 18080, baud = 115200;
    bool http = true;
};

Options parse_options(int argc, char** argv) {
    if (argc < 2) throw std::invalid_argument(
        "用法 gateway_daemon <serial_dev> [--port 18080] [--shm /robolink_telemetry] [--baud 115200] [--no-http]");
    Options opt;
    opt.device = argv[1];
    for (int i = 2; i < argc; ++i) {
        std::string_view key = argv[i];
        if (key == "--no-http") opt.http = false;
        else if (++i >= argc) throw std::invalid_argument("缺少参数值");
        else if (key == "--port") opt.port = positive(argv[i], 65535);
        else if (key == "--baud") opt.baud = positive(argv[i], 921600);
        else if (key == "--shm") opt.shm = argv[i];
        else throw std::invalid_argument("未知参数");
    }
    return opt;
}

// 整个控制状态只由 epoll 线程写。网络线程只能投递命令、读取快照。
class Gateway {
    Options opt_;
    SerialEndpoint io_;
    hal_linux::EventFd event_;
    hal_linux::TimerFd timer_;
    CommandQueue<ControlCommand> commands_;
    GatewayStatusSnapshot snapshot_;
    GatewayStatus status_;
    Watchdog watchdog_{{200, 150, 2000, 3}};
    ControlArbiter arbiter_;
    ipc_core::ShmChannel<ipc_core::TelemetrySample, 1024> shm_;
    LinkState link_ = LinkState::RECOVERING;
    bool seen_ = false;
    uint64_t retry_at_ = 0, delay_ = 100;
    uint64_t next_estop_retry_ = 0;
    uint8_t stop_reason_ = 1;

    // 手动急停也发布红灯，但保留独立的看门狗状态，供客户端判断何时可复位。
    void publish(uint64_t now, bool record) {
        auto& s = status_.sample;
        s.timestamp_ms = now;
        s.wall_time_ns = clock_ns(CLOCK_REALTIME);
        s.estop_latched = arbiter_.estop_latched();
        s.link_state = static_cast<uint8_t>(s.estop_latched ? LinkState::ESTOP : link_);
        s.cmd_linear_vel = arbiter_.target().linear;
        s.cmd_angular_vel = arbiter_.target().angular;
        s.crc_error_count = io_.parser.stats().crc_errors;
        s.shm_drop_count = shm_.drop_count();
        if (record && !shm_.push(s)) s.shm_drop_count = shm_.drop_count();
        status_.watchdog_state = static_cast<uint8_t>(link_);
        status_.owner = arbiter_.lease_owner();
        status_.priority = arbiter_.priority();
        status_.expires_ms = arbiter_.expires_ms();
        snapshot_.publish(status_);
    }

    // 断线后立即摘除 fd。只有成功收到心跳才重置退避，避免反复打开已挂断的设备。
    void offline(uint64_t now, const char* why) {
        if (io_.serial.is_open()) io_.disconnect();
        seen_ = false;
        retry_at_ = now + delay_;
        delay_ = std::min<uint64_t>(delay_ * 2, 2000);
        std::cerr << "[GW] " << why << "，等待串口重连\n";
        link_ = LinkState::ESTOP;
        arbiter_.tick(now, link_);
        arbiter_.take_action(); // 当前无可写设备，重连时重新下发锁存状态
        publish(now, true);
    }

    void reconnect(uint64_t now) {
        try {
            io_.open(opt_.device, opt_.baud);
            // 丢弃断线前的速度，重连第一帧明确要求底盘保持停止。
            io_.send(FrameType::kCmdEstop, pack_cmd_estop({1, 1}));
            std::cerr << "[GW] 串口已重连\n";
        } catch (const std::runtime_error& e) {
            offline(now, e.what());
        }
    }

    bool apply(uint64_t now) {
        auto action = arbiter_.take_action();
        if (!action) return true;
        const bool stop = action->type == FrameType::kCmdEstop && action->estop.active;
        if (stop) {
            stop_reason_ = action->estop.reason;
            next_estop_retry_ = now + 100;
        }
        if (io_.serial.is_open()) {
            try {
                if (stop) io_.tx.discard_unsent();
                io_.send(action->type, action->type == FrameType::kCmdVel
                    ? pack_cmd_vel(action->velocity) : pack_cmd_estop(action->estop));
            } catch (const std::runtime_error& e) {
                offline(now, e.what());
                return stop;
            }
        }
        if (stop) publish(now, true);
        return true;
    }

    // 在心跳刷新和外部指令之前也检查时间，防止同一批就绪事件绕过超时边界。
    void tick(uint64_t now) {
        link_ = watchdog_.tick(now);
        if (!io_.serial.is_open()) link_ = LinkState::ESTOP;
        else if (!seen_ && link_ == LinkState::OK) link_ = LinkState::RECOVERING;
        arbiter_.tick(now, link_);
        apply(now);
    }

    int arbitrate(const ControlCommand& c, uint64_t now) {
        bool ok = false;
        switch (c.op) {
        case Operation::Acquire:
            ok = arbiter_.acquire_lease(c.client_id, c.priority, c.ttl_ms, now);
            if (!ok) return 409;
            break;
        case Operation::Renew:
            ok = arbiter_.renew_lease(c.client_id, c.ttl_ms, now);
            break;
        case Operation::Release:
            ok = arbiter_.release_lease(c.client_id, now);
            break;
        case Operation::Velocity:
            ok = arbiter_.submit_cmd_vel(c.client_id, c.linear, c.angular, link_, now);
            break;
        case Operation::Estop:
            ok = arbiter_.trigger_estop(c.client_id, c.reason, now);
            break;
        case Operation::Clear:
            ok = arbiter_.clear_estop(c.client_id, link_, now);
            break;
        }
        if (!ok) return 403;
        return apply(now) ? 200 : 503;
    }

    void process_commands() {
        event_.drain();
        ControlCommand c;
        while (commands_.try_pop(c)) {
            if (c.reply->claimed.exchange(true)) continue;
            const auto now = now_ms();
            tick(now);
            int result = arbitrate(c, now);
            publish(now, false);
            c.reply->result.set_value(result); // 返回前发布快照，随后查询能看到本次仲裁
        }
    }

    void receive(const Frame& f, uint64_t now) {
        auto& s = status_.sample;
        if (f.type == static_cast<uint8_t>(FrameType::kAck)) {
            Ack ack;
            if (!unpack_ack(f.payload, ack)) return;
            ++s.rx_total;
            ++status_.ack_count;
            status_.ack_type = ack.ack_type;
            status_.ack_seq = ack.ack_seq;
            status_.ack_status = ack.status;
            s.mcu_state = ack.mcu_state;
            publish(now, false);
            return; // ACK 不能代替遥测心跳
        }
        Telemetry t;
        if (f.type != static_cast<uint8_t>(FrameType::kTelemetry) ||
            !unpack_telemetry(f.payload, t) || !std::isfinite(t.linear) ||
            !std::isfinite(t.angular) || t.mcu_state > 1) return;
        seen_ = true;
        delay_ = 100;
        watchdog_.on_heartbeat(now);
        link_ = watchdog_.state();
        ++s.rx_total;
        s.mcu_seq = f.seq;
        s.linear_vel = t.linear;
        s.angular_vel = t.angular;
        s.mcu_state = t.mcu_state;
        // MCU 晚启动或复位会清空接收缓冲。扩展心跳仍报告运行时限频补发急停，
        // 旧版八字节帧没有状态位，不能据此认定急停丢失。
        if (f.payload.size() == 12 && !t.mcu_state && arbiter_.estop_latched() &&
            now >= next_estop_retry_) {
            arbiter_.trigger_estop("resync", stop_reason_, now);
            apply(now);
        } else {
            publish(now, true);
        }
    }

    void ready(int fd, uint32_t events) {
        const auto now = now_ms();
        if (fd == event_.fd()) {
            process_commands();
        } else if (fd == timer_.fd()) {
            timer_.drain();
            if (!io_.serial.is_open() && now >= retry_at_) reconnect(now);
            tick(now);
            publish(now, false);
        } else if (fd == io_.serial.fd()) {
            Bytes bytes;
            if ((events & (EPOLLHUP | EPOLLERR)) ||
                ((events & EPOLLIN) && !hal_linux::drain_nonblocking_fd(fd, bytes))) {
                offline(now, "串口断联");
                return;
            }
            tick(now);
            if (!io_.serial.is_open()) return;
            for (const auto& f : io_.parser.feed(bytes)) {
                receive(f, now);
                if (!io_.serial.is_open()) return;
            }
            if (events & EPOLLOUT) {
                try {
                    io_.flush();
                } catch (const std::runtime_error& e) {
                    offline(now, e.what());
                }
            }
        }
    }

public:
    explicit Gateway(Options opt) : opt_(std::move(opt)), shm_(opt_.shm, true) {}
    void run() {
        io_.open(opt_.device, opt_.baud);
        timer_.arm_periodic(20);
        io_.loop.add_fd_et(timer_.fd());
        io_.loop.add_fd_et(event_.fd());
        auto now = now_ms();
        tick(now);
        publish(now, false);
        // 局部对象先于 Gateway 成员析构，异常退出也会等待网络线程停止。
        std::unique_ptr<NorthboundServer> server;
        if (opt_.http) server = std::make_unique<NorthboundServer>(opt_.port, commands_, event_, snapshot_);
        while (running) {
            io_.loop.wait_once(-1, [this](int fd, uint32_t events) { ready(fd, events); });
        }
        // 正常退出也尽力停车，不能把最后一次非零速度留给仍在运行的底盘。
        arbiter_.trigger_estop("shutdown", 2, now_ms());
        apply(now_ms());
    }
};
}  // namespace

int main(int argc, char** argv) try {
    serial_app::install_signals();
    Gateway(parse_options(argc, argv)).run();
    return 0;
} catch (const std::exception& e) {
    std::cerr << "[GW] " << e.what() << '\n';
    return 1;
}
