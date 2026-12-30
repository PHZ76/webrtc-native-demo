// rtp_rtx_sender.h — NACK 重传发送器。
//
// 维护已发 RTP 包历史并响应远端 NACK，支持 RFC 4588 RTX 封装及音频原包重传，
// 通过令牌桶限制重传带宽；内部由互斥锁保护配置、令牌桶与统计。

#ifndef XRTC_NACK_RTP_RTX_SENDER_H_
#define XRTC_NACK_RTP_RTX_SENDER_H_

#include <stdbool.h>
#include <stdint.h>

#include "rtp/rtp_packet.h"

#ifdef __cplusplus
extern "C" {
#endif

/// @brief 媒体类别：音频允许原包重发，视频未协商 RTX 时忽略 NACK。
typedef enum XrtcRtxKind {
    XRTC_RTX_KIND_AUDIO = 0,
    XRTC_RTX_KIND_VIDEO = 1,
} XrtcRtxKind;

/// @brief 重协商会更新配置，NACK 处理时使用锁内快照。
typedef struct XrtcRtxConfig {
    bool rtx_enabled;        ///< 已协商 RTX（rtx_ssrc 与 rtx_payload_type 非 0）
    uint32_t rtx_ssrc;
    uint8_t rtx_payload_type;
    uint8_t twcc_ext_id;     ///< 0 表示未协商 TWCC 扩展
    XrtcRtxKind kind;
} XrtcRtxConfig;

/// @brief 发送 wire 字节回调。
typedef bool (*XrtcRtxSendFn)(const uint8_t *data, uint32_t len, void *user);
/// @brief 取下一个重传/TWCC 序号回调。
typedef uint16_t (*XrtcRtxNextSeqFn)(void *user);
/// @brief RTX 重传包发出时上报（twcc_seq 为重打的新序号）。
/// @details TWCC 反馈需要感知所有携带 transport-wide 序号的发送，
/// 否则对端反馈引用未知序号会被当作丢包。
typedef void (*XrtcRtxOnSentFn)(uint16_t twcc_seq, uint32_t bytes,
                                uint64_t send_time_us, bool is_padding, void *user);

/// @brief 管理发送历史，并响应远端 NACK。
/// @details 无发送队列与定时器，NACK 命中即在调用线程同步发出；
/// 带宽由令牌桶限制，预算不足的包直接丢弃并计入 throttled。
typedef struct XrtcRtxSender XrtcRtxSender;

XrtcRtxSender *xrtc_rtx_create(const XrtcRtxConfig *config,
                               XrtcRtxSendFn send_fn, void *send_user,
                               XrtcRtxNextSeqFn next_rtx_seq_fn,
                               void *next_rtx_seq_user,
                               XrtcRtxNextSeqFn next_twcc_seq_fn,
                               void *next_twcc_seq_user);
void xrtc_rtx_destroy(XrtcRtxSender *s);

/// @brief 处理已展开的 NACK 序号列表并返回实际重发数。
uint32_t xrtc_rtx_handle_nack(XrtcRtxSender *s,
                              const uint16_t *seqs, uint32_t seq_count);

/// @brief 记录一条已被下层成功接收的原始 RTP 包（缓存深拷贝）。
/// @note 发送失败的包不得调用此函数。
void xrtc_rtx_record_sent(XrtcRtxSender *s, const XrtcRtpPacket *packet);
void xrtc_rtx_configure(XrtcRtxSender *s, uint32_t rtx_ssrc,
                        uint8_t rtx_payload_type, uint8_t twcc_ext_id);

/// @brief 设置 RTX 重传发出回调（NULL 清除）。
void xrtc_rtx_set_on_sent(XrtcRtxSender *s, XrtcRtxOnSentFn fn, void *user);

/// @brief 运行时调整重传令牌桶速率上限（bps）。
void xrtc_rtx_set_bitrate_cap(XrtcRtxSender *s, uint64_t bps);

uint64_t xrtc_rtx_packets_sent(const XrtcRtxSender *s);
uint64_t xrtc_rtx_cache_misses(const XrtcRtxSender *s);
uint64_t xrtc_rtx_throttled(const XrtcRtxSender *s);

#ifdef __cplusplus
}
#endif

#endif // XRTC_NACK_RTP_RTX_SENDER_H_
