// rtp_sender.h — 单流 RTP 发送链。
// 将已编码音视频帧打包为 RTP（H.264 Single NALU/FU-A、Opus 单帧）并交传输出口，
// 同时管理 RTP 头部扩展、NACK/RTX 重传缓存及带宽探测 padding 发送。

#ifndef XRTC_RTP_RTP_SENDER_H_
#define XRTC_RTP_RTP_SENDER_H_

#include <stdbool.h>
#include <stdint.h>

#include "cc/twcc_sequence_allocator.h"
#include "nack/rtp_rtx_sender.h"
#include "rtp/rtp_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/// @brief NACK 重传器的统计快照；未创建重传器时全为 0。
typedef struct XrtcRtpRtxStats {
    uint64_t packets_sent;
    uint64_t cache_misses;
    uint64_t throttled;
} XrtcRtpRtxStats;

/// @brief TWCC 序号上报回调（发送 + 字节数）。
typedef void (*XrtcRtpSenderOnTwccFn)(uint16_t sequence, uint32_t bytes,
                                      uint64_t send_time_us, uint16_t probe_id,
                                      bool is_padding, void *user);
typedef uint32_t (*XrtcRtpSenderProbeReserveFn)(uint16_t probe_id,
                                               uint32_t min_bytes,
                                               uint32_t max_bytes, void *user);

typedef struct XrtcRtpSender XrtcRtpSender;

XrtcRtpSender *xrtc_rtp_sender_create(XrtcJbKind kind);
void xrtc_rtp_sender_destroy(XrtcRtpSender *s);

/// @brief 设置协商后的 SSRC、payload type 与 RTP 时钟频率。
void xrtc_rtp_sender_configure(XrtcRtpSender *s, uint32_t ssrc,
                               uint8_t payload_type, uint32_t clock_rate);
/// @brief 设置明文 RTP/RTX 的发送回调；首次设置时创建本流专属的重传器。
/// @pre 必须在 write_frame 前调用。
void xrtc_rtp_sender_set_send(XrtcRtpSender *s, XrtcRtxSendFn fn, void *user);
void xrtc_rtp_sender_configure_header_extensions(
    XrtcRtpSender *s, uint8_t abs_send_time_ext_id, uint8_t twcc_ext_id,
    uint8_t abs_capture_time_ext_id);
void xrtc_rtp_sender_configure_rtx(XrtcRtpSender *s, uint32_t rtx_ssrc,
                                   uint8_t rtx_payload_type);
void xrtc_rtp_sender_set_on_twcc_sent(XrtcRtpSender *s,
                                      XrtcRtpSenderOnTwccFn fn, void *user);
void xrtc_rtp_sender_set_probe_reserve(XrtcRtpSender *s,
                                       XrtcRtpSenderProbeReserveFn fn, void *user);
/// @brief 注入会话级共享的 transport-wide 序号分配器（borrowed）；
/// 未注入时回退到本发送流私有的计数器。
void xrtc_rtp_sender_set_twcc_allocator(XrtcRtpSender *s,
                                        XrtcTwccSeqAllocator *allocator);

/// @brief 发送一帧已编码媒体数据。
/// @return 配置不完整、打包失败或下层传输出口拒绝数据时返回 false。
bool xrtc_rtp_sender_write_frame(XrtcRtpSender *s, const XrtcFrame *frame);

bool xrtc_rtp_sender_probe_ready(XrtcRtpSender *s);
// 返回当前扩展配置下最小合法 padding RTP 包长（头+扩展+1 字节 padding）；
// 锁忙时返回保守默认下限。
uint32_t xrtc_rtp_sender_min_probe_bytes(XrtcRtpSender *s);

// 使用已协商 RTX SSRC；锁忙或预算不足时返回 true、0 字节，预算为明文 RTP 全长。
bool xrtc_rtp_sender_try_send_probe_padding(
    XrtcRtpSender *s, uint16_t probe_id, uint32_t budget_bytes,
    uint32_t *sent_bytes);

uint32_t xrtc_rtp_sender_ssrc(const XrtcRtpSender *s);
uint8_t xrtc_rtp_sender_payload_type(const XrtcRtpSender *s);
uint32_t xrtc_rtp_sender_rtx_ssrc(const XrtcRtpSender *s);
uint8_t xrtc_rtp_sender_rtx_payload_type(const XrtcRtpSender *s);
bool xrtc_rtp_sender_rtx_enabled(const XrtcRtpSender *s);
XrtcJbKind xrtc_rtp_sender_kind(const XrtcRtpSender *s);
uint32_t xrtc_rtp_sender_last_rtp_timestamp(const XrtcRtpSender *s);
/// @brief 按开机单调时钟外推当前时刻的 RTP 时间戳（RTCP SR 用）。
uint32_t xrtc_rtp_sender_rtp_timestamp_now(const XrtcRtpSender *s);
uint32_t xrtc_rtp_sender_packets_sent(const XrtcRtpSender *s);
uint32_t xrtc_rtp_sender_octets_sent(const XrtcRtpSender *s);
uint8_t xrtc_rtp_sender_twcc_ext_id(const XrtcRtpSender *s);

/// @brief 处理远端对本发送流的 NACK；返回实际重发数。
uint32_t xrtc_rtp_sender_handle_nack(XrtcRtpSender *s, const uint16_t *seqs,
                                     uint32_t count);
/// @brief 静默/恢复本发送流（砍层用）。暂停期间 write_frame 丢帧、
/// handle_nack 不重传；恢复后序号连续。
void xrtc_rtp_sender_set_paused(XrtcRtpSender *s, bool paused);
bool xrtc_rtp_sender_is_paused(const XrtcRtpSender *s);
/// @brief 运行时调整重传令牌桶速率上限（bps）；未创建重传器时忽略。
void xrtc_rtp_sender_set_nack_bitrate(XrtcRtpSender *s, uint64_t bps);
/// @brief 返回本发送流重传器的统计快照；未创建时全为 0。
XrtcRtpRtxStats xrtc_rtp_sender_rtx_stats(const XrtcRtpSender *s);

#ifdef __cplusplus
}
#endif

#endif // XRTC_RTP_RTP_SENDER_H_
