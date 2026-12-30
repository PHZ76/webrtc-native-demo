// h264_depayloader.h — RFC 6184 H.264 RTP 解包（同一帧连续 RTP 包 → Annex-B）。

#ifndef XRTC_RTP_H264_DEPAYLOADER_H_
#define XRTC_RTP_H264_DEPAYLOADER_H_

#include <stdbool.h>
#include <stdint.h>

#include "rtp/rtp_packet.h"
#include "util/io_buffer.h"

/// @brief NAL 头 type ∈ {5,7,8}（IDR/SPS/PPS）判定。
bool xrtc_h264_is_keyframe(const uint8_t *nalu_bytes, uint32_t len);

/// @brief 组装 Annex-B 帧；out_frame 内容被重置后填充。
/// @return false 表示组装结果为空。
bool xrtc_h264_depayload(const XrtcRtpPacket *const *packets, uint32_t count,
                         XrtcIoBuffer *out_frame, bool *out_is_keyframe);

#endif // XRTC_RTP_H264_DEPAYLOADER_H_
