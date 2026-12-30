// packet_history.h — 发送侧 RTP NACK 重传历史。
//
// 采用固定容量环形缓冲与显式引用计数：lookup 返回 grabbed 指针，调用方须用
// xrtc_ph_release 归还；窗口淘汰仅摘除条目，最后一个引用归零时释放。
// 内部由互斥锁保护，调用方无需外部同步。

#ifndef XRTC_NACK_PACKET_HISTORY_H_
#define XRTC_NACK_PACKET_HISTORY_H_

#include <stdbool.h>
#include <stdint.h>

#include "rtp/rtp_packet.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct XrtcPacketHistory XrtcPacketHistory;

/// @brief 创建历史；capacity clamp 到 [1, 16384]，max_age_ms 为 0 表示不按时间淘汰。
XrtcPacketHistory *xrtc_ph_create(uint32_t capacity, uint64_t max_age_ms);
void xrtc_ph_destroy(XrtcPacketHistory *h);

/// @brief 深拷贝已成功交给 ICE 的原始 RTP 包（raw 视图或序列化结果均可）。
/// @note 发送失败的包不得调用。
bool xrtc_ph_store(XrtcPacketHistory *h, const XrtcRtpPacket *packet);

/// @brief 查询 NACK 序号，命中的包以 grabbed 指针写入 out（引用计数 +1）。
/// @param out_misses 可为 NULL，返回未命中数。
/// @return 实际写入 out 的条数；调用方对每个条目必须调用 xrtc_ph_release。
uint32_t xrtc_ph_lookup(XrtcPacketHistory *h,
                        const uint16_t *seq_list, uint32_t seq_count,
                        XrtcRtpPacket **out, uint32_t out_cap,
                        uint32_t *out_misses);

/// @brief 归还一次 lookup 引用；引用归零且已被淘汰时释放内存。
/// 传入的指针变量被置 NULL。
void xrtc_ph_release(XrtcPacketHistory *h, XrtcRtpPacket **pkt_ptr);

/// @brief 当前窗口内条数。
uint32_t xrtc_ph_size(XrtcPacketHistory *h);

#ifdef __cplusplus
}
#endif

#endif // XRTC_NACK_PACKET_HISTORY_H_
