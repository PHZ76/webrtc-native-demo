#ifndef XRTC_RTC_RTCP_RTCP_PACKET_H_
#define XRTC_RTC_RTCP_RTCP_PACKET_H_

#include <cstdint>
#include <vector>

namespace xrtc {

// ---- 头部布局常量（RFC 3550 §6） ----
inline constexpr std::uint32_t kRtcpPacketLenOffset    = 2;
inline constexpr std::uint32_t kRtcpPacketTypeOffset   = 1;
inline constexpr std::uint8_t  kRtcpPacketRrcBitmask   = 0x1F;
inline constexpr std::uint32_t kRtcpPacketHeaderLen    = 4;
inline constexpr std::uint32_t kRtcpNackListLen        = 8;
inline constexpr std::uint8_t  kRtcpPacketVersionVal   = 2;
inline constexpr std::uint32_t kRtcpPacketLenWordSize  = 4;

// 时间戳工具相关常量。
inline constexpr std::uint64_t kNtpOffsetSeconds = 2'208'988'800ULL;
inline constexpr std::uint64_t kNtpTimescale     = 4'294'967'296ULL;
inline constexpr std::uint64_t kDlsrTimescale    = 65'536ULL;

/// @brief 本实现处理的 RTCP packet type。
enum class RtcpPacketType : std::uint8_t {
    kFir                     = 192,  // RFC 5104
    kSenderReport            = 200,
    kReceiverReport          = 201,
    kSourceDescription       = 202,
    kGenericRtpFeedback      = 205,  // NACK / TWCC
    kPayloadSpecificFeedback = 206,  // PLI / SLI
    kExtendedReport          = 207,  // XR (RRT / DLRR)
};

/// @brief RTCP 公共头的主机字节序表示。
struct RtcpPacketHeader {
    std::uint8_t  version                 = 2;
    std::uint8_t  reception_report_count  = 0;  // RC 或 FMT
    RtcpPacketType packet_type            = RtcpPacketType::kSenderReport;
};

/// @brief 一条零拷贝 RTCP 包视图；payload 由调用方持有。
struct RtcpPacket {
    RtcpPacketHeader header;
    const std::uint8_t* payload = nullptr;  // 零拷贝指针；指向 raw + 4
    std::uint32_t payload_length = 0;       // = RFC length 字段值 * 4（已剥离 padding）
};

struct RtcpDlrrReport {
    std::uint32_t receiver_ssrc = 0;
    std::uint32_t last_rr = 0;
    std::uint32_t delay_since_last_rr = 0;
};

/// @brief 从 wire 数据解析单条 RTCP 包的零拷贝视图。
/// @return 包头、长度和版本有效时为 true。
bool SetRtcpPacketFromBytes(const std::uint8_t* raw,
                            std::uint32_t raw_len,
                            RtcpPacket* out);

/// @brief 从 RTPFB NACK payload 展开 PID/BLP 丢失序号。
/// @note out_seqs 为追加输出；payload 已去除 RTCP 公共头。
bool RtcpNackListGet(const std::uint8_t* payload,
                     std::uint32_t payload_len,
                     std::uint32_t* sender_ssrc,
                     std::uint32_t* receiver_ssrc,
                     std::vector<std::uint16_t>* out_seqs);

/// @brief 构造 RTPFB NACK（PT=205、FMT=1）。
/// @pre sequence_numbers 已升序且无重复。
/// @param[in,out] out_len 输入 buffer 容量，输出实际字节数。
bool RtcpNackPacketCreate(std::uint32_t sender_ssrc,
                          std::uint32_t receiver_ssrc,
                          const std::uint16_t* sequence_numbers,
                          std::uint32_t sequence_count,
                          std::uint8_t* buffer,
                          std::uint32_t* out_len);

/// @brief 构造 PSFB REMB（PT=206、FMT=15，draft-alvestrand-rmcat-remb）。
/// @details 接收方向发送方声明可用接收带宽（mantissa 18bit + exp 6bit）。
/// media_ssrcs 为该估计覆盖的媒体 SSRC 列表。
bool RtcpRembPacketCreate(std::uint32_t sender_ssrc,
                          std::uint64_t bitrate_bps,
                          const std::uint32_t* media_ssrcs,
                          std::uint32_t ssrc_count,
                          std::uint8_t* buffer,
                          std::uint32_t* out_len);

/// @brief 构造 PSFB PLI（PT=206、FMT=1，RFC 4585 §6.3.1）。
/// @details 定长 12 字节、无 FCI；请求发送方立即产出一个关键帧。
/// ICE restart 恢复后用于把画面恢复时间压缩到一个 RTT。
bool RtcpPliPacketCreate(std::uint32_t sender_ssrc,
                         std::uint32_t media_ssrc,
                         std::uint8_t* buffer,
                         std::uint32_t* out_len);

/// @brief 构造 Extended Report DLRR（PT=207、BT=5）。
bool RtcpXrDlrrPacketCreate(std::uint32_t sender_ssrc,
                            const RtcpDlrrReport* reports,
                            std::uint32_t report_count,
                            std::uint8_t* buffer,
                            std::uint32_t* out_len);

/// @brief 将 Unix 墙钟毫秒转换为 NTP64。
std::uint64_t ConvertTimestampToNtp(std::uint64_t time_ms);

/// @brief 将相对毫秒时长转换为 DLRR/DLSR 的 1/65536 秒单位。
std::uint32_t RtcpDlrrFromDelayMs(std::uint64_t delay_ms);

}  // namespace xrtc

#endif  // XRTC_RTC_RTCP_RTCP_PACKET_H_
