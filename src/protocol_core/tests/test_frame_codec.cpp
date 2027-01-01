#include <gtest/gtest.h>
#include "frame_codec.hpp"

using namespace protocol_core;

TEST(FrameCodecTest, RoundTripNormal) {
    Frame f{0x02, 7, {1, 2, 3, 4}};
    auto raw = encode_frame(f);

    FrameParser parser;
    auto out = parser.feed(raw);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].type, 0x02);
    EXPECT_EQ(out[0].seq, 7);
    EXPECT_EQ(out[0].payload, f.payload);
    EXPECT_EQ(parser.stats().valid_frames, 1u);
}

TEST(FrameCodecTest, EmptyPayload) {
    Frame f{0x01, 1, {}};
    auto raw = encode_frame(f);

    FrameParser parser;
    auto out = parser.feed(raw);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_TRUE(out[0].payload.empty());
}

TEST(FrameCodecTest, StickyPacketsTwoFramesInOneChunk) {
    auto raw1 = encode_frame(Frame{0x01, 1, {0x10}});
    auto raw2 = encode_frame(Frame{0x02, 2, {0x20, 0x21}});
    raw1.insert(raw1.end(), raw2.begin(), raw2.end());

    FrameParser parser;
    auto out = parser.feed(raw1);
    ASSERT_EQ(out.size(), 2u);
    EXPECT_EQ(out[0].seq, 1);
    EXPECT_EQ(out[1].seq, 2);
}

TEST(FrameCodecTest, SplitPacketsOneByteAtATime) {
    auto raw = encode_frame(Frame{0x04, 9, {9, 8, 7, 6, 5}});
    FrameParser parser;
    std::vector<Frame> collected;
    for (uint8_t b : raw) {
        auto part = parser.feed(&b, 1);
        collected.insert(collected.end(), part.begin(), part.end());
    }
    ASSERT_EQ(collected.size(), 1u);
    EXPECT_EQ(collected[0].seq, 9);
}

TEST(FrameCodecTest, RepeatedHeader0xAA0xAA0x55) {
    auto raw = encode_frame(Frame{0x03, 5, {0xFF}});
    std::vector<uint8_t> stream = {0xAA, 0xAA};  // 故意在真帧头前塞两个 0xAA
    stream.insert(stream.end(), raw.begin(), raw.end());

    FrameParser parser;
    auto out = parser.feed(stream);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].type, 0x03);
    EXPECT_EQ(out[0].seq, 5);
}

TEST(FrameCodecTest, CorruptedCrcRejectedAndRecovers) {
    auto bad = encode_frame(Frame{0x02, 1, {1, 2, 3}});
    bad[6] ^= 0xFF;  // 故意改坏一个字节
    auto good = encode_frame(Frame{0x02, 2, {4, 5, 6}});

    bad.insert(bad.end(), good.begin(), good.end());
    FrameParser parser;
    auto out = parser.feed(bad);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].seq, 2);
    EXPECT_EQ(parser.stats().crc_errors, 1u);
}

TEST(FrameCodecTest, OversizedLenRejectedAndRecovers) {
    // 伪造一个 LEN = 500 (超限) 的坏头，后面跟一个正常帧
    std::vector<uint8_t> stream = {0xAA, 0x55, 0x01, 0x01, 0xF4, 0x01};
    auto good = encode_frame(Frame{0x01, 8, {0x42}});
    stream.insert(stream.end(), good.begin(), good.end());

    FrameParser parser;
    auto out = parser.feed(stream);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].seq, 8);
    EXPECT_EQ(parser.stats().invalid_len_errors, 1u);
}
