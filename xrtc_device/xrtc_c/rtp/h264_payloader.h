// h264_payloader.h — RFC 6184 H.264 Annex-B RTP 打包。

#ifndef XRTC_RTP_H264_PAYLOADER_H_
#define XRTC_RTP_H264_PAYLOADER_H_

#include <stdbool.h>
#include <stdint.h>

#define XRTC_H264_FUA_HEADER_SIZE 2
#define XRTC_H264_FUA_INDICATOR 28
#define XRTC_H264_FUB_INDICATOR 29
#define XRTC_H264_STAPA_INDICATOR 24
#define XRTC_H264_STAPB_INDICATOR 25

/// @brief 按 RFC 6184 将 Annex-B H.264 打包为 Single NALU 或 FU-A 子包。
/// @note payload_buffer 为 NULL 时仅查询总字节数和子包数；out_subcount 输入
/// 子包数组容量，输出实际数量。
bool xrtc_h264_create_payload(uint32_t mtu,
                              const uint8_t *nalus, uint32_t nalus_length,
                              uint8_t *payload_buffer,
                              uint32_t *out_payload_length,
                              uint32_t *out_sub_lengths,
                              uint32_t *out_subcount);

#endif // XRTC_RTP_H264_PAYLOADER_H_
