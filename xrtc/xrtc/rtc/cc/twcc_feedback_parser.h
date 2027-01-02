// 发送端 Transport-Wide Congestion Control (TWCC) RTCP 反馈解析器。
// 对应协议：draft-holmer-rmcat-transport-wide-cc-extensions-01
// （RTCP PT=205, FMT=15）。纯自研无异常实现，供 GCC 拥塞控制与单测使用。

#ifndef XRTC_RTC_CC_TWCC_FEEDBACK_PARSER_H_
#define XRTC_RTC_CC_TWCC_FEEDBACK_PARSER_H_

#include <cstddef>
#include <cstdint>
#include <vector>

namespace xrtc {

/// @brief 解析后的单包 TWCC 接收状态记录。
struct TwccPacketResult {
    std::uint16_t sequence_number = 0;  ///< 16-bit transport-wide 序号。
    std::int16_t delta_ticks = 0;       ///< 相对上一收到包的到达时间增量（250µs 单位）。
    bool received = false;              ///< 是否收到。
    std::int64_t received_at_ms = 0;    ///< 相对参考时间累加得到的到达时刻（ms）。
};

/// @brief 解析后的完整 TWCC RTCP 反馈包。
struct TwccFeedbackPacket {
    static constexpr std::int64_t kBaseTimeTickMs = 64;
    static constexpr std::int64_t kTimeWrapPeriodMs =
        kBaseTimeTickMs * (1LL << 24);

    std::uint32_t sender_ssrc = 0;
    std::uint32_t media_ssrc = 0;
    std::uint16_t base_sequence_number = 0;
    std::uint16_t packet_status_count = 0;
    std::int32_t reference_time = 0;  ///< 24-bit 有符号参考时间（64ms 单位）。
    std::uint8_t feedback_packet_count = 0;
    std::vector<TwccPacketResult> results;

    /// @brief 参考时间戳（ms，偏移一个回绕周期避免负值）。
    std::int64_t ReferenceTimestampMs() const {
        return kTimeWrapPeriodMs +
               static_cast<std::int64_t>(reference_time) * kBaseTimeTickMs;
    }

    /// @brief 相对上一条反馈参考时间戳的解回绕差值（ms）。
    std::int64_t BaseDeltaMs(std::int64_t previous_timestamp_ms) const;

    /// @brief 8-bit 丢包率（0..255，与 RTCP fraction_lost 编码一致）。
    std::uint8_t PacketFractionLost() const;
};

/// @brief 解析一条原始 RTCP TWCC feedback 报文（含 4 字节 RTCP 公共头）。
/// @return 报文合法且解析完整返回 true；否则返回 false 且不抛异常。
bool ParseTwccFeedback(const std::uint8_t* data, std::size_t len,
                       TwccFeedbackPacket* out);

}  // namespace xrtc

#endif  // XRTC_RTC_CC_TWCC_FEEDBACK_PARSER_H_
