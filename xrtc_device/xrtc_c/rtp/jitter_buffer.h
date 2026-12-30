// jitter_buffer.h — 接收侧 RTP 乱序缓冲、组帧、抖动估计与丢包检测。
// 音频按一包一帧输出，视频按 marker bit 组帧；回调在锁释放后同步触发，
// 支持安全重入。xrtc_jb_create 返回 owned 指针，须配对 xrtc_jb_destroy 释放。

#ifndef XRTC_RTP_JITTER_BUFFER_H_
#define XRTC_RTP_JITTER_BUFFER_H_

#include <stdbool.h>
#include <stdint.h>

#include "platform/plat_thread.h"
#include "platform/plat_time.h"
#include "rtp/rtp_packet.h"

#ifdef __cplusplus
extern "C" {
#endif

/// @brief 抖动缓冲媒体类型。
typedef enum XrtcJbKind {
    XRTC_JB_AUDIO = 0,
    XRTC_JB_VIDEO = 1,
} XrtcJbKind;

/// @brief 组帧成功回调；data 仅在回调期间有效。
typedef void (*XrtcJbOnFrameReadyFn)(const uint8_t *data, uint32_t size,
                                     uint32_t rtp_timestamp, bool is_keyframe,
                                     void *user);

/// @brief 帧因超出延迟窗口被丢弃时的回调。
typedef void (*XrtcJbOnFrameDroppedFn)(uint16_t first_seq, uint16_t last_seq,
                                       uint32_t rtp_timestamp, void *user);

/// @brief 销毁 Push 接管的 RTP 包（jb 持有期间由 jb 调用）。
typedef void (*XrtcJbPacketDestroyFn)(XrtcRtpPacket *pkt, void *user);

typedef struct XrtcJitterBuffer XrtcJitterBuffer;

/// @brief 按媒体类型创建抖动缓冲；max_latency_ms 为 0 时用各自默认
/// （音频 200ms，视频 1s）。packet_destroy 为 NULL 时默认 deinit+free。
XrtcJitterBuffer *xrtc_jb_create(XrtcJbKind kind, uint32_t clock_rate,
                                 uint64_t max_latency_ms,
                                 XrtcJbPacketDestroyFn packet_destroy,
                                 void *destroy_user);

/// @brief 销毁 jb（窗口内未出帧的包一并销毁）。
void xrtc_jb_destroy(XrtcJitterBuffer *jb);

void xrtc_jb_set_on_frame_ready(XrtcJitterBuffer *jb,
                                XrtcJbOnFrameReadyFn fn, void *user);
void xrtc_jb_set_on_frame_dropped(XrtcJitterBuffer *jb,
                                  XrtcJbOnFrameDroppedFn fn, void *user);

/// @brief 接管一个完整 RTP 包并尝试组帧（所有权转移）。
/// @return 序号重复或数据已过期时返回 false（所有权未转移，调用方须销毁）。
bool xrtc_jb_push(XrtcJitterBuffer *jb, XrtcRtpPacket *packet);

/// @brief 输出当前序号窗口中的缺失序号。
void xrtc_jb_get_missing_seqs(XrtcJitterBuffer *jb, uint16_t *out_seqs,
                              uint32_t max_count, uint32_t *out_count);

/// @brief 返回 RFC 3550 A.8 抖动估计，单位为 RTP 时钟 tick。
double xrtc_jb_jitter(XrtcJitterBuffer *jb);

/// @brief 缓冲窗口上限（毫秒）；NACK 的 deadline 不应超出它。
uint64_t xrtc_jb_max_latency_ms(XrtcJitterBuffer *jb);

#ifdef __cplusplus
}
#endif

#endif // XRTC_RTP_JITTER_BUFFER_H_
