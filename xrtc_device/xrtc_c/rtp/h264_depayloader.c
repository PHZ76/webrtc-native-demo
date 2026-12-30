// h264_depayloader.c — RFC 6184 H.264 RTP 解包实现（同一帧连续 RTP 包 → Annex-B）。
// 支持 Single NALU (1-23)、STAP-A/B (24/25) 与 FU-A/B (28/29)；
// 未支持的类型（如 MTAP）记日志丢弃。

#include "rtp/h264_depayloader.h"

#include "rtp/h264_payloader.h"
#include "util/log.h"

// H.264 FU header bits（FU-A / FU-B 通用，RFC 6184 §5.8）。
#define FU_START_BIT 0x80
#define FU_END_BIT 0x40
#define FU_TYPE_MASK 0x1F

// FU-B 头：FU indicator(1) + FU header(1) + DON(2) = 4 字节（仅首片含 DON）。
#define FUB_HEADER_SIZE_WITH_DON 4
// STAP-B 头：STAP-B indicator(1) + DON(2) = 3 字节。
#define STAPB_HEADER_SIZE 3

static const uint8_t kAnnexBStartCode[4] = {0x00, 0x00, 0x00, 0x01};

bool xrtc_h264_is_keyframe(const uint8_t *nalu_bytes, uint32_t len) {
    if (nalu_bytes == NULL || len == 0)
        return false;
    const uint8_t nal_type = nalu_bytes[0] & FU_TYPE_MASK;
    return nal_type == 5 || nal_type == 7 || nal_type == 8;
}

bool xrtc_h264_depayload(const XrtcRtpPacket *const *packets, uint32_t count,
                         XrtcIoBuffer *out_frame, bool *out_is_keyframe) {
    if (out_frame == NULL || out_is_keyframe == NULL)
        return false;
    xrtc_iobuf_reset(out_frame);
    *out_is_keyframe = false;

    bool fua_in_progress = false;
    uint8_t fua_nal_header = 0; // F | NRI | Type
    XrtcIoBuffer fua_buf;
    xrtc_iobuf_init(&fua_buf, 0);

    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *p = packets[i]->payload;
        const uint32_t n = packets[i]->payload_length;
        if (p == NULL || n == 0)
            continue;

        const uint8_t nal_type = p[0] & FU_TYPE_MASK;
        if (nal_type == XRTC_H264_FUA_INDICATOR ||
            nal_type == XRTC_H264_FUB_INDICATOR) {
            // FU-A / FU-B 共用拼装路径；区别仅在首片是否多 2 字节 DON。
            const bool is_fub = (nal_type == XRTC_H264_FUB_INDICATOR);
            if (n < XRTC_H264_FUA_HEADER_SIZE)
                continue;
            const uint8_t fu_hdr = p[1];
            const bool s_bit = (fu_hdr & FU_START_BIT) != 0;
            const bool e_bit = (fu_hdr & FU_END_BIT) != 0;
            const uint8_t inner_type = fu_hdr & FU_TYPE_MASK;
            // 仅首片 FU-B 携带 DON，需要在 payload 中跳过 2 字节。
            const uint32_t header_skip =
                (uint32_t)XRTC_H264_FUA_HEADER_SIZE +
                (is_fub && s_bit ? 2u : 0u);
            if (n < header_skip)
                continue;
            if (s_bit) {
                fua_in_progress = true;
                fua_nal_header = (uint8_t)((p[0] & 0xE0u) | inner_type);
                xrtc_iobuf_reset(&fua_buf);
                xrtc_iobuf_write(&fua_buf, &fua_nal_header, 1);
            }
            if (fua_in_progress) {
                xrtc_iobuf_write(&fua_buf, p + header_skip,
                                 n - header_skip);
            }
            if (e_bit && fua_in_progress) {
                const uint32_t fua_len = xrtc_iobuf_len(&fua_buf) -
                                         xrtc_iobuf_off(&fua_buf);
                xrtc_iobuf_write(out_frame, kAnnexBStartCode, 4);
                xrtc_iobuf_write(out_frame,
                                 fua_buf.raw + xrtc_iobuf_off(&fua_buf),
                                 fua_len);
                if (xrtc_h264_is_keyframe(
                        fua_buf.raw + xrtc_iobuf_off(&fua_buf),
                        fua_len)) {
                    *out_is_keyframe = true;
                }
                fua_in_progress = false;
                xrtc_iobuf_reset(&fua_buf);
            }
        } else if (nal_type >= 1 && nal_type <= 23) {
            // Single NALU。
            xrtc_iobuf_write(out_frame, kAnnexBStartCode, 4);
            xrtc_iobuf_write(out_frame, p, n);
            if (xrtc_h264_is_keyframe(p, n)) {
                *out_is_keyframe = true;
            }
        } else if (nal_type == XRTC_H264_STAPA_INDICATOR ||
                   nal_type == XRTC_H264_STAPB_INDICATOR) {
            // STAP-A / STAP-B：后者多 2 字节 DON；子单元格式
            // [size:2][nal:size] 一致。
            uint32_t off = (nal_type == XRTC_H264_STAPB_INDICATOR)
                               ? (uint32_t)STAPB_HEADER_SIZE
                               : 1u;
            while (off + 2 <= n) {
                const uint16_t sub_len =
                    (uint16_t)(((uint32_t)p[off] << 8) | p[off + 1]);
                off += 2;
                if (sub_len == 0 || off + sub_len > n)
                    break;
                xrtc_iobuf_write(out_frame, kAnnexBStartCode, 4);
                xrtc_iobuf_write(out_frame, p + off, sub_len);
                if (xrtc_h264_is_keyframe(p + off, sub_len)) {
                    *out_is_keyframe = true;
                }
                off += sub_len;
            }
        } else {
            // MTAP 等未支持类型暂不展开，记日志丢弃。
            XRTC_LOGD("h264 depayload: unsupported NAL type=%u, dropped",
                      nal_type);
        }
    }
    xrtc_iobuf_deinit(&fua_buf);
    return xrtc_iobuf_len(out_frame) > 0;
}
