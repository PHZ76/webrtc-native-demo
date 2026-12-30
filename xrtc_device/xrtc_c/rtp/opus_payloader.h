// opus_payloader.h — RFC 7587 Opus 单帧 RTP 打包。

#ifndef XRTC_RTP_OPUS_PAYLOADER_H_
#define XRTC_RTP_OPUS_PAYLOADER_H_

#include <stdbool.h>
#include <stdint.h>

/// @brief Opus 帧原样打包（不分片）；payload_buffer 为 NULL 时仅查询大小。
bool xrtc_opus_create_payload(uint32_t mtu,
                              const uint8_t *opus_frame,
                              uint32_t opus_frame_length,
                              uint8_t *payload_buffer,
                              uint32_t *out_payload_length,
                              uint32_t *out_sub_lengths,
                              uint32_t *out_subcount);

#endif // XRTC_RTP_OPUS_PAYLOADER_H_
