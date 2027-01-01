// ============================================================================
// 文件功能：协议解析器（ZeroAllocFrameParser + Baseline FrameParser）百万次畸形报文 Fuzz 模糊测试
// 面试考点：
//   1. 确定性 Fuzz（固定 std::mt19937 种子）保证任意发现的边界缺陷 100% 可复现；
//   2. 覆盖串口真实野数据 5 大畸形形态：纯随机字节流、截断残缺帧、超长 LEN(>256)、
//      重复假帧头 0xAA 0xAA 0x55 噪声、1-bit 翻转破坏 CRC 变异帧；
//   3. 在 ENABLE_ASAN=ON（ASan + UBSan）下跑满 100 万次验证：0 崩溃、0 越界、
//      0 未定义行为、0 内存泄漏，且畸形流之后注入合法帧 100% 重同步恢复。
// ============================================================================

#include "frame_codec.hpp"
#include "zero_alloc_codec.hpp"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <random>
#include <string>
#include <vector>

namespace {

using protocol_core::FixedFramePool;
using protocol_core::Frame;
using protocol_core::FrameParser;
using protocol_core::FrameType;
using protocol_core::kMaxFrameLen;
using protocol_core::kMaxPayloadLen;
using protocol_core::kSof1;
using protocol_core::kSof2;
using protocol_core::StaticFrame;
using protocol_core::ZeroAllocFrameParser;

// 固定随机种子：保证每次 CI / 复现运行投喂的畸形字节序列完全一致
constexpr uint32_t kFixedFuzzSeed = 20270101u;

// 读取环境变量 ROBOLINK_FUZZ_ITERS（默认 100,000 保证日常 ctest 快速通过；压测传 1,000,000）
uint64_t get_fuzz_iterations() {
    const char* env = std::getenv("ROBOLINK_FUZZ_ITERS");
    if (!env || env[0] == '\0') {
        return 100000ULL;
    }
    char* end = nullptr;
    const unsigned long long val = std::strtoull(env, &end, 10);
    if (end == env || *end != '\0' || val == 0ULL) {
        return 100000ULL;
    }
    return static_cast<uint64_t>(val);
}

// 检测当前是否处于 ASan 编译模式，写入报告 JSON 方便追溯验证环境
constexpr bool is_asan_enabled() {
#if defined(__SANITIZE_ADDRESS__)
    return true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
    return true;
#else
    return false;
#endif
#else
    return false;
#endif
}

// 构造一帧带有固定特征载荷的合法探针帧，用于校验畸形流后的 100% 重同步恢复
void build_probe_frame(uint8_t seq, std::array<uint8_t, kMaxFrameLen>& wire_out, size_t& wire_len,
                       std::array<uint8_t, 12>& expected_payload) {
    expected_payload = {
        0x10, 0x20, 0x30, 0x40,
        seq,  static_cast<uint8_t>(seq ^ 0xA5u), 0x77, 0x88,
        0x01, 0x02, 0x03, 0x04
    };
    wire_len = protocol_core::encode_frame_into(
        static_cast<uint8_t>(FrameType::kTelemetry),
        seq,
        expected_payload.data(),
        static_cast<uint16_t>(expected_payload.size()),
        wire_out.data(),
        wire_out.size());
    ASSERT_GT(wire_len, 0U);
}

// 生成 5 类畸形报文样本（直接写入复用的缓冲，避免测试框架自身产生无关堆抖动）
enum class MalformedKind : uint8_t {
    kRandomBytes = 0,     // 纯随机字节流
    kTruncatedFrame = 1,  // 合法帧被半路截断
    kOversizedLen = 2,    // 越界 LEN 字段 (>256)
    kRepeatedFakeSof = 3, // 重复 0xAA 0xAA 0x55 假帧头噪声
    kBitflipMutated = 4   // 合法帧随机翻转 1 bit 破坏 CRC/数据
};

void generate_malformed(std::mt19937& rng, MalformedKind kind, std::vector<uint8_t>& buf) {
    buf.clear();
    switch (kind) {
        case MalformedKind::kRandomBytes: {
            const size_t n = 1 + (rng() % 32);
            buf.resize(n);
            for (size_t i = 0; i < n; ++i) {
                buf[i] = static_cast<uint8_t>(rng() & 0xFFu);
            }
            break;
        }
        case MalformedKind::kTruncatedFrame: {
            const uint16_t plen = static_cast<uint16_t>(4 + (rng() % 24));
            std::array<uint8_t, 32> payload{};
            for (uint16_t i = 0; i < plen; ++i) {
                payload[i] = static_cast<uint8_t>(rng() & 0xFFu);
            }
            std::array<uint8_t, kMaxFrameLen> wire{};
            const size_t full_len = protocol_core::encode_frame_into(
                0x01, static_cast<uint8_t>(rng() & 0xFFu), payload.data(), plen,
                wire.data(), wire.size());
            // 至少截掉最后 1 字节，制造半包/残缺帧
            const size_t cut = 1 + (rng() % (full_len - 1));
            buf.assign(wire.begin(), wire.begin() + static_cast<std::ptrdiff_t>(cut));
            break;
        }
        case MalformedKind::kOversizedLen: {
            // 构造合法 SOF + 超过 kMaxPayloadLen(256) 的非法长度字段（如 257、1024、65535）
            static constexpr std::array<uint16_t, 4> kBadLens = {257, 512, 4096, 0xFFFF};
            const uint16_t bad_len = kBadLens[rng() % kBadLens.size()];
            buf.push_back(kSof1);
            buf.push_back(kSof2);
            buf.push_back(static_cast<uint8_t>(rng() & 0xFFu));
            buf.push_back(static_cast<uint8_t>(rng() & 0xFFu));
            buf.push_back(static_cast<uint8_t>(bad_len & 0xFFu));
            buf.push_back(static_cast<uint8_t>((bad_len >> 8) & 0xFFu));
            // 尾部附带若干噪声字节
            const size_t tail = 2 + (rng() % 8);
            for (size_t i = 0; i < tail; ++i) {
                buf.push_back(static_cast<uint8_t>(rng() & 0xFFu));
            }
            break;
        }
        case MalformedKind::kRepeatedFakeSof: {
            // 连续重复假帧头 0xAA 0xAA 0x55，叠加异常载荷检验状态机防吞包与不越界
            const size_t reps = 1 + (rng() % 3);
            for (size_t r = 0; r < reps; ++r) {
                buf.push_back(kSof1);
                buf.push_back(kSof1);
                buf.push_back(kSof2);
                buf.push_back(0x01);
                buf.push_back(static_cast<uint8_t>(rng() & 0xFFu));
                // 故意填非法超长或极短错 CRC 载荷
                buf.push_back(0xFF);
                buf.push_back(0x03);
            }
            break;
        }
        case MalformedKind::kBitflipMutated: {
            const uint16_t plen = static_cast<uint16_t>(4 + (rng() % 28));
            std::array<uint8_t, 32> payload{};
            for (uint16_t i = 0; i < plen; ++i) {
                payload[i] = static_cast<uint8_t>(rng() & 0xFFu);
            }
            std::array<uint8_t, kMaxFrameLen> wire{};
            const size_t full_len = protocol_core::encode_frame_into(
                0x01, static_cast<uint8_t>(rng() & 0xFFu), payload.data(), plen,
                wire.data(), wire.size());
            // 在非帧头区域 [2, full_len) 精准翻转 1 bit，必破坏 CRC16 校验
            const size_t byte_idx = 2 + (rng() % (full_len - 2));
            const uint8_t bit_mask = static_cast<uint8_t>(1u << (rng() % 8));
            wire[byte_idx] ^= bit_mask;
            buf.assign(wire.begin(), wire.begin() + static_cast<std::ptrdiff_t>(full_len));
            break;
        }
    }
}

// 将真实 Fuzz 实测指标写出 JSON（供 run_scale_benchmarks.sh 自动生成压测报告章节）
void write_fuzz_json_if_requested(uint64_t total_iters,
                                  uint64_t total_bytes_fed,
                                  const std::array<uint64_t, 5>& kind_counts,
                                  uint64_t recovery_checks,
                                  uint64_t zero_alloc_recovered,
                                  uint64_t baseline_recovered,
                                  uint64_t zero_pad_immediate_checks,
                                  uint64_t zero_pad_immediate_recovered,
                                  uint64_t zero_alloc_crc_errs,
                                  uint64_t zero_alloc_len_errs,
                                  uint64_t zero_alloc_resyncs,
                                  double elapsed_ms) {
    const char* path = std::getenv("ROBOLINK_FUZZ_JSON");
    if (!path || path[0] == '\0') {
        return;
    }
    std::ofstream out(path, std::ios::trunc);
    ASSERT_TRUE(out.is_open()) << "无法写入 ROBOLINK_FUZZ_JSON: " << path;
    out << std::boolalpha << std::fixed << std::setprecision(3)
        << "{\n"
        << "  \"seed\": " << kFixedFuzzSeed << ",\n"
        << "  \"asan_enabled\": " << is_asan_enabled() << ",\n"
        << "  \"iterations\": " << total_iters << ",\n"
        << "  \"total_bytes_fed\": " << total_bytes_fed << ",\n"
        << "  \"elapsed_ms\": " << elapsed_ms << ",\n"
        << "  \"malformed_counts\": {\n"
        << "    \"random_bytes\": " << kind_counts[0] << ",\n"
        << "    \"truncated_frame\": " << kind_counts[1] << ",\n"
        << "    \"oversized_len\": " << kind_counts[2] << ",\n"
        << "    \"repeated_fake_sof\": " << kind_counts[3] << ",\n"
        << "    \"bitflip_mutated\": " << kind_counts[4] << "\n"
        << "  },\n"
        << "  \"recovery_checks\": " << recovery_checks << ",\n"
        << "  \"zero_alloc_recovered\": " << zero_alloc_recovered << ",\n"
        << "  \"baseline_recovered\": " << baseline_recovered << ",\n"
        << "  \"zero_pad_immediate_checks\": " << zero_pad_immediate_checks << ",\n"
        << "  \"zero_pad_immediate_recovered\": " << zero_pad_immediate_recovered << ",\n"
        << "  \"zero_alloc_crc_errors\": " << zero_alloc_crc_errs << ",\n"
        << "  \"zero_alloc_invalid_len_errors\": " << zero_alloc_len_errs << ",\n"
        << "  \"zero_alloc_resync_recoveries\": " << zero_alloc_resyncs << "\n"
        << "}\n";
}

}  // namespace

// 核心模糊测试：双解析器同台承受 100,000（或环境变量指定 1,000,000）次 5 类畸形输入
TEST(FuzzCodecTest, DeterministicMalformedStreamAndFullResyncRecovery) {
    const uint64_t total_iters = get_fuzz_iterations();
    std::mt19937 rng(kFixedFuzzSeed);

    ZeroAllocFrameParser zero_parser;
    FixedFramePool pool(32);
    FrameParser base_parser;

    std::vector<uint8_t> malformed;
    malformed.reserve(64);
    // 冲刷字节序列（不含 0xAA，确保若前序畸形输入停在“等待 256 字节负载”中间态，
    // 能够自然走完残缺帧并触发 CRC 失败回到同步起点，符合真实串口持续字节流模型）
    std::array<uint8_t, kMaxFrameLen> flush_zeros{};
    flush_zeros.fill(0x00);

    std::array<uint64_t, 5> kind_counts{0, 0, 0, 0, 0};
    uint64_t total_bytes_fed = 0;
    uint64_t recovery_checks = 0;
    uint64_t zero_alloc_recovered = 0;
    uint64_t baseline_recovered = 0;
    uint64_t zero_pad_immediate_checks = 0;
    uint64_t zero_pad_immediate_recovered = 0;

    // 每隔 500 轮做一次合法帧重同步探针，兼顾百万次测试速度与高密度恢复验证
    constexpr uint64_t kProbeEvery = 500ULL;
    uint8_t probe_seq = 1;

    const auto t0 = std::chrono::steady_clock::now();

    for (uint64_t iter = 0; iter < total_iters; ++iter) {
        const auto kind = static_cast<MalformedKind>(iter % 5ULL);
        ++kind_counts[static_cast<size_t>(kind)];
        generate_malformed(rng, kind, malformed);
        total_bytes_fed += malformed.size();

        // 1. 喂给零堆分配解析器 + 对象池（验证零越界、池句柄不泄漏）
        zero_parser.feed_pooled(malformed.data(), malformed.size(), pool,
                                [](protocol_core::PooledFrame frame) {
                                    // 随机字节流理论上存在 1/65536 概率偶然撞出合法 CRC，
                                    // 只需保证长度不越界且对象池句柄析构自动归还
                                    ASSERT_LE(frame->len, kMaxPayloadLen);
                                });
        ASSERT_EQ(pool.in_use(), 0U);

        // 2. 喂给旧版 Baseline 解析器（验证无越界、无异常崩溃）
        const auto base_frames = base_parser.feed(malformed);
        for (const auto& bf : base_frames) {
            ASSERT_LE(bf.payload.size(), kMaxPayloadLen);
        }

        // 3. 周期性注入合法探针帧，验证 100% 重同步恢复能力
        if ((iter + 1ULL) % kProbeEvery == 0ULL || iter + 1ULL == total_iters) {
            ++recovery_checks;
            std::array<uint8_t, kMaxFrameLen> probe_wire{};
            size_t probe_len = 0;
            std::array<uint8_t, 12> expected_payload{};
            build_probe_frame(probe_seq, probe_wire, probe_len, expected_payload);

            // 先注入一段无 0xAA 冲刷流结束任何悬空的截断载荷态，再立刻发合法探针帧
            zero_parser.feed(flush_zeros.data(), flush_zeros.size(), [](const StaticFrame&) {});
            bool za_hit = false;
            zero_parser.feed(probe_wire.data(), probe_len, [&](const StaticFrame& f) {
                if (f.type == static_cast<uint8_t>(FrameType::kTelemetry) &&
                    f.seq == probe_seq && f.len == expected_payload.size() &&
                    std::equal(expected_payload.begin(), expected_payload.end(), f.payload.begin())) {
                    za_hit = true;
                }
            });
            EXPECT_TRUE(za_hit) << "ZeroAllocFrameParser 未能在 iter=" << iter << " 后恢复合法帧";
            if (za_hit) {
                ++zero_alloc_recovered;
            }

            (void)base_parser.feed(flush_zeros.data(), flush_zeros.size());
            const auto recovered = base_parser.feed(probe_wire.data(), probe_len);
            bool base_hit = false;
            for (const auto& f : recovered) {
                if (f.type == static_cast<uint8_t>(FrameType::kTelemetry) &&
                    f.seq == probe_seq && f.payload.size() == expected_payload.size() &&
                    std::equal(expected_payload.begin(), expected_payload.end(), f.payload.begin())) {
                    base_hit = true;
                }
            }
            EXPECT_TRUE(base_hit) << "FrameParser 未能在 iter=" << iter << " 后恢复合法帧";
            if (base_hit) {
                ++baseline_recovered;
            }

            // 4. 额外针对 ZeroAllocFrameParser 验证“零填充紧贴假帧头/超长帧/坏CRC后的即时回扫恢复”
            // （这是新版相对旧版 FrameParser 的核心优势：即使中间 0 字节间隔也能捞出真实帧；
            //  注意：若畸形帧恰好把 LEN 字节改成了 <=256 的更大值，流式协议在收满该长度前不会触发
            //  CRC 失败，因此此处针对已触发长度/CRC 判错的三种典型边界做 0 填充即时回扫验证）
            ++zero_pad_immediate_checks;
            std::vector<uint8_t> tight_attack;
            const uint64_t tight_mode = recovery_checks % 3ULL;
            if (tight_mode == 0ULL) {
                // 超长 LEN(>256) 紧贴合法帧（0 字节间隔）
                static constexpr std::array<uint16_t, 4> kBadLens = {257, 512, 4096, 0xFFFF};
                const uint16_t bad_len = kBadLens[rng() % kBadLens.size()];
                tight_attack = {
                    kSof1, kSof2, 0x01, static_cast<uint8_t>(rng() & 0xFFu),
                    static_cast<uint8_t>(bad_len & 0xFFu),
                    static_cast<uint8_t>((bad_len >> 8) & 0xFFu)
                };
            } else if (tight_mode == 1ULL) {
                // 重复假帧头 0xAA 0xAA 0x55 + 超长 LEN 紧贴合法帧（0 字节间隔）
                tight_attack = {kSof1, kSof1, kSof2, 0x01, static_cast<uint8_t>(rng() & 0xFFu), 0xFF, 0x03};
            } else {
                // 载荷/CRC 区域 1-bit 翻转（不改变 LEN 字节）紧贴合法帧（0 字节间隔）
                const uint16_t plen = static_cast<uint16_t>(4 + (rng() % 20));
                std::array<uint8_t, 24> payload{};
                for (uint16_t i = 0; i < plen; ++i) {
                    payload[i] = static_cast<uint8_t>(rng() & 0xFFu);
                }
                std::array<uint8_t, kMaxFrameLen> wire{};
                const size_t full_len = protocol_core::encode_frame_into(
                    0x01, static_cast<uint8_t>(rng() & 0xFFu), payload.data(), plen,
                    wire.data(), wire.size());
                // 在载荷或 CRC 区间 [6, full_len) 精准翻转 1 bit，确保到达帧尾必触发 CRC 报错并回扫
                const size_t flip_pos = 6 + (rng() % (full_len - 6));
                wire[flip_pos] ^= static_cast<uint8_t>(1u << (rng() % 8));
                tight_attack.assign(wire.begin(), wire.begin() + static_cast<std::ptrdiff_t>(full_len));
            }
            // 紧贴畸形帧尾部直接拼上合法帧（0 字节填充）
            tight_attack.insert(tight_attack.end(), probe_wire.begin(),
                                probe_wire.begin() + static_cast<std::ptrdiff_t>(probe_len));

            ZeroAllocFrameParser tight_parser;
            bool tight_hit = false;
            tight_parser.feed(tight_attack.data(), tight_attack.size(), [&](const StaticFrame& f) {
                if (f.type == static_cast<uint8_t>(FrameType::kTelemetry) &&
                    f.seq == probe_seq && f.len == expected_payload.size() &&
                    std::equal(expected_payload.begin(), expected_payload.end(), f.payload.begin())) {
                    tight_hit = true;
                }
            });
            EXPECT_TRUE(tight_hit) << "ZeroAllocFrameParser 零填充紧贴畸形帧即时回扫失败 iter=" << iter;
            if (tight_hit) {
                ++zero_pad_immediate_recovered;
            }

            ++probe_seq;
        }
    }

    const auto t1 = std::chrono::steady_clock::now();
    const double elapsed_ms =
        std::chrono::duration<double, std::milli>(t1 - t0).count();

    EXPECT_EQ(pool.in_use(), 0U);
    EXPECT_EQ(zero_alloc_recovered, recovery_checks);
    EXPECT_EQ(baseline_recovered, recovery_checks);
    EXPECT_EQ(zero_pad_immediate_recovered, zero_pad_immediate_checks);
    EXPECT_GT(zero_parser.stats().crc_errors, 0ULL);
    EXPECT_GT(zero_parser.stats().invalid_len_errors, 0ULL);

    write_fuzz_json_if_requested(total_iters,
                                 total_bytes_fed,
                                 kind_counts,
                                 recovery_checks,
                                 zero_alloc_recovered,
                                 baseline_recovered,
                                 zero_pad_immediate_checks,
                                 zero_pad_immediate_recovered,
                                 zero_parser.stats().crc_errors,
                                 zero_parser.stats().invalid_len_errors,
                                 zero_parser.stats().resync_recoveries,
                                 elapsed_ms);
}
