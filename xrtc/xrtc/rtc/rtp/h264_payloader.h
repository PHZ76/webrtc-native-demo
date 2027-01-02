#ifndef XRTC_RTC_RTP_H264_PAYLOADER_H_
#define XRTC_RTC_RTP_H264_PAYLOADER_H_

#include <cstdint>

namespace xrtc {

inline constexpr std::uint8_t  kFuAHeaderSize     = 2;
inline constexpr std::uint8_t  kFuAIndicator      = 28;
inline constexpr std::uint8_t  kFuBIndicator      = 29;
inline constexpr std::uint8_t  kStapAIndicator    = 24;
inline constexpr std::uint8_t  kStapBIndicator    = 25;

/// @brief 按 RFC 6184 将 Annex-B H.264 打包为 Single NALU 或 FU-A 子包。
/// @note payload_buffer 为 nullptr 时仅查询总字节数和子包数；out_subcount 输入
/// 子包数组容量，输出实际数量。
bool CreatePayloadForH264(std::uint32_t mtu,
                          const std::uint8_t* nalus,
                          std::uint32_t nalus_length,
                          std::uint8_t* payload_buffer,
                          std::uint32_t* out_payload_length,
                          std::uint32_t* out_sub_lengths,
                          std::uint32_t* out_subcount);

}  // namespace xrtc

#endif  // XRTC_RTC_RTP_H264_PAYLOADER_H_
