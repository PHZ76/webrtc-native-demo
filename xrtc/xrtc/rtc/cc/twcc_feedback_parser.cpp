// 发送端 TWCC RTCP 反馈解析器实现。

#include "rtc/cc/twcc_feedback_parser.h"

#include <cmath>
#include <cstdlib>

namespace xrtc {
namespace {

constexpr std::size_t kRtcpCommonHeaderBytes = 4;
constexpr std::size_t kRtcpFeedbackSsrcBytes = 8;
constexpr std::size_t kTwccFixedHeaderBytes = 8;
constexpr std::size_t kTwccMinPacketBytes =
    kRtcpCommonHeaderBytes + kRtcpFeedbackSsrcBytes + kTwccFixedHeaderBytes;

constexpr std::uint8_t kRtcpPayloadTypeRtpfb = 205;
constexpr std::uint8_t kRtcpFmtTransportCc = 15;

enum class Symbol : std::uint8_t {
    kNotReceived = 0,
    kSmallDelta = 1,
    kLargeDelta = 2,
    kReserved = 3,
};

inline std::uint16_t ReadBe16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(p[0]) << 8) | p[1]);
}

inline std::uint32_t ReadBe32(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) |
           (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) |
           static_cast<std::uint32_t>(p[3]);
}

// 24-bit 大端有符号整数（符号位在最高位 bit23）。
inline std::int32_t ReadBe24Signed(const std::uint8_t* p) {
    std::uint32_t v = (static_cast<std::uint32_t>(p[0]) << 16) |
                      (static_cast<std::uint32_t>(p[1]) << 8) |
                      static_cast<std::uint32_t>(p[2]);
    if ((v & 0x00800000u) != 0u) {
        v |= 0xFF000000u;
    }
    return static_cast<std::int32_t>(v);
}

}  // namespace

std::int64_t TwccFeedbackPacket::BaseDeltaMs(
        std::int64_t previous_timestamp_ms) const {
    std::int64_t delta = ReferenceTimestampMs() - previous_timestamp_ms;
    if (std::llabs(delta - kTimeWrapPeriodMs) < std::llabs(delta)) {
        delta -= kTimeWrapPeriodMs;
    } else if (std::llabs(delta + kTimeWrapPeriodMs) < std::llabs(delta)) {
        delta += kTimeWrapPeriodMs;
    }
    return delta;
}

std::uint8_t TwccFeedbackPacket::PacketFractionLost() const {
    if (packet_status_count == 0) {
        return 0;
    }
    std::uint32_t lost = 0;
    for (const auto& r : results) {
        if (!r.received) {
            ++lost;
        }
    }
    if (lost >= packet_status_count) {
        return 255;
    }
    return static_cast<std::uint8_t>((lost << 8) / packet_status_count);
}

bool ParseTwccFeedback(const std::uint8_t* data, std::size_t len,
                       TwccFeedbackPacket* out) {
    if (data == nullptr || out == nullptr || len < kTwccMinPacketBytes) {
        return false;
    }

    const std::uint8_t version = (data[0] >> 6) & 0x03u;
    const std::uint8_t fmt = data[0] & 0x1Fu;
    const std::uint8_t pt = data[1];
    if (version != 2 || pt != kRtcpPayloadTypeRtpfb || fmt != kRtcpFmtTransportCc) {
        return false;
    }

    const std::size_t packet_len =
        (static_cast<std::size_t>(ReadBe16(data + 2)) + 1u) * 4u;
    if (packet_len < kTwccMinPacketBytes || packet_len > len) {
        return false;
    }

    TwccFeedbackPacket parsed;
    parsed.sender_ssrc = ReadBe32(data + 4);
    parsed.media_ssrc = ReadBe32(data + 8);

    const std::uint8_t* twcc = data + kRtcpCommonHeaderBytes + kRtcpFeedbackSsrcBytes;
    parsed.base_sequence_number = ReadBe16(twcc + 0);
    parsed.packet_status_count = ReadBe16(twcc + 2);
    parsed.reference_time = ReadBe24Signed(twcc + 4);
    parsed.feedback_packet_count = twcc[7];

    const std::uint8_t* content = twcc + kTwccFixedHeaderBytes;
    const std::size_t content_len = packet_len - kTwccMinPacketBytes;

    std::vector<Symbol> symbols;
    symbols.reserve(parsed.packet_status_count);

    std::size_t offset = 0;
    std::size_t received_count = 0;

    // 1. 解析所有 packet status chunks，直到填满 packet_status_count。
    while (symbols.size() < parsed.packet_status_count && offset < content_len) {
        if (content_len - offset < 2u) {
            return false;
        }
        const std::uint16_t chunk = ReadBe16(content + offset);
        offset += 2u;

        const bool is_vector = ((chunk >> 15) & 0x01u) != 0u;
        const std::size_t remaining = parsed.packet_status_count - symbols.size();

        if (!is_vector) {
            // Run-length chunk: T=0, S(2 bits), run length(13 bits)。
            const auto sym = static_cast<Symbol>((chunk >> 13) & 0x03u);
            const std::uint16_t run = static_cast<std::uint16_t>(chunk & 0x1FFFu);
            if (sym == Symbol::kReserved || run == 0 || run > remaining) {
                return false;
            }
            for (std::uint16_t i = 0; i < run; ++i) {
                symbols.push_back(sym);
            }
            if (sym == Symbol::kSmallDelta || sym == Symbol::kLargeDelta) {
                received_count += run;
            }
        } else {
            // Status vector chunk: T=1, S(1 bit: 0=1-bit x14, 1=2-bit x7)。
            const bool two_bit = ((chunk >> 14) & 0x01u) != 0u;
            if (!two_bit) {
                const std::size_t take = remaining < 14u ? remaining : 14u;
                for (std::size_t i = 0; i < take; ++i) {
                    const auto sym = static_cast<Symbol>(
                        (chunk >> (13u - i)) & 0x01u);
                    symbols.push_back(sym);
                    if (sym == Symbol::kSmallDelta) {
                        ++received_count;
                    }
                }
            } else {
                const std::size_t take = remaining < 7u ? remaining : 7u;
                for (std::size_t i = 0; i < take; ++i) {
                    const auto sym = static_cast<Symbol>(
                        (chunk >> (2u * (6u - i))) & 0x03u);
                    if (sym == Symbol::kReserved) {
                        // 2-bit reserved(3) 按未收到处理，不消费 recv delta。
                        symbols.push_back(Symbol::kNotReceived);
                        continue;
                    }
                    symbols.push_back(sym);
                    if (sym == Symbol::kSmallDelta || sym == Symbol::kLargeDelta) {
                        ++received_count;
                    }
                }
            }
        }
    }

    if (symbols.size() != parsed.packet_status_count) {
        return false;
    }

    // 2. 按顺序解析每个已收到包对应的 recv delta，并生成完整结果列表。
    parsed.results.reserve(parsed.packet_status_count);
    std::uint16_t seq = parsed.base_sequence_number;
    std::int64_t recv_ms =
        static_cast<std::int64_t>(parsed.reference_time) *
        TwccFeedbackPacket::kBaseTimeTickMs;
    std::size_t decoded_deltas = 0;

    for (Symbol sym : symbols) {
        TwccPacketResult item;
        item.sequence_number = seq;
        ++seq;

        if (sym == Symbol::kNotReceived) {
            item.received = false;
            parsed.results.push_back(item);
            continue;
        }

        std::int16_t delta = 0;
        if (sym == Symbol::kSmallDelta) {
            if (content_len - offset < 1u) {
                return false;
            }
            delta = static_cast<std::int16_t>(content[offset]);
            offset += 1u;
        } else {
            if (content_len - offset < 2u) {
                return false;
            }
            delta = static_cast<std::int16_t>(ReadBe16(content + offset));
            offset += 2u;
        }

        recv_ms += delta / 4;
        item.received = true;
        item.delta_ticks = delta;
        item.received_at_ms = recv_ms;
        parsed.results.push_back(item);
        ++decoded_deltas;
    }

    if (decoded_deltas != received_count) {
        return false;
    }

    *out = std::move(parsed);
    return true;
}

}  // namespace xrtc
