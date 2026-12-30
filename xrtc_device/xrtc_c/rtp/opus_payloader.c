// opus_payloader.c — RFC 7587 Opus 单帧 RTP 打包实现。

#include "rtp/opus_payloader.h"

#include <string.h>

bool xrtc_opus_create_payload(uint32_t mtu,
                              const uint8_t *opus_frame,
                              uint32_t opus_frame_length,
                              uint8_t *payload_buffer,
                              uint32_t *out_payload_length,
                              uint32_t *out_sub_lengths,
                              uint32_t *out_subcount) {
    (void)mtu;
    if (opus_frame == NULL || out_payload_length == NULL ||
        out_subcount == NULL || opus_frame_length == 0) {
        return false;
    }
    const bool size_only = (payload_buffer == NULL);
    if (size_only) {
        *out_payload_length = opus_frame_length;
        *out_subcount = 1;
        return true;
    }
    if (out_sub_lengths == NULL) {
        return false;
    }
    if (*out_payload_length < opus_frame_length || *out_subcount < 1) {
        return false;
    }
    memcpy(payload_buffer, opus_frame, opus_frame_length);
    out_sub_lengths[0] = opus_frame_length;
    *out_payload_length = opus_frame_length;
    *out_subcount = 1;
    return true;
}
