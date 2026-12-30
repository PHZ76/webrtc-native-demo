// rtp_receiver.h — 单 SSRC RTP 接收通道。
// 处理已解密明文 RTP/RTX、抖动缓冲组帧、NACK 缺失扫描、TWCC 到达上报与 RR 统计。
// 收包与 NACK 扫描应由 ICE I/O 线程串行驱动。

#ifndef XRTC_RTP_RTP_RECEIVER_H_
#define XRTC_RTP_RTP_RECEIVER_H_

#include <stdbool.h>
#include <stdint.h>

#include "rtp/rtp_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/// @brief 接收端组帧完成回调。
typedef void (*XrtcRtpRxOnFrameFn)(const XrtcFrame *frame, void *user);

/// @brief NACK 请求回调，交由上层封装为 RTCP NACK。
typedef void (*XrtcRtpRxOnNackFn)(uint32_t media_ssrc, const uint16_t *seqs,
                                  uint32_t count, void *user);

/// @brief 入站包携带 transport-wide 序号时的回调（到达时刻为 uptime µs，
/// 附带包的媒体 SSRC），供接收端 TWCC 反馈生成器记录。
typedef void (*XrtcRtpRxOnTwccFn)(uint16_t sequence, uint64_t arrival_us,
                                  uint32_t media_ssrc, void *user);

/// @brief 出站 Receiver Report report block 所需的接收统计快照
/// （RFC 3550 §6.4.1）。
typedef struct XrtcRtpRrStats {
    bool initialized;          ///< 是否已收到过包；false 时其余字段无意义
    uint8_t fraction_lost;     ///< 最近一个 RR 区间的丢包率（1/256 定点）
    int32_t cumulative_packets_lost; ///< expected - received，可为负
    uint32_t extended_highest_sequence; ///< cycles << 16 | max_seq
    uint32_t jitter;           ///< RTP 时间戳单位的抖动估计
} XrtcRtpRrStats;

/// @brief 窗口级接收质量统计（QoS 监控用，与 RR 区间解耦）。
typedef struct XrtcRtpWindowStats {
    bool initialized;     ///< 窗口起点前是否已见过包
    uint32_t expected;    ///< 窗口内期望收到的媒体包数（序号空间跨度）
    uint32_t received;    ///< 窗口内实际收到的媒体包数（含乱序/重传补齐）
    uint32_t disordered;  ///< 窗口内乱序到达的包数
    uint64_t jb_dropped;  ///< 窗口内 JitterBuffer 丢弃的包数（含过期帧）
    double loss_ratio;    ///< (expected-received)/expected，钳制到 [0,1]
    double jitter_ms;     ///< 窗口末抖动估计（毫秒）
} XrtcRtpWindowStats;

typedef struct XrtcRtpReceiver XrtcRtpReceiver;

/// @brief 创建接收器，指定远端 SSRC、PT 和 RTP 时钟频率（0 用默认）。
XrtcRtpReceiver *xrtc_rtp_receiver_create(XrtcJbKind kind, uint32_t ssrc,
                                          uint8_t payload_type,
                                          uint32_t clock_rate);
void xrtc_rtp_receiver_destroy(XrtcRtpReceiver *r);

void xrtc_rtp_receiver_configure_rtx(XrtcRtpReceiver *r, uint32_t rtx_ssrc,
                                     uint8_t rtx_payload_type);
void xrtc_rtp_receiver_set_on_frame(XrtcRtpReceiver *r,
                                    XrtcRtpRxOnFrameFn fn, void *user);
void xrtc_rtp_receiver_set_nack_handler(XrtcRtpReceiver *r,
                                        XrtcRtpRxOnNackFn fn, void *user);
void xrtc_rtp_receiver_set_nack_enabled(XrtcRtpReceiver *r, bool enabled);
/// @brief 设置传输层测得 RTT；0 表示未知并使用保守默认值。
void xrtc_rtp_receiver_set_nack_rtt_ms(XrtcRtpReceiver *r, uint32_t rtt_ms);
/// @brief 设置本端 SDP 声明的 TWCC / abs-send-time 扩展 id；0 表示不解析。
void xrtc_rtp_receiver_set_twcc_ext_id(XrtcRtpReceiver *r, uint8_t ext_id);
void xrtc_rtp_receiver_set_abs_send_time_ext_id(XrtcRtpReceiver *r,
                                                uint8_t ext_id);
void xrtc_rtp_receiver_set_on_twcc_received(XrtcRtpReceiver *r,
                                            XrtcRtpRxOnTwccFn fn, void *user);

/// @brief 接收一条明文 RTP 或 RTX 包。
/// @return SSRC/PT 不匹配或解析失败时返回 false；RTX 会恢复为原 RTP。
bool xrtc_rtp_receiver_handle_decrypted(XrtcRtpReceiver *r,
                                        const uint8_t *data, uint32_t len);

/// @brief 扫描缺失序号并在满足重试节流条件时触发 NACK 回调。
void xrtc_rtp_receiver_scan_and_request_nacks(XrtcRtpReceiver *r);

uint32_t xrtc_rtp_receiver_ssrc(const XrtcRtpReceiver *r);
XrtcJbKind xrtc_rtp_receiver_kind(const XrtcRtpReceiver *r);
uint32_t xrtc_rtp_receiver_packets_received(const XrtcRtpReceiver *r);
uint32_t xrtc_rtp_receiver_bytes_received(const XrtcRtpReceiver *r);
double xrtc_rtp_receiver_jitter(const XrtcRtpReceiver *r);
uint64_t xrtc_rtp_receiver_nack_sent(const XrtcRtpReceiver *r);

/// @brief 采集 RR 统计快照；同时推进区间基准供下次计算 fraction lost。
/// 可由报告线程调用，内部有锁。
void xrtc_rtp_receiver_collect_rr_stats(XrtcRtpReceiver *r,
                                        XrtcRtpRrStats *out);

/// @brief 采集并重置窗口级接收质量统计（QoS 监控用）。首次调用时
/// initialized=false（仅建立基准，不产出丢包率）。
void xrtc_rtp_receiver_take_window_stats(XrtcRtpReceiver *r,
                                         XrtcRtpWindowStats *out);

/// @brief 会话累计的 JitterBuffer 丢弃包数。
uint64_t xrtc_rtp_receiver_jb_dropped_total(const XrtcRtpReceiver *r);

#ifdef __cplusplus
}
#endif

#endif // XRTC_RTP_RTP_RECEIVER_H_
