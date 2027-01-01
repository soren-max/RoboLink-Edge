#include "frame_codec.hpp"
#include <cstring>
#include <limits>

namespace protocol_core {
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);

// memcpy 保留浮点位模式，避免 ARM 上未对齐解引用和严格别名违规。
// 移位按低字节优先读写，大小端主机生成相同线序。
static void append_float(Bytes& b, float v) {
    uint32_t bits;
    std::memcpy(&bits, &v, sizeof(bits));
    for (unsigned i = 0; i < 32; i += 8) b.push_back(static_cast<uint8_t>(bits >> i));
}

static float read_float(const uint8_t* p) {
    uint32_t bits = 0;
    for (unsigned i = 0; i < 4; ++i) bits |= uint32_t(p[i]) << (8 * i);
    float v;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
}

Bytes pack_cmd_vel(CmdVel v) {
    Bytes b;
    b.reserve(8);
    append_float(b, v.linear);
    append_float(b, v.angular);
    return b;
}

bool unpack_cmd_vel(const Bytes& b, CmdVel& v) {
    if (b.size() != 8) return false;
    v = {read_float(b.data()), read_float(b.data() + 4)};
    return true;
}

// 扩展字段追加在速度之后，解旧帧时重新清零，避免沿用上一帧状态。
Bytes pack_telemetry(Telemetry t, bool extended) {
    auto b = pack_cmd_vel({t.linear, t.angular});
    if (extended) {
        b.push_back(t.mcu_state);
        b.push_back(t.ack_flag);
        b.push_back(static_cast<uint8_t>(t.reserved));
        b.push_back(static_cast<uint8_t>(t.reserved >> 8));
    }
    return b;
}

bool unpack_telemetry(const Bytes& b, Telemetry& t) {
    if (b.size() != 8 && b.size() != 12) return false;
    t = {read_float(b.data()), read_float(b.data() + 4)};
    if (b.size() == 12) {
        t.mcu_state = b[8];
        t.ack_flag = b[9];
        t.reserved = b[10] | (uint16_t(b[11]) << 8);
    }
    return true;
}

// 未定义的动作码不能被当成复位，确认帧中的序号属于被确认的指令。
Bytes pack_cmd_estop(CmdEstop e) { return {e.active, e.reason}; }
bool unpack_cmd_estop(const Bytes& b, CmdEstop& e) {
    if (b.size() != 2 || b[0] > 1) return false;
    e = {b[0], b[1]};
    return true;
}

Bytes pack_ack(Ack a) { return {a.ack_type, a.ack_seq, a.status, a.mcu_state}; }
bool unpack_ack(const Bytes& b, Ack& a) {
    if (b.size() != 4) return false;
    a = {b[0], b[1], b[2], b[3]};
    return true;
}
}  // namespace protocol_core
