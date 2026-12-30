// media_track.h — MediaTrack 与 RtpTransceiver 内部实现。
//
// 采用互斥锁保护的侵入式引用计数与固定容量内嵌缓冲；所有字段访问由
// 各自对象内嵌互斥锁保护，WriteFrame 持锁调用 RtpSender（无反向回调）。

#ifndef XRTC_PC_MEDIA_TRACK_H_
#define XRTC_PC_MEDIA_TRACK_H_

#include <stdbool.h>
#include <stdint.h>

#include "platform/plat_thread.h"
#include "rtp/rtp_sender.h"
#include "sdp/sdp_negotiation.h" // XRTC_SDP_ID_LEN / XRTC_SDP_MID_LEN
#include "xrtc.h"

#ifdef __cplusplus
extern "C" {
#endif

// ============================================================================
// MediaTrack
// ============================================================================

struct XrtcMediaTrack {
    XrtcMediaKind kind;
    char track_id[XRTC_SDP_ID_LEN];
    bool is_remote;
    XrtcPlatMutex mu; // 保护以下全部字段
    uint32_t refs;
    char stream_id[XRTC_SDP_ID_LEN];
    XrtcOnFrameFn on_frame; // 仅远端轨使用
    void *on_frame_user;
    /// 仅本地轨使用；borrowed（PeerConnection 拥有，Close 时清空）。
    XrtcRtpSender *sender;
};

/// @brief 创建本地/远端轨（refs=1 归调用方）。失败返回 NULL。
XrtcMediaTrack *xrtc_track_create(XrtcMediaKind kind, const char *track_id,
                                  bool is_remote);

// ---- 库内接口（peer_connection 编排用）----

/// @brief 绑定/解绑发送引擎（borrowed；PC Close 时传 NULL 解绑）。
void xrtc_track_bind_sender(XrtcMediaTrack *t, XrtcRtpSender *sender);
void xrtc_track_set_stream_id(XrtcMediaTrack *t, const char *stream_id);
/// @brief 投递一条组帧完成的帧（在用户任务队列线程触发 on_frame）。
void xrtc_track_deliver_frame(XrtcMediaTrack *t, const XrtcFrame *frame);

// ============================================================================
// RtpTransceiver
// ============================================================================

struct XrtcRtpTransceiver {
    XrtcMediaKind kind;
    XrtcPlatMutex mu; // 保护以下全部字段
    uint32_t refs;
    XrtcTransceiverDirection direction;
    XrtcTransceiverDirection current_direction;
    char mid[XRTC_SDP_MID_LEN];
    /// AddTrack 传入的 stream_id（本端发送流的 msid 身份）。
    char stream_id[XRTC_SDP_ID_LEN];
    XrtcMediaTrack *local_track;  // ref'd
    XrtcMediaTrack *remote_track; // ref'd
    /// 发送引擎（borrowed；PeerConnection 拥有，Close 时清空）。
    XrtcRtpSender *sender;
};

/// @brief 创建 transceiver（refs=1 归调用方）。失败返回 NULL。
XrtcRtpTransceiver *xrtc_transceiver_create(XrtcMediaKind kind,
                                            XrtcTransceiverDirection direction);

// ---- 库内接口（均不在内部加 state_mu；字段锁自理）----

void xrtc_transceiver_set_mid(XrtcRtpTransceiver *tx, const char *mid);
void xrtc_transceiver_set_current_direction(XrtcRtpTransceiver *tx,
                                            XrtcTransceiverDirection dir);
void xrtc_transceiver_set_direction(XrtcRtpTransceiver *tx,
                                    XrtcTransceiverDirection dir);
/// @brief 直接挂接本地轨（grab 引用；校验由 peer_connection 完成）。
void xrtc_transceiver_assign_local_track(XrtcRtpTransceiver *tx,
                                         XrtcMediaTrack *track);
void xrtc_transceiver_set_remote_track(XrtcRtpTransceiver *tx,
                                       XrtcMediaTrack *track);
void xrtc_transceiver_set_sender(XrtcRtpTransceiver *tx,
                                 XrtcRtpSender *sender);
void xrtc_transceiver_set_stream_id(XrtcRtpTransceiver *tx,
                                    const char *stream_id);
/// @brief 发送引擎（borrowed）。
XrtcRtpSender *xrtc_transceiver_sender(const XrtcRtpTransceiver *tx);
/// @brief stream_id（borrowed）。
const char *xrtc_transceiver_stream_id(const XrtcRtpTransceiver *tx);

#ifdef __cplusplus
}
#endif

#endif // XRTC_PC_MEDIA_TRACK_H_
