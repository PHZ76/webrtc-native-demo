// rtcp_handler.h — 明文 RTCP 复合包解析器与报告构造器。
//
// 仅处理明文 RTCP 报文，SRTCP 加解密由 ICE 传输边界统一完成。

#ifndef XRTC_RTCP_RTCP_HANDLER_H_
#define XRTC_RTCP_RTCP_HANDLER_H_

#include <stdbool.h>
#include <stdint.h>

#include "rtcp/rtcp_packet.h"

#ifdef __cplusplus
extern "C" {
#endif

/// @brief 从远端 Receiver Report 提取的接收质量统计。
typedef struct XrtcRtcpReceiverReportStats {
    uint32_t source_ssrc;
    uint8_t fraction_lost;
    uint32_t packets_lost;
    uint32_t highest_sequence;
    uint32_t jitter;
    uint32_t rtt_ms;
} XrtcRtcpReceiverReportStats;

/// @brief 构造出站 Sender Report 所需的发送流统计快照。
typedef struct XrtcRtcpSenderReportInfo {
    uint32_t ssrc;
    uint32_t rtp_timestamp;
    uint32_t packet_count;
    uint32_t octet_count;
} XrtcRtcpSenderReportInfo;

/// @brief 构造出站 Receiver Report report block 所需的接收统计
/// （RFC 3550 §6.4.1）。
typedef struct XrtcRtcpReceiverReportInfo {
    uint32_t media_ssrc;              ///< report block 的 source SSRC
    uint8_t fraction_lost;            ///< 最近区间的丢包率（1/256 定点）
    int32_t cumulative_packets_lost;  ///< 累计丢包，可为负（取低 24 位）
    uint32_t extended_highest_sequence;
    uint32_t jitter;                  ///< RTP 时间戳单位
    uint32_t last_sr;                 ///< 最近 SR 的 NTP 中间 32 位；无 SR 为 0
    uint32_t delay_since_last_sr;     ///< 1/65536 秒；无 SR 为 0
} XrtcRtcpReceiverReportInfo;

/// @brief 明文 RTCP 出站回调；通常绑定 ICE 发送通道。
typedef bool (*XrtcRtcpSendFn)(const uint8_t *data, uint32_t len, void *user);
/// @brief 入站 PLI/FIR 回调（参数为媒体 SSRC）。
typedef void (*XrtcRtcpOnPliFn)(uint32_t media_ssrc, void *user);
/// @brief 入站 NACK 通知回调。
typedef void (*XrtcRtcpOnNackFn)(uint32_t media_ssrc, uint32_t sequence_count,
                                 void *user);
/// @brief 入站 RR 统计回调。
typedef void (*XrtcRtcpOnRrFn)(const XrtcRtcpReceiverReportStats *stats,
                               void *user);
/// @brief 入站 TWCC feedback 原始字节回调（含 4 字节 RTCP 公共头的完整
/// 单包视图）；拥塞控制模块自行解析，本类不再展开 chunk/delta。
typedef void (*XrtcRtcpOnTwccRawFn)(const uint8_t *data, uint32_t len,
                                    void *user);
/// @brief 入站 NACK 处理回调；media_ssrc 为查找键（定位发送流），
/// 返回实际重发数。查找逻辑保留在回调内部，本类不感知重传器。
typedef uint32_t (*XrtcRtcpNackHandlerFn)(uint32_t media_ssrc,
                                          const uint16_t *seqs,
                                          uint32_t seq_count, void *user);
/// @brief 入站 Sender Report 回调，提供 NTP/RTP 映射以支持媒体同步。
typedef void (*XrtcRtcpOnSrFn)(uint32_t sender_ssrc, uint64_t ntp_timestamp,
                               uint32_t rtp_timestamp, uint32_t packet_count,
                               uint32_t octet_count, void *user);

/// @brief 明文 RTCP 处理器。SRTCP 由 ICE 边界加解密。
typedef struct XrtcRtcpHandler XrtcRtcpHandler;

XrtcRtcpHandler *xrtc_rtcp_handler_create(void);
void xrtc_rtcp_handler_destroy(XrtcRtcpHandler *h);

void xrtc_rtcp_handler_set_send(XrtcRtcpHandler *h, XrtcRtcpSendFn fn,
                                void *user);
void xrtc_rtcp_handler_set_nack_handler(XrtcRtcpHandler *h,
                                        XrtcRtcpNackHandlerFn fn, void *user);
void xrtc_rtcp_handler_set_on_pli(XrtcRtcpHandler *h, XrtcRtcpOnPliFn fn,
                                  void *user);
void xrtc_rtcp_handler_set_on_nack(XrtcRtcpHandler *h, XrtcRtcpOnNackFn fn,
                                   void *user);
void xrtc_rtcp_handler_set_on_rr(XrtcRtcpHandler *h, XrtcRtcpOnRrFn fn,
                                 void *user);
void xrtc_rtcp_handler_set_on_twcc_raw(XrtcRtcpHandler *h,
                                       XrtcRtcpOnTwccRawFn fn, void *user);
void xrtc_rtcp_handler_set_on_sr(XrtcRtcpHandler *h, XrtcRtcpOnSrFn fn,
                                 void *user);

/// @brief 处理 ICE 边界解密后的明文 RTCP 复合包。
void xrtc_rtcp_handler_handle_decrypted(XrtcRtcpHandler *h,
                                        const uint8_t *data, uint32_t len);

/// @brief 会话固定的本端 RTCP SSRC，用作 NACK/RR 的 sender SSRC。
uint32_t xrtc_rtcp_handler_local_ssrc(const XrtcRtcpHandler *h);

/// @brief 发送接收侧 RFC 4585 NACK。
void xrtc_rtcp_handler_send_nack(XrtcRtcpHandler *h, uint32_t media_ssrc,
                                 const uint16_t *seqs, uint32_t count);
/// @brief 发送 REMB（PT=206、FMT=15）：向发送方声明可用接收带宽。
void xrtc_rtcp_handler_send_remb(XrtcRtcpHandler *h, uint64_t bitrate_bps,
                                 const uint32_t *media_ssrcs,
                                 uint32_t ssrc_count);
/// @brief 发送 PLI（PT=206、FMT=1，RFC 4585）：请求对端立即产出 IDR。
void xrtc_rtcp_handler_send_pli(XrtcRtcpHandler *h, uint32_t media_ssrc);
/// @brief 发送携带真实接收统计的 Receiver Report；复合包前置 SDES CNAME。
void xrtc_rtcp_handler_send_receiver_report(
    XrtcRtcpHandler *h, const XrtcRtcpReceiverReportInfo *info);
/// @brief 发送 SR、SDES CNAME 和 XR DLRR 组成的复合报告。
void xrtc_rtcp_handler_send_sender_report(
    XrtcRtcpHandler *h, const XrtcRtcpSenderReportInfo *info,
    const XrtcRtcpDlrrReport *dlrr_reports, uint32_t dlrr_count);

#ifdef __cplusplus
}
#endif

#endif // XRTC_RTCP_RTCP_HANDLER_H_
