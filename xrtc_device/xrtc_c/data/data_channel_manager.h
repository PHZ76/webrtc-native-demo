// data_channel_manager.h — DataChannel、DCEP 与 SctpSession 编排器。
//
// 负责通道注册、SCTP association 生命周期、DCEP 握手与消息分发。
// 所有 usrsctp 操作投递到外部 rtc_queue 线程，避免阻塞 ICE I/O 线程。
// 线程模型：公开方法可在任意线程调用（内部互斥锁保护）；destroy 前须
// 确保 rtc_queue 已 shutdown。

#ifndef XRTC_DATA_DATA_CHANNEL_MANAGER_H_
#define XRTC_DATA_DATA_CHANNEL_MANAGER_H_

#include <stdbool.h>
#include <stdint.h>

#include "data/data_channel.h"
#include "data/data_channel_registry.h"
#include "data/sctp_session.h"
#include "net/timer_queue.h"
#include "platform/plat_thread.h"

#ifdef __cplusplus
extern "C" {
#endif

/// pending SCTP 包环形队列容量；满时背压丢包（写日志）。
#define XRTC_DCM_MAX_PENDING 32

/// @brief 投递到用户队列的事件种类（由 PC 事件池 dispatch）。
typedef enum XrtcDcEventKind {
    XRTC_DC_EV_OPEN = 0, // dispatch：dc mark_open（DCEP 开通/ACK/远端通道）
    XRTC_DC_EV_CLOSE,    // dispatch：dc notify_closed（状态已同步迁移）
    XRTC_DC_EV_MESSAGE,  // dispatch：dc deliver_message（data 为消息拷贝）
    XRTC_DC_EV_REMOTE,   // dispatch：dc mark_open + PC on_data_channel 通知
} XrtcDcEventKind;

/// @brief 用户事件投递回调（由 PeerConnection 注入）。
/// @param dc 事件目标通道（投递方负责 ref，dispatch/丢弃后归还）。
/// @param data/len 仅 MESSAGE 有效（入站消息，投递方拷贝）；binary 同。
typedef void (*XrtcDcPostEventFn)(XrtcDcEventKind kind, XrtcDataChannel *dc,
                                  const uint8_t *data, uint32_t len,
                                  bool binary, void *ctx);

/// @brief 单条 data-channel 统计快照（peer_connection 组装 XrtcStats 用）。
typedef struct XrtcDcStatsItem {
    uint16_t sid;
    XrtcDataChannelState state;
    uint64_t messages_sent;
    uint64_t bytes_sent;
    uint64_t messages_received;
    uint64_t bytes_received;
} XrtcDcStatsItem;

typedef struct XrtcDcManager XrtcDcManager;

/// @brief 创建编排器（owned）。
/// @param rtc_queue borrowed：usrsctp 操作线程（PC 持有）。
/// @param post_event 用户事件投递回调。
XrtcDcManager *xrtc_dc_manager_create(XrtcTimerQueue *rtc_queue,
                                      XrtcDcPostEventFn post_event,
                                      void *post_event_ctx);
/// @brief = Close + 释放（前置：rtc_queue 已 shutdown）。
void xrtc_dc_manager_destroy(XrtcDcManager *mgr);

/// @brief 创建本地通道；SCTP 未启动时会先注册、待关联建立后再 DCEP 开通。
/// @return refs=1 归调用方（registry 另持一份）；negotiated SID 冲突或
/// 通道数满时返回 NULL。
XrtcDataChannel *xrtc_dc_manager_create_channel(
    XrtcDcManager *mgr, const char *label, const XrtcDataChannelInit *init);

/// @brief 远端 SDP 含 m=application 时调用（触发 SCTP 启动意愿）。
void xrtc_dc_manager_set_want(XrtcDcManager *mgr);
bool xrtc_dc_manager_want(XrtcDcManager *mgr);

/// @brief SDP answer 确定本端 DTLS 角色后调用：SCTP 未启动时按 RFC 8832
/// 重排自动分配的 stream id 奇偶。
void xrtc_dc_manager_set_local_is_dtls_client(XrtcDcManager *mgr,
                                              bool is_client);

/// @brief 在 DTLS 连通后异步启动 SCTP；可重复调用。
void xrtc_dc_manager_start_async(XrtcDcManager *mgr,
                                 XrtcSctpOutboundFn outbound, void *user);

/// @brief 输入 DTLS 解出的 SCTP 数据；可从 ICE I/O 线程调用（深拷贝投递）。
void xrtc_dc_manager_on_sctp_packet(XrtcDcManager *mgr, const uint8_t *data,
                                    uint32_t len);

/// @brief 开通待办通道（库内接口）：negotiated 通道直接投递 OPEN，其余
/// 经 DCEP OPEN 开通；前置 ready && association_up。
void xrtc_dc_manager_open_pending(XrtcDcManager *mgr);

/// @brief 采集每通道统计快照；返回写入条数（截断到 cap）。
uint32_t xrtc_dc_manager_snapshot_stats(XrtcDcManager *mgr,
                                        XrtcDcStatsItem *out, uint32_t cap);

/// @brief 关闭 SCTP 并通知全部通道 Closed；可重复调用。
void xrtc_dc_manager_close(XrtcDcManager *mgr);

#ifdef __cplusplus
}
#endif

#endif // XRTC_DATA_DATA_CHANNEL_MANAGER_H_
