// RFC 7587 Opus 单帧 RTP payload 实现。

#include "rtc/rtp/opus_payloader.h"

#include <cstring>

namespace xrtc {

bool CreatePayloadForOpus(std::uint32_t /*mtu*/,
                          const std::uint8_t* opus_frame,
                          std::uint32_t opus_frame_length,
                          std::uint8_t* payload_buffer,
                          std::uint32_t* out_payload_length,
                          std::uint32_t* out_sub_lengths,
                          std::uint32_t* out_subcount) {
    if (opus_frame == nullptr || out_payload_length == nullptr ||
        out_subcount == nullptr || opus_frame_length == 0) {
        return false;
    }
    const bool size_only = (payload_buffer == nullptr);
    if (size_only) {
        *out_payload_length = opus_frame_length;
        *out_subcount = 1;
        return true;
    }
    if (out_sub_lengths == nullptr) {
        return false;
    }
    if (*out_payload_length < opus_frame_length || *out_subcount < 1) {
        return false;
    }
    std::memcpy(payload_buffer, opus_frame, opus_frame_length);
    out_sub_lengths[0] = opus_frame_length;
    *out_payload_length = opus_frame_length;
    *out_subcount = 1;
    return true;
}

}  // namespace xrtc
