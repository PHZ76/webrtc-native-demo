#ifndef XRTC_RTC_RTP_OPUS_PAYLOADER_H_
#define XRTC_RTC_RTP_OPUS_PAYLOADER_H_

#include <cstdint>

namespace xrtc {

/// @brief 将一个 Opus 帧直接作为一个 RTP payload 子包。
/// @note mtu 仅为接口一致性保留；payload_buffer 为 nullptr 时仅查询所需空间。
bool CreatePayloadForOpus(std::uint32_t mtu,
                          const std::uint8_t* opus_frame,
                          std::uint32_t opus_frame_length,
                          std::uint8_t* payload_buffer,
                          std::uint32_t* out_payload_length,
                          std::uint32_t* out_sub_lengths,
                          std::uint32_t* out_subcount);

}  // namespace xrtc

#endif  // XRTC_RTC_RTP_OPUS_PAYLOADER_H_
