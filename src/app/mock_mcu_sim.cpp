#include "serial_app.hpp"
#include <cmath>
#include <iostream>

namespace {
using namespace protocol_core;
using namespace serial_app;

// 模拟底盘只在此事件循环中修改速度，定时心跳读取的就是执行后的状态。
struct MockMcu {
    SerialEndpoint io;
    Telemetry state{};

    void receive(const Frame& frame) {
        uint8_t status = 0;
        if (frame.type == static_cast<uint8_t>(FrameType::kCmdVel)) {
            CmdVel v;
            if (!unpack_cmd_vel(frame.payload, v)) return;
            if (state.mcu_state || !std::isfinite(v.linear) || !std::isfinite(v.angular)) {
                status = 1; // 急停中拒绝运动，仍回确认，便于网关区分拒绝和丢包
            } else {
                state.linear = v.linear;
                state.angular = v.angular;
            }
        } else if (frame.type == static_cast<uint8_t>(FrameType::kCmdEstop)) {
            CmdEstop e;
            if (!unpack_cmd_estop(frame.payload, e)) return;
            state.mcu_state = e.active;
            state.linear = state.angular = 0; // 解除锁存也不能恢复旧速度
            if (e.active) std::cout << "[MCU] ESTOP ACTIVE -> vel=(0,0)" << std::endl;
            else std::cout << "[MCU] ESTOP CLEAR" << std::endl;
        } else {
            return;
        }
        io.send(FrameType::kAck, pack_ack({frame.type, frame.seq, status, state.mcu_state}));
        state.ack_flag = 1;
    }

    void run(const char* device, int baud, int rate) {
        io.open(device, baud);
        hal_linux::TimerFd timer;
        timer.arm_periodic_ns(1000000000ULL / rate);
        io.loop.add_fd_et(timer.fd());
        while (running) {
            io.loop.wait_once(-1, [&](int fd, uint32_t events) {
                if (fd == timer.fd()) {
                    timer.drain();
                    io.send(FrameType::kTelemetry, pack_telemetry(state));
                    state.ack_flag = 0;
                    return;
                }
                // 对端拔线时退出模拟器，避免挂断事件不断触发空转。
                Bytes bytes;
                if ((events & (EPOLLHUP | EPOLLERR)) ||
                    ((events & EPOLLIN) && !hal_linux::drain_nonblocking_fd(fd, bytes))) {
                    io.disconnect();
                    running = 0;
                    return;
                }
                for (const auto& frame : io.parser.feed(bytes)) receive(frame);
                if (events & EPOLLOUT) io.flush();
            });
        }
    }
};
}  // namespace

int main(int argc, char** argv) try {
    if (argc < 2) throw std::invalid_argument("用法 mock_mcu_sim <serial_dev> [--rate 20] [--baud 115200]");
    int baud = 115200, rate = 20;
    for (int i = 2; i < argc; i += 2) {
        std::string_view arg = argv[i];
        if (i + 1 >= argc) throw std::invalid_argument("缺少参数值");
        if (arg == "--baud") baud = serial_app::positive(argv[i+1], 921600);
        else if (arg == "--rate") rate = serial_app::positive(argv[i+1], 1000);
        else throw std::invalid_argument("未知参数");
    }
    serial_app::install_signals();
    MockMcu mcu;
    mcu.run(argv[1], baud, rate);
    return 0;
} catch (const std::exception& e) {
    std::cerr << "[MCU] " << e.what() << '\n';
    return 1;
}
