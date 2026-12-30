// rtcp_agent.h — RTCP 编排器。
//
// 驱动周期性 SR/RR/REMB 报告、NACK 扫描、反馈统计与 RTT 回灌；仅处理明文 RTCP。
// 通过 ops 回调表与 RTP 收发流解耦；注册表与统计由内部互斥锁保护，支持跨线程调用。

#ifndef XRTC_RTCP_RTCP_AGENT_H_
#define XRTC_RTCP_RTCP_AGENT_H_

#include <stdbool.h>
#include <stdint.h>

#include "rtcp/rtcp_handler.h"

#ifdef __cplusplus
extern "C" {
#endif

/// @brief 接收流的 RR 统计。
typedef struct XrtcRtcpRrStats {
    uint8_t fraction_lost;
    int32_t cumulative_packets_lost;
    uint32_t extended_highest_sequence;
    uint32_t jitter;
} XrtcRtcpRrStats;

/// @brief 远端 inbound 统计快照。
typedef struct XrtcRemoteInboundStats {
    uint32_t ssrc;
    uint32_t packets_lost;
    uint8_t fraction_lost;
    uint32_t highest_sequence;
    uint32_t jitter;
    uint32_t rtt_ms;
    uint64_t timestamp_ms;
} XrtcRemoteInboundStats;

/// @brief 发送流操作表：rtp_sender 注册时填充（非拥有，流销毁前须注销
/// 或保证生命周期长于 agent）。
typedef struct XrtcRtcpSenderOps {
    void *ctx;
    uint32_t (*ssrc)(void *ctx);
    uint32_t (*handle_nack)(void *ctx, const uint16_t *seqs, uint32_t count);
    uint32_t (*rtp_timestamp_now)(void *ctx);
    uint32_t (*packets_sent)(void *ctx);
    uint32_t (*octets_sent)(void *ctx);
} XrtcRtcpSenderOps;

/// @brief 接收流操作表：rtp_receiver 注册时填充。
typedef struct XrtcRtcpReceiverOps {
    void *ctx;
    uint32_t (*ssrc)(void *ctx);
    void (*collect_rr_stats)(void *ctx, XrtcRtcpRrStats *out);
    void (*scan_and_request_nacks)(void *ctx);
    void (*set_nack_rtt_ms)(void *ctx, uint32_t rtt_ms);
} XrtcRtcpReceiverOps;

typedef struct XrtcRtcpAgent XrtcRtcpAgent;

XrtcRtcpAgent *xrtc_rtcp_agent_create(void);
void xrtc_rtcp_agent_destroy(XrtcRtcpAgent *a);

/// @brief 返回用于入站明文 RTCP 分流的处理器。
XrtcRtcpHandler *xrtc_rtcp_agent_handler(XrtcRtcpAgent *a);

/// @brief 设置明文 RTCP 出站通道，通常为 ICE 发送通道。
void xrtc_rtcp_agent_set_send(XrtcRtcpAgent *a, XrtcRtcpSendFn fn, void *user);
// TWCC feedback 原始字节与远端 RR 统计转发（经 PC 中转给拥塞控制）。
void xrtc_rtcp_agent_set_on_twcc_raw(XrtcRtcpAgent *a,
                                     XrtcRtcpOnTwccRawFn fn, void *user);
void xrtc_rtcp_agent_set_on_rr(XrtcRtcpAgent *a, XrtcRtcpOnRrFn fn,
                               void *user);

/// @brief 设置远端关键帧请求回调（入站 PLI/FIR 触发，参数为媒体 SSRC）。
/// @details 回调在 RTCP I/O 线程触发、内部锁外执行。未设置时 PLI/FIR 仍
/// 计数（PliCountFor）但不上抛。
void xrtc_rtcp_agent_set_on_key_frame(XrtcRtcpAgent *a,
                                      XrtcRtcpOnPliFn fn, void *user);

/// @brief 注册非拥有的发送或接收流（ops 整体拷贝存入）。
bool xrtc_rtcp_agent_add_sender(XrtcRtcpAgent *a,
                                const XrtcRtcpSenderOps *ops);
bool xrtc_rtcp_agent_add_receiver(XrtcRtcpAgent *a,
                                  const XrtcRtcpReceiverOps *ops);
/// @brief 按 ops.ctx 注销接收流；未命中返回 false。
/// @details 接收流重建/移除时调用，避免旧 receiver 悬垂指针被报告线程
/// 访问。删除后注册表顺序可能变化（末尾元素覆盖）。
bool xrtc_rtcp_agent_remove_receiver(XrtcRtcpAgent *a, void *ctx);

/// @brief 周期驱动；内部决定是否发送报告并扫描接收流 NACK。
void xrtc_rtcp_agent_poll(XrtcRtcpAgent *a, uint64_t now_ms);

/// @brief 追加远端 RR 统计并查询按 SSRC 计数的 NACK/PLI。
/// @return 写入条数（截断到 out_cap）。
uint32_t xrtc_rtcp_agent_append_remote_inbound_stats(
    XrtcRtcpAgent *a, XrtcRemoteInboundStats *out, uint32_t out_cap);
uint32_t xrtc_rtcp_agent_nack_count_for(XrtcRtcpAgent *a, uint32_t ssrc);
uint32_t xrtc_rtcp_agent_pli_count_for(XrtcRtcpAgent *a, uint32_t ssrc);

#ifdef __cplusplus
}
#endif

#endif // XRTC_RTCP_RTCP_AGENT_H_
