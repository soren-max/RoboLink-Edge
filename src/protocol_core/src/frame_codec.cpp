#include "frame_codec.hpp"

#include <stdexcept>

namespace protocol_core {

uint16_t crc16_ccitt(const uint8_t* data, size_t len) {
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; ++i) {
        crc ^= static_cast<uint16_t>(data[i]) << 8;
        for (int bit = 0; bit < 8; ++bit) {
            if (crc & 0x8000) {
                crc = static_cast<uint16_t>((crc << 1) ^ 0x1021);
            } else {
                crc = static_cast<uint16_t>(crc << 1);
            }
        }
    }
    return crc;
}

std::vector<uint8_t> encode_frame(const Frame& frame) {
    if (frame.payload.size() > kMaxPayloadLen) {
        throw std::invalid_argument("payload exceeds kMaxPayloadLen");
    }

    const uint16_t len = static_cast<uint16_t>(frame.payload.size());
    std::vector<uint8_t> out;
    out.reserve(8 + len);

    // 1. 帧头
    out.push_back(kSof1);
    out.push_back(kSof2);

    // 2. 参与 CRC 校验的部分：type + seq + len(小端) + payload
    const size_t crc_start = out.size();
    out.push_back(frame.type);
    out.push_back(frame.seq);
    out.push_back(static_cast<uint8_t>(len & 0xFF));         // 小端低字节
    out.push_back(static_cast<uint8_t>((len >> 8) & 0xFF));  // 小端高字节
    out.insert(out.end(), frame.payload.begin(), frame.payload.end());

    // 3. 尾巴贴上 CRC16(小端)
    const uint16_t crc = crc16_ccitt(out.data() + crc_start, out.size() - crc_start);
    out.push_back(static_cast<uint8_t>(crc & 0xFF));
    out.push_back(static_cast<uint8_t>((crc >> 8) & 0xFF));
    return out;
}

void FrameParser::reset() {
    state_ = State::WAIT_SOF1;
    payload_.clear();
}

std::vector<Frame> FrameParser::feed(const std::vector<uint8_t>& bytes) {
    return feed(bytes.data(), bytes.size());
}

std::vector<Frame> FrameParser::feed(const uint8_t* data, size_t len) {
    std::vector<Frame> frames;
    if (!data || len == 0) return frames;

    for (size_t i = 0; i < len; ++i) {
        const uint8_t b = data[i];
        switch (state_) {
            case State::WAIT_SOF1:
                if (b == kSof1) state_ = State::WAIT_SOF2;
                break;

            case State::WAIT_SOF2:
                if (b == kSof2) {
                    state_ = State::READ_TYPE;
                } else if (b == kSof1) {
                    // 关键细节：遇到 0xAA 0xAA 0x55 时，留在 WAIT_SOF2！
                    state_ = State::WAIT_SOF2;
                } else {
                    state_ = State::WAIT_SOF1;
                }
                break;

            case State::READ_TYPE:
                type_ = b;
                state_ = State::READ_SEQ;
                break;

            case State::READ_SEQ:
                seq_ = b;
                state_ = State::READ_LEN_LO;
                break;

            case State::READ_LEN_LO:
                len_lo_ = b;
                state_ = State::READ_LEN_HI;
                break;

            case State::READ_LEN_HI:
                expected_len_ = static_cast<uint16_t>(len_lo_) |
                                (static_cast<uint16_t>(b) << 8);
                if (expected_len_ > kMaxPayloadLen) {
                    ++stats_.invalid_len_errors;
                    state_ = State::WAIT_SOF1;
                } else if (expected_len_ == 0) {
                    payload_.clear();
                    state_ = State::READ_CRC_LO;
                } else {
                    payload_.clear();
                    payload_.reserve(expected_len_);
                    state_ = State::READ_PAYLOAD;
                }
                break;

            case State::READ_PAYLOAD:
                payload_.push_back(b);
                if (payload_.size() == expected_len_) {
                    state_ = State::READ_CRC_LO;
                }
                break;

            case State::READ_CRC_LO:
                crc_lo_ = b;
                state_ = State::READ_CRC_HI;
                break;

            case State::READ_CRC_HI: {
                const uint16_t recv_crc = static_cast<uint16_t>(crc_lo_) |
                                          (static_cast<uint16_t>(b) << 8);
                std::vector<uint8_t> check_buf;
                check_buf.reserve(4 + payload_.size());
                check_buf.push_back(type_);
                check_buf.push_back(seq_);
                check_buf.push_back(static_cast<uint8_t>(expected_len_ & 0xFF));
                check_buf.push_back(static_cast<uint8_t>((expected_len_ >> 8) & 0xFF));
                check_buf.insert(check_buf.end(), payload_.begin(), payload_.end());

                if (crc16_ccitt(check_buf.data(), check_buf.size()) == recv_crc) {
                    ++stats_.valid_frames;
                    frames.push_back(Frame{type_, seq_, payload_});
                } else {
                    ++stats_.crc_errors;
                }
                state_ = State::WAIT_SOF1;
                break;
            }
        }
    }
    return frames;
}

}  // namespace protocol_core
