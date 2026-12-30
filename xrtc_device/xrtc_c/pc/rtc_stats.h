// rtc_stats.h — 统计信息聚合。
//
// 只读遍历发送器/接收器/RTCP agent 与数据通道，组装 XrtcStats 快照数组；
// 调用方（peer_connection）负责在状态锁保护下获取一致快照。

#ifndef XRTC_PC_RTC_STATS_H_
#define XRTC_PC_RTC_STATS_H_

#include <stdint.h>

#include "cc/probe_controller.h"
#include "data/data_channel_manager.h"
#include "rtp/rtp_receiver.h"
#include "rtp/rtp_sender.h"
#include "rtcp/rtcp_agent.h"
#include "xrtc.h"

#ifdef __cplusplus
extern "C" {
#endif

void xrtc_pc_get_probe_snapshot(XrtcPeerConnection *pc,
                                XrtcProbeSnapshot *snapshot);

/// @brief 采集统计快照（transport + 逐发送/接收流 + 远端 RR + 数据通道）。
/// @return 写入条数（截断到 cap）；out 为 NULL 时返回所需条数。
uint32_t xrtc_pc_collect_stats(XrtcRtpSender **senders, uint32_t sender_count,
                               XrtcRtpReceiver **receivers,
                               uint32_t receiver_count, XrtcRtcpAgent *rtcp,
                               XrtcDcManager *dc_mgr, XrtcStats *out,
                               uint32_t cap);

#ifdef __cplusplus
}
#endif

#endif // XRTC_PC_RTC_STATS_H_
