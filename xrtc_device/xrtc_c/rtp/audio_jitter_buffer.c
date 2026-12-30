// audio_jitter_buffer.c — 音频抖动缓冲组帧实现。
// Opus 每包即帧，head 处有包即按序连续出帧；空洞等待 NACK 重传，
// 超时后跳过缺口由上层解码器 PLC 补洞。

#include "rtp/jitter_buffer_internal.h"

#include "util/log.h"

void xrtc_jb_audio_drain(XrtcJitterBuffer *jb) {
    // 调用方须持 mu。
    while (jb->started && jb->map_count > 0) {
        XrtcRtpPacket *pkt = xrtc_jb_map_take(jb, jb->head_seq);
        if (pkt == NULL) {
            XRTC_LOGV("audio jb: wait hole seq=%u", jb->head_seq);
            return; // 空洞即丢包，等待重传或超时跳过。
        }
        jb->head_seq = (uint16_t)(jb->head_seq + 1);
        jb->head_arrival_ms = xrtc_plat_time_ms();

        if (pkt->payload != NULL && pkt->payload_length > 0) {
            // 事件入队（所有权转移给事件），由 flush_callbacks 锁外派发。
            if (!xrtc_jb_base_queue_ready_packet(jb, pkt)) {
                xrtc_rtp_packet_deinit(pkt);
                jb->packet_destroy(pkt, jb->destroy_user);
            } else {
                XRTC_LOGV("audio jb: frame ready seq=%u ts=%u bytes=%u",
                          (uint16_t)(jb->head_seq - 1),
                          pkt->header.timestamp, pkt->payload_length);
            }
        } else {
            // padding 包（GCC 探测等）：只作序号占位，直接销毁。
            xrtc_rtp_packet_deinit(pkt);
            jb->packet_destroy(pkt, jb->destroy_user);
        }
    }
}
