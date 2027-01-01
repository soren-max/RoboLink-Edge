#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace protocol_core {

constexpr uint8_t kSof1 = 0xAA;
constexpr uint8_t kSof2 = 0x55;
constexpr uint16_t kMaxPayloadLen = 256;

// 帧头仍用原来的字节类型，枚举只定义线上含义，保持旧拆包器和基准不变。
enum class FrameType : uint8_t {
    kTelemetry = 0x01, // MCU 心跳，旧版八字节，扩展版十二字节
    kCmdVel = 0x02,    // 网关下发两个单精度速度
    kCmdEstop = 0x03,  // 急停或复位，附一个原因码
    kAck = 0x04        // MCU 回显指令类型和原序号
};

// 这些结构只在本机使用，线上逐字段编码，避免编译器填充和主机字节序影响协议。
using Bytes = std::vector<uint8_t>;
struct CmdVel { float linear = 0, angular = 0; };
struct Telemetry {
    float linear = 0, angular = 0;
    uint8_t mcu_state = 0, ack_flag = 0;
    uint16_t reserved = 0;
};
struct CmdEstop { uint8_t active = 0, reason = 0; };
struct Ack { uint8_t ack_type = 0, ack_seq = 0, status = 0, mcu_state = 0; };

// 解码先校验长度，失败时调用方应丢弃该帧，尤其不能给看门狗喂心跳。
Bytes pack_cmd_vel(CmdVel v);
bool unpack_cmd_vel(const Bytes& b, CmdVel& v);
Bytes pack_telemetry(Telemetry t, bool extended = true);
bool unpack_telemetry(const Bytes& b, Telemetry& t);
Bytes pack_cmd_estop(CmdEstop e);
bool unpack_cmd_estop(const Bytes& b, CmdEstop& e);
Bytes pack_ack(Ack a);
bool unpack_ack(const Bytes& b, Ack& a);

struct Frame {
    uint8_t type = 0;
    uint8_t seq = 0;
    std::vector<uint8_t> payload;
};

struct ParserStats {
    uint64_t valid_frames = 0;
    uint64_t crc_errors = 0;
    uint64_t invalid_len_errors = 0;
};

// 计算 CRC16-CCITT 差错校验码
uint16_t crc16_ccitt(const uint8_t* data, size_t len);

// 把一帧打包成可以发出去的字节流
std::vector<uint8_t> encode_frame(const Frame& frame);

// 流式状态机拆包器：不管粘包、半包还是乱码，塞进来就能还原完整帧
class FrameParser {
public:
    // 喂入一段字节，返回本次新拼出来的完整帧
    std::vector<Frame> feed(const uint8_t* data, size_t len);
    std::vector<Frame> feed(const std::vector<uint8_t>& bytes);

    void reset();
    const ParserStats& stats() const { return stats_; }

private:
    enum class State {
        WAIT_SOF1,
        WAIT_SOF2,
        READ_TYPE,
        READ_SEQ,
        READ_LEN_LO,
        READ_LEN_HI,
        READ_PAYLOAD,
        READ_CRC_LO,
        READ_CRC_HI
    };

    State state_ = State::WAIT_SOF1;
    uint8_t type_ = 0;
    uint8_t seq_ = 0;
    uint8_t len_lo_ = 0;
    uint16_t expected_len_ = 0;
    std::vector<uint8_t> payload_;
    uint8_t crc_lo_ = 0;
    ParserStats stats_{};
};

}  // namespace protocol_core
