#ifndef XRTC_RTC_RTP_RTP_PACKET_H_
#define XRTC_RTC_RTP_RTP_PACKET_H_

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace xrtc {

/// @brief 判断首字节是否落在 RFC 5764 RTP/RTCP 多路复用区间。
inline bool IsRtpOrRtcpPacket(std::uint8_t b0) {
    return b0 >= 128 && b0 <= 191;
}

/// @brief 判断第二字节是否为 RFC 5761 的 RTCP payload type 区间。
inline bool IsRtcpPayloadType(std::uint8_t pt_byte) {
    return pt_byte >= 192 && pt_byte <= 223;
}

// ----- 头部字节布局常量（RFC 3550 §5.1） -----
inline constexpr std::uint32_t kMinRtpHeaderLen   = 12;
inline constexpr std::uint8_t  kVersionShift      = 6;
inline constexpr std::uint8_t  kVersionMask       = 0x3;
inline constexpr std::uint8_t  kPaddingShift      = 5;
inline constexpr std::uint8_t  kPaddingMask       = 0x1;
inline constexpr std::uint8_t  kExtensionShift    = 4;
inline constexpr std::uint8_t  kExtensionMask     = 0x1;
inline constexpr std::uint8_t  kCsrcCountMask     = 0xF;
inline constexpr std::uint8_t  kMarkerShift       = 7;
inline constexpr std::uint8_t  kMarkerMask        = 0x1;
inline constexpr std::uint8_t  kPayloadTypeMask   = 0x7F;
inline constexpr std::uint32_t kSeqNumberOffset   = 2;
inline constexpr std::uint32_t kTimestampOffset   = 4;
inline constexpr std::uint32_t kSsrcOffset        = 8;
inline constexpr std::uint32_t kCsrcOffset        = 12;
inline constexpr std::uint32_t kCsrcLength        = 4;

/// @brief 在 16 位回绕空间中判断 sequence 是否比 previous 更新。
inline bool IsNewerRtpSequenceNumber(std::uint16_t sequence,
                                     std::uint16_t previous) {
    if (sequence == previous) return false;
    if (sequence > previous) return sequence - previous < 0x8000u;
    return previous - sequence > 0x8000u;
}

// BEDE one-byte header profile（RFC 5285）。
inline constexpr std::uint16_t kTwccExtProfile    = 0xBEDE;

// 头扩展 word：高 4 位 id；接 4 位 L；接 16 位 transport-wide seq；末 8 位零填。
inline constexpr std::uint32_t MakeTwccPayload(std::uint8_t ext_id,
                                               std::uint16_t seq) {
    return ((static_cast<std::uint32_t>(ext_id) & 0xFu) << 28u)
         | (1u << 24u)
         | (static_cast<std::uint32_t>(seq) << 8u);
}

/// @brief RTP 固定头、CSRC 和扩展头的非拥有视图。
/// @note extension_length 以字节为单位；wire 格式以 32 位字为单位。
struct RtpPacketHeader {
    std::uint8_t  version       = 2;
    bool          padding       = false;
    bool          extension     = false;
    bool          marker        = false;
    std::uint8_t  csrc_count    = 0;
    std::uint8_t  payload_type  = 0;
    std::uint16_t sequence_number = 0;
    std::uint32_t timestamp     = 0;
    std::uint32_t ssrc          = 0;
    const std::uint32_t* csrc_array  = nullptr;   // 非拥有；主机字节序 CSRC 值
    std::uint16_t extension_profile  = 0;
    const std::uint8_t* extension_payload = nullptr;  // 非拥有
    std::uint32_t extension_length   = 0;             // 字节单位
};

/// @brief RFC 3550 RTP 数据包表示。
/// @details 默认 payload 与扩展字段是非拥有视图。TakeRawPacket 后这些视图指向
/// 本对象持有的 wire 缓冲，适合重传和异步保存。
class RtpPacket {
 public:
    RtpPacket() = default;
    ~RtpPacket() = default;

    RtpPacket(const RtpPacket&) = delete;
    RtpPacket& operator=(const RtpPacket&) = delete;

    /// @brief 设置非拥有的头部和载荷视图。
    bool Set(const RtpPacketHeader& header,
             const std::uint8_t* payload,
             std::uint32_t payload_length);

    /// @brief 从 wire 字节解析非拥有视图；调用方须保持 data 存活。
    bool ParseFromBytes(const std::uint8_t* data, std::uint32_t length);

    /// @brief 序列化为 wire RTP；output 为 nullptr 时仅计算所需长度。
    bool WriteToBytes(std::uint8_t* output, std::uint32_t* out_length) const;

    /// @brief 接管 wire 缓冲并重新解析，使包长期持有全部数据。
    bool TakeRawPacket(std::vector<std::uint8_t> raw);

    // 视图访问。
    const RtpPacketHeader& Header() const { return header_; }
    RtpPacketHeader& MutableHeader() { return header_; }
    const std::uint8_t* Payload() const { return payload_; }
    std::uint32_t PayloadLength() const { return payload_length_; }
    void SetPayload(const std::uint8_t* p, std::uint32_t len) {
        payload_ = p;
        payload_length_ = len;
    }
    const std::vector<std::uint8_t>& RawPacket() const { return raw_packet_; }
    std::uint32_t SerializedSize() const {
        return kMinRtpHeaderLen
             + static_cast<std::uint32_t>(header_.csrc_count) * kCsrcLength
             + (header_.extension ? 4 + header_.extension_length : 0)
             + payload_length_;
    }

    // NACK 重传统计。
    std::uint64_t resent_at_ms = 0;
    std::uint8_t  resent_count = 0;

 private:
    RtpPacketHeader header_;
    // ParseFromBytes 将 CSRC 按主机字节序解码到此，header_.csrc_array 指向它；
    // 避免把 wire 字节直接 cast 为 uint32_t*（小端反转 + 未对齐访问）。
    std::array<std::uint32_t, kCsrcCountMask> csrc_values_{};
    const std::uint8_t* payload_ = nullptr;
    std::uint32_t payload_length_ = 0;
    std::vector<std::uint8_t> raw_packet_;
};

/// @brief 将原 RTP 包转换为携带 OSN 的 RTX 重传包。
/// @return 返回的包持有独立 wire 缓冲；参数不合法时为 nullptr。
std::unique_ptr<RtpPacket> ConstructRetransmitRtpPacketFromBytes(
    const std::uint8_t* raw_packet,
    std::uint32_t length,
    std::uint16_t new_sequence,
    std::uint8_t  new_payload_type,
    std::uint32_t new_ssrc,
    std::uint8_t  twcc_ext_id,
    std::uint16_t twcc_seq);

/// @brief 将墙钟毫秒编码为 abs-send-time 24 位 RTP 扩展。
std::uint32_t RtpBuildAbsSendTime24FromMs(std::uint64_t wall_clock_ms);

/// @brief 向 BEDE 扩展块追加 8 字节 NTP abs-capture-time。
void RtpBedeAppendAbsCaptureTime(std::uint8_t* bede_buf,
                                 std::uint32_t* bede_len,
                                 std::uint8_t ext_id,
                                 std::uint64_t ntp64);

/// @brief 从 wire RTP 的 BEDE one-byte 扩展块提取 2 字节 transport-wide 序号。
/// @return 头部含扩展且存在 ext_id 对应元素时返回 true。
bool RtpParseTransportWideSeq(const std::uint8_t* data,
                              std::uint32_t length,
                              std::uint8_t ext_id,
                              std::uint16_t* out_seq);

/// @brief 从 wire RTP 的 BEDE one-byte 扩展块提取 3 字节 abs-send-time。
/// @return 头部含扩展且存在 ext_id 对应元素时返回 true。
bool RtpParseAbsSendTime24(const std::uint8_t* data,
                           std::uint32_t length,
                           std::uint8_t ext_id,
                           std::uint32_t* out_abs24);

}  // namespace xrtc

#endif  // XRTC_RTC_RTP_RTP_PACKET_H_
