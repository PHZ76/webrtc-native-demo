// peer_connection.c — PeerConnection 核心编排实现。
//
// 负责整合 IceAgent（含 DTLS/SRTP 边界）、RtpSender、RtpReceiver、RtcpAgent、
// SDP、TWCC/GCC 与 DataChannel，采用 WebRTC Unified Plan 媒体模型。
// 线程模型：ICE EventLoop I/O 线程（入站/出站）、rtc_queue（5ms 节拍与
// 重传）、user_queue（用户回调串行投递，任务携带 tref 防悬垂）。

#include "xrtc.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdlib.h>
#include <string.h>

#include "cc/gcc_controller.h"
#include "cc/twcc_feedback_generator.h"
#include "cc/twcc_sequence_allocator.h"
#include "crypto/dtls_types.h"
#include "data/data_channel_manager.h"
#include "ice/ice_agent.h"
#include "ice/ice_utils.h"
#include "net/timer_queue.h"
#include "net/work_queue.h"
#include "pc/media_track.h"
#include "pc/rtc_stats.h"
#include "platform/plat_time.h"
#include "rtp/rtp_packet.h" // xrtc_is_rtcp_payload_type
#include "rtp/rtp_receiver.h"
#include "rtcp/rtcp_agent.h"
#include "sdp/sdp_description.h"
#include "sdp/sdp_negotiation.h"
#include "util/log.h"
#include "util/random.h"
#include "util/task_ref.h"

#define PC_RTC_TICK_MS 5
#define PC_MAX_USER_EVENTS 64

// ============================================================================
// 用户回调事件池
//
// 事件全部挂在 all-list 上，destroy 统一释放，被 kill 跳过的事件也不泄漏。
// 高频媒体帧/DataChannel 消息达到容量后背压丢弃；TRACK、连接状态等低频
// 控制事件允许扩容，避免媒体背压导致控制通知永久丢失。
// ============================================================================

typedef enum PcEventKind {
    PC_EV_STATE = 0,
    PC_EV_CANDIDATE,
    PC_EV_TRACK,
    PC_EV_KEYFRAME,
    PC_EV_TARGET_BITRATE,
    PC_EV_FRAME,
    PC_EV_DC_OPEN,
    PC_EV_DC_CLOSE,
    PC_EV_DC_MESSAGE,
    PC_EV_DC_REMOTE,
} PcEventKind;

typedef struct PcUserEvent {
    PcEventKind kind;
    XrtcPeerConnection *pc; // borrowed 属主（dispatch 后回收事件用）
    struct PcUserEvent *next_all;
    struct PcUserEvent *next_free;
    union {
        struct {
            XrtcOnConnectionStateFn fn;
            void *user;
            XrtcPeerConnectionState state;
        } state;
        struct {
            XrtcOnIceCandidateFn fn;
            void *user;
            XrtcIceCandidate candidate;
        } candidate;
        struct {
            XrtcOnTrackFn fn;
            void *user;
            XrtcRtpTransceiver *tx; // ref'd（dispatch 后归还）
            XrtcMediaTrack *remote_track; // ref'd；识别并丢弃过期事件
        } track;
        struct {
            XrtcOnKeyFrameFn fn;
            void *user;
            XrtcMediaKind kind;
            uint32_t media_ssrc;
        } keyframe;
        struct {
            XrtcOnTargetBitrateFn fn;
            void *user;
            uint32_t bps;
        } target_bitrate;
        struct {
            XrtcMediaTrack *track; // ref'd（dispatch 后归还）
            XrtcFrame frame;
            uint8_t *bytes; // owned：frame.data 的深拷贝缓冲
            uint32_t bytes_cap;
        } frame;
        struct {
            XrtcDataChannel *dc;    // ref'd（dispatch 后归还）
            XrtcOnDataChannelFn fn; // 仅 REMOTE：on_data_channel 快照
            void *user;
            uint8_t *bytes;    // owned：MESSAGE 的消息深拷贝
            uint32_t bytes_cap;
            uint32_t len;
            bool binary;
        } dc;
    } u;
} PcUserEvent;

// ============================================================================
// PeerConnection
// ============================================================================

/// 接收槽位：与收发器下标一一对应、内嵌于 PC（地址在 PC 生命周期内稳定）。
/// 服务端重协商可对同一 mid 复用槽位：远端轨/receiver 随 SDP 变化重建，
/// 而 RTCP ops 的 ctx 始终指向本槽位，避免 receiver 销毁后悬垂。
/// 生命周期字段由 rx_mu 保护；锁序 rx_mu → state_mu。
typedef struct PcReceiverSlot {
    XrtcPeerConnection *pc;    // borrowed：所属 PC
    XrtcRtpTransceiver *tx;    // borrowed：PC 收发器表持有 ref
    XrtcRtpReceiver *receiver; // owned（rx_mu 保护）
    XrtcMediaTrack *track;     // ref'd（rx_mu 保护）：帧投递目标
    uint32_t ssrc;             // 当前 receiver 匹配的远端主 SSRC
    uint8_t payload_type;      // 当前 receiver 匹配的主 PT
    uint32_t rtx_ssrc;
    uint8_t rtx_payload_type;
    bool nack_enabled;
    uint8_t twcc_ext_id;
    uint8_t abs_send_time_ext_id;
} PcReceiverSlot;

struct XrtcPeerConnection {
    // --- 同步与线程基础设施 ---
    // 锁序：rx_mu → state_mu（接收槽位同步先取 rx_mu 再读协商状态；
    // 帧投递链也按此顺序取 state_mu）。
    XrtcPlatMutex rx_mu;          // 保护接收槽位（receiver/track/SSRC）
    XrtcPlatMutex state_mu;       // 保护协商状态、收发器表与描述信息
    XrtcTimerQueue *rtc_queue;    // owned：RTC 节拍 + ICE/DTLS 重传
    XrtcWorkQueue *user_queue;    // owned：用户回调串行投递
    XrtcTaskRef *tref;            // 投递到 user_queue 的任务存活标记

    // --- 传输与协议栈 ---
    XrtcIceAgent *ice;            // owned
    XrtcRtcpAgent *rtcp;          // owned
    XrtcDcManager *dc_mgr;        // owned：DataChannel 编排器

    // --- 媒体收发 ---
    XrtcRtpTransceiver *transceivers[XRTC_SDP_MAX_MEDIA]; // ref'd
    uint32_t transceiver_count;
    XrtcRtpSender *senders[XRTC_SDP_MAX_MEDIA];           // owned
    uint32_t sender_count;
    /// 接收槽位（与 transceivers 同下标；内嵌不分配）。
    PcReceiverSlot receiver_slots[XRTC_SDP_MAX_MEDIA];
    bool dtls_connected; // DTLS 连通后才允许创建接收器
    XrtcIceCandidateInfo local_candidates[XRTC_SDP_MAX_CANDIDATES];
    uint32_t local_candidate_count;

    // --- 本地 SDP 描述状态 ---
    bool has_local_description;
    XrtcSdpType local_description_type;
    char *local_description_sdp; // owned

    // --- 远端协商信息 ---
    XrtcSdpDtlsSetupRole remote_setup;
    bool remote_ice_lite;
    XrtcSdpRemoteInfo remote_info; // 内嵌（media/candidates 固定容量）

    // --- TWCC（会话级序号空间 + 接收端反馈生成 + 发送端 GCC） ---
    XrtcTwccSeqAllocator twcc_alloc; // 内嵌
    XrtcTwccFbGen *twcc_fb;          // owned
    // 发送端 GCC：on_sent 来自应用发送线程，on_feedback 来自
    // ICE I/O 线程，gcc_mu 负责串行化（控制器本体无锁）。
    XrtcGccController gcc;           // 内嵌
    XrtcPlatMutex gcc_mu;
    // gcc_event_mu 串行化"计算+投递"整体，保证并发目标码率事件的顺序；
    // 锁序：event_mu → gcc_mu / state_mu；gcc_mu 内绝不再取其他锁。
    XrtcPlatMutex gcc_event_mu;
    uint32_t probe_packet_reserved_bytes; // 仅 RTC 线程访问，发送失败时归还
    uint32_t fake_loss_percent; // 弱网诊断：出站 RTP 丢弃比例（0=关闭）
    uint32_t inbound_rtp_packets_seen;

    // --- 定时器 ---
    XrtcTimerId rtc_tick_timer;

    // --- 用户回调 ---
    XrtcOnIceCandidateFn on_ice_candidate;
    void *on_ice_candidate_user;
    XrtcOnConnectionStateFn on_state;
    void *on_state_user;
    XrtcOnTrackFn on_track;
    void *on_track_user;
    XrtcOnKeyFrameFn on_key_frame;
    void *on_key_frame_user;
    XrtcOnTargetBitrateFn on_target_bitrate;
    void *on_target_bitrate_user;
    XrtcOnDataChannelFn on_data_channel;
    void *on_data_channel_user;

    // --- 用户事件池 ---
    PcUserEvent *events_all;  // 全量链表（destroy 统一释放）
    PcUserEvent *events_free; // 空闲链表
    uint32_t events_count;

    // --- 连接状态 ---
    XrtcPeerConnectionState state;
    bool closed;
};

// ============================================================================
// 事件池
// ============================================================================

static PcUserEvent *pc_event_alloc(XrtcPeerConnection *pc, bool is_control) {
    // 调用方须持有 state_mu。控制事件低频且不可丢失，允许超过媒体事件池
    // 容量分配；媒体帧和消息达到上限后由调用方背压丢弃。
    PcUserEvent *ev = pc->events_free;
    if (ev == NULL) {
        if (!is_control && pc->events_count >= PC_MAX_USER_EVENTS)
            return NULL;
        ev = (PcUserEvent *)calloc(1, sizeof(*ev));
        if (ev == NULL)
            return NULL;
        ev->next_all = pc->events_all;
        pc->events_all = ev;
        ++pc->events_count;
    } else {
        pc->events_free = ev->next_free;
    }
    // 跨类型复用必须清空 union：上次事件的载荷（如 candidate 的 IP
    // 字符串）若残留，投递帧时会把 u.frame.bytes/bytes_cap 读成野指针
    // 交给 realloc/memcpy。
    memset(&ev->u, 0, sizeof(ev->u));
    ev->pc = pc;
    return ev;
}

static void pc_event_recycle(XrtcPeerConnection *pc, PcUserEvent *ev) {
    // 调用方须持有 state_mu；载荷中的引用须已由调用方归还。
    // 深拷贝缓冲随回收释放：union 复用会覆盖指针，跨 kind 保留到 destroy
    // 反而丢失（泄漏），故回收即释放，下次使用重新分配。
    if (ev->kind == PC_EV_FRAME) {
        free(ev->u.frame.bytes);
        ev->u.frame.bytes = NULL;
        ev->u.frame.bytes_cap = 0;
    } else if (ev->kind == PC_EV_DC_MESSAGE) {
        free(ev->u.dc.bytes);
        ev->u.dc.bytes = NULL;
        ev->u.dc.bytes_cap = 0;
    }
    ev->next_free = pc->events_free;
    pc->events_free = ev;
}

static void pc_events_destroy_all(XrtcPeerConnection *pc) {
    PcUserEvent *ev = pc->events_all;
    while (ev != NULL) {
        PcUserEvent *next = ev->next_all;
        if (ev->kind == PC_EV_FRAME)
            free(ev->u.frame.bytes);
        if (ev->kind == PC_EV_DC_MESSAGE)
            free(ev->u.dc.bytes);
        if (ev->kind == PC_EV_TRACK)
            xrtc_track_unref(ev->u.track.remote_track);
        free(ev);
        ev = next;
    }
    pc->events_all = NULL;
    pc->events_free = NULL;
    pc->events_count = 0;
}

// ============================================================================
// 小工具
// ============================================================================

static XrtcJbKind pc_to_jb_kind(XrtcMediaKind kind) {
    return kind == XRTC_MEDIA_VIDEO ? XRTC_JB_VIDEO : XRTC_JB_AUDIO;
}

static XrtcSdpDirection pc_to_sdp_direction(XrtcTransceiverDirection d) {
    // 枚举数值一致（SENDRECV/SENDONLY/RECVONLY/INACTIVE = 0..3）。
    return (XrtcSdpDirection)d;
}

static XrtcTransceiverDirection
pc_from_sdp_direction(XrtcSdpDirection d) {
    return (XrtcTransceiverDirection)d;
}

static XrtcTransceiverDirection
pc_reverse_direction(XrtcTransceiverDirection d) {
    switch (d) {
    case XRTC_DIRECTION_SENDONLY:
        return XRTC_DIRECTION_RECVONLY;
    case XRTC_DIRECTION_RECVONLY:
        return XRTC_DIRECTION_SENDONLY;
    default:
        return d;
    }
}

// ============================================================================
// ICE 发送 trampoline（明文 RTP/RTCP 出口；SRTP 在 ICE 边界加密）
// ============================================================================

// 弱网诊断开关（仅测试用）：XRTC_FAKE_LOSS_PERCENT=0~100 按比例丢弃
// 出站 RTP（RTCP 不丢，保证对端回执能回来驱动 GCC）。生产环境勿设。
static bool pc_ice_send(const uint8_t *data, uint32_t len, void *user) {
    XrtcPeerConnection *pc = (XrtcPeerConnection *)user;
    if (pc->fake_loss_percent > 0 && len > 1 && data[1] < 192 &&
        xrtc_random_u32() % 100 < pc->fake_loss_percent)
        return true; // 模拟链路丢包：直接丢弃但声称已发
    return pc->ice != NULL && xrtc_ice_send_data(pc->ice, data, len);
}

/// @brief SCTP 出站：封装为 DTLS application data 经 ICE 发送。
static bool pc_sctp_outbound(const uint8_t *data, uint32_t len, void *user) {
    XrtcPeerConnection *pc = (XrtcPeerConnection *)user;
    return pc->ice != NULL &&
           xrtc_ice_send_application_data(pc->ice, data, len);
}

/// @brief 从 DTLS 解出的 SCTP 数据（ICE I/O 线程）。
static void pc_on_sctp_data(const uint8_t *data, uint32_t len, void *user) {
    XrtcPeerConnection *pc = (XrtcPeerConnection *)user;
    if (pc->dc_mgr != NULL)
        xrtc_dc_manager_on_sctp_packet(pc->dc_mgr, data, len);
}

// ============================================================================
// 用户事件投递
// ============================================================================

// work_queue 任务入口（user_queue 线程）；tref 保证仅在 PC 存活期间执行。
static void pc_event_task(void *arg);

static bool pc_post_event(XrtcPeerConnection *pc, PcUserEvent *ev) {
    return xrtc_work_queue_post(pc->user_queue, pc->tref, pc_event_task, ev);
}

static void pc_event_task(void *arg) {
    PcUserEvent *ev = (PcUserEvent *)arg;
    XrtcPeerConnection *pc = ev->pc;
    switch (ev->kind) {
    case PC_EV_STATE:
        if (ev->u.state.fn != NULL)
            ev->u.state.fn(ev->u.state.state, ev->u.state.user);
        break;
    case PC_EV_CANDIDATE:
        if (ev->u.candidate.fn != NULL)
            ev->u.candidate.fn(&ev->u.candidate.candidate,
                               ev->u.candidate.user);
        break;
    case PC_EV_TRACK: {
        // 后续协商可能已替换 remote track；过期事件不能给新轨安装旧会话
        // 的回调。事件自身持有引用，比较和回调期间不会发生悬空。
        XrtcMediaTrack *current =
            xrtc_transceiver_remote_track_ref(ev->u.track.tx);
        if (ev->u.track.fn != NULL && current != NULL &&
            current == ev->u.track.remote_track) {
            ev->u.track.fn(ev->u.track.tx, ev->u.track.user);
        }
        xrtc_track_unref(current);
        xrtc_track_unref(ev->u.track.remote_track);
        ev->u.track.remote_track = NULL;
        xrtc_transceiver_unref(ev->u.track.tx);
        break;
    }
    case PC_EV_KEYFRAME:
        if (ev->u.keyframe.fn != NULL)
            ev->u.keyframe.fn(ev->u.keyframe.kind, ev->u.keyframe.media_ssrc,
                              ev->u.keyframe.user);
        break;
    case PC_EV_TARGET_BITRATE:
        if (ev->u.target_bitrate.fn != NULL)
            ev->u.target_bitrate.fn(ev->u.target_bitrate.bps,
                                    ev->u.target_bitrate.user);
        break;
    case PC_EV_FRAME:
        xrtc_track_deliver_frame(ev->u.frame.track, &ev->u.frame.frame);
        xrtc_track_unref(ev->u.frame.track);
        break;
    case PC_EV_DC_OPEN:
        xrtc_dc_mark_open(ev->u.dc.dc);
        xrtc_dc_unref(ev->u.dc.dc);
        break;
    case PC_EV_DC_CLOSE:
        // 状态已在 manager close 路径同步迁移，这里仅补 on_close 通知。
        xrtc_dc_notify_closed(ev->u.dc.dc);
        xrtc_dc_unref(ev->u.dc.dc);
        break;
    case PC_EV_DC_MESSAGE:
        xrtc_dc_deliver_message(ev->u.dc.dc, ev->u.dc.bytes, ev->u.dc.len,
                                ev->u.dc.binary);
        xrtc_dc_unref(ev->u.dc.dc);
        break;
    case PC_EV_DC_REMOTE:
        // 远端 DCEP 开通道：先 mark_open，再触发 WebRTC ondatachannel 通知。
        xrtc_dc_mark_open(ev->u.dc.dc);
        if (ev->u.dc.fn != NULL)
            ev->u.dc.fn(ev->u.dc.dc, ev->u.dc.user);
        xrtc_dc_unref(ev->u.dc.dc);
        break;
    }
    xrtc_plat_mutex_lock(&pc->state_mu);
    pc_event_recycle(pc, ev);
    xrtc_plat_mutex_unlock(&pc->state_mu);
}

/// @brief 变更连接状态并经 user_queue 通知用户。
static void pc_set_connection_state(XrtcPeerConnection *pc,
                                    XrtcPeerConnectionState new_state) {
    XrtcOnConnectionStateFn cb = NULL;
    void *cb_user = NULL;
    PcUserEvent *ev = NULL;
    xrtc_plat_mutex_lock(&pc->state_mu);
    if (pc->state != new_state) {
        pc->state = new_state;
        cb = pc->on_state;
        cb_user = pc->on_state_user;
        if (cb != NULL) {
            ev = pc_event_alloc(pc, true);
            if (ev != NULL) {
                ev->kind = PC_EV_STATE;
                ev->u.state.fn = cb;
                ev->u.state.user = cb_user;
                ev->u.state.state = new_state;
            }
        }
    }
    xrtc_plat_mutex_unlock(&pc->state_mu);
    if (ev != NULL && !pc_post_event(pc, ev)) {
        xrtc_plat_mutex_lock(&pc->state_mu);
        pc_event_recycle(pc, ev);
        xrtc_plat_mutex_unlock(&pc->state_mu);
    }
}

/// @brief 将接收帧深拷贝后投递给用户回调。
static void pc_post_frame(XrtcPeerConnection *pc, XrtcMediaTrack *track,
                          const XrtcFrame *frame) {
    if (track == NULL || frame == NULL || frame->data == NULL ||
        frame->size == 0)
        return;
    xrtc_plat_mutex_lock(&pc->state_mu);
    PcUserEvent *ev = pc_event_alloc(pc, false);
    if (ev != NULL && frame->size > ev->u.frame.bytes_cap) {
        uint8_t *nb = (uint8_t *)realloc(ev->u.frame.bytes, frame->size);
        if (nb != NULL) {
            ev->u.frame.bytes = nb;
            ev->u.frame.bytes_cap = frame->size;
        }
    }
    if (ev == NULL || frame->size > ev->u.frame.bytes_cap) {
        // 池满或缓冲扩张失败：背压丢弃（不阻塞 I/O 线程）。
        if (ev != NULL)
            pc_event_recycle(pc, ev);
        xrtc_plat_mutex_unlock(&pc->state_mu);
        XRTC_LOGW("pc: user event pool exhausted, frame dropped");
        return;
    }
    ev->kind = PC_EV_FRAME;
    xrtc_track_ref(track);
    ev->u.frame.track = track;
    ev->u.frame.frame = *frame;
    memcpy(ev->u.frame.bytes, frame->data, frame->size);
    ev->u.frame.frame.data = ev->u.frame.bytes;
    xrtc_plat_mutex_unlock(&pc->state_mu);
    if (!pc_post_event(pc, ev)) {
        xrtc_track_unref(track);
        xrtc_plat_mutex_lock(&pc->state_mu);
        pc_event_recycle(pc, ev);
        xrtc_plat_mutex_unlock(&pc->state_mu);
    }
}

/// @brief DataChannel 用户事件投递（dc manager 注入的 post_event 回调）。
/// dc 引用随事件转移：dispatch 或丢弃时归还；MESSAGE 的消息数据在此深拷贝。
static void pc_dc_post_event(XrtcDcEventKind kind, XrtcDataChannel *dc,
                             const uint8_t *data, uint32_t len, bool binary,
                             void *ctx) {
    XrtcPeerConnection *pc = (XrtcPeerConnection *)ctx;
    PcUserEvent *ev = NULL;
    xrtc_plat_mutex_lock(&pc->state_mu);
    ev = pc_event_alloc(pc, kind != XRTC_DC_EV_MESSAGE);
    if (ev != NULL) {
        bool ok = true;
        switch (kind) {
        case XRTC_DC_EV_OPEN:
            ev->kind = PC_EV_DC_OPEN;
            break;
        case XRTC_DC_EV_CLOSE:
            ev->kind = PC_EV_DC_CLOSE;
            break;
        case XRTC_DC_EV_REMOTE:
            ev->kind = PC_EV_DC_REMOTE;
            ev->u.dc.fn = pc->on_data_channel;
            ev->u.dc.user = pc->on_data_channel_user;
            break;
        case XRTC_DC_EV_MESSAGE:
            ev->kind = PC_EV_DC_MESSAGE;
            if (len > 0 && data != NULL) {
                ev->u.dc.bytes = (uint8_t *)malloc(len);
                if (ev->u.dc.bytes == NULL) {
                    ok = false;
                    break;
                }
                memcpy(ev->u.dc.bytes, data, len);
                ev->u.dc.bytes_cap = len;
            } else {
                ev->u.dc.bytes = NULL;
                ev->u.dc.bytes_cap = 0;
            }
            ev->u.dc.len = len;
            ev->u.dc.binary = binary;
            break;
        }
        if (!ok) {
            pc_event_recycle(pc, ev);
            ev = NULL;
        } else {
            xrtc_dc_ref(dc); // 事件持有，dispatch/丢弃后归还
            ev->u.dc.dc = dc;
        }
    }
    xrtc_plat_mutex_unlock(&pc->state_mu);
    if (ev == NULL) {
        XRTC_LOGW("pc: user event pool exhausted, dc event %d dropped",
                  (int)kind);
        return;
    }
    if (!pc_post_event(pc, ev)) {
        xrtc_dc_unref(dc);
        xrtc_plat_mutex_lock(&pc->state_mu);
        pc_event_recycle(pc, ev);
        xrtc_plat_mutex_unlock(&pc->state_mu);
    }
}

// ============================================================================
// RTCP ops trampolines
// ============================================================================

static uint32_t pc_ops_sender_ssrc(void *ctx) {
    return xrtc_rtp_sender_ssrc((XrtcRtpSender *)ctx);
}
static uint32_t pc_ops_sender_handle_nack(void *ctx, const uint16_t *seqs,
                                          uint32_t count) {
    return xrtc_rtp_sender_handle_nack((XrtcRtpSender *)ctx, seqs, count);
}
static uint32_t pc_ops_sender_rtp_ts_now(void *ctx) {
    return xrtc_rtp_sender_rtp_timestamp_now((XrtcRtpSender *)ctx);
}
static uint32_t pc_ops_sender_packets_sent(void *ctx) {
    return xrtc_rtp_sender_packets_sent((XrtcRtpSender *)ctx);
}
static uint32_t pc_ops_sender_octets_sent(void *ctx) {
    return xrtc_rtp_sender_octets_sent((XrtcRtpSender *)ctx);
}

// 接收侧 ops 的 ctx 是长生命周期的 PcReceiverSlot*（而非可重建的
// XrtcRtpReceiver*）。所有回调都在 rtcp agent 锁外执行，这里锁 rx_mu 后
// 判空访问 slot->receiver，重建/移除期间不会出现悬垂指针。
static uint32_t pc_ops_receiver_ssrc(void *ctx) {
    PcReceiverSlot *slot = (PcReceiverSlot *)ctx;
    xrtc_plat_mutex_lock(&slot->pc->rx_mu);
    const uint32_t ssrc =
        slot->receiver != NULL ? xrtc_rtp_receiver_ssrc(slot->receiver) : 0;
    xrtc_plat_mutex_unlock(&slot->pc->rx_mu);
    return ssrc;
}
static void pc_ops_receiver_collect_rr(void *ctx, XrtcRtcpRrStats *out) {
    PcReceiverSlot *slot = (PcReceiverSlot *)ctx;
    XrtcRtpRrStats s;
    memset(&s, 0, sizeof(s));
    xrtc_plat_mutex_lock(&slot->pc->rx_mu);
    if (slot->receiver != NULL)
        xrtc_rtp_receiver_collect_rr_stats(slot->receiver, &s);
    xrtc_plat_mutex_unlock(&slot->pc->rx_mu);
    memset(out, 0, sizeof(*out));
    if (s.initialized) {
        out->fraction_lost = s.fraction_lost;
        out->cumulative_packets_lost = s.cumulative_packets_lost;
        out->extended_highest_sequence = s.extended_highest_sequence;
        out->jitter = s.jitter;
    }
}
static void pc_ops_receiver_scan_nacks(void *ctx) {
    PcReceiverSlot *slot = (PcReceiverSlot *)ctx;
    xrtc_plat_mutex_lock(&slot->pc->rx_mu);
    if (slot->receiver != NULL)
        xrtc_rtp_receiver_scan_and_request_nacks(slot->receiver);
    xrtc_plat_mutex_unlock(&slot->pc->rx_mu);
}
static void pc_ops_receiver_set_nack_rtt(void *ctx, uint32_t rtt_ms) {
    PcReceiverSlot *slot = (PcReceiverSlot *)ctx;
    xrtc_plat_mutex_lock(&slot->pc->rx_mu);
    if (slot->receiver != NULL)
        xrtc_rtp_receiver_set_nack_rtt_ms(slot->receiver, rtt_ms);
    xrtc_plat_mutex_unlock(&slot->pc->rx_mu);
}

// ============================================================================
// 收发器装配
// ============================================================================

// GCC 回调前置声明（定义在 ICE 回调区）。
static void pc_on_twcc_sent(uint16_t sequence, uint32_t bytes,
                            uint64_t send_time_us, uint16_t probe_id,
                            bool is_padding, void *user);
static uint32_t pc_probe_reserve(uint16_t probe_id, uint32_t min_bytes,
                                  uint32_t max_bytes, void *user);
static const XrtcSdpRemoteMediaInfo *
pc_find_remote_media_by_mid(XrtcPeerConnection *pc, const char *mid);

/// @brief 将远端协商结果（主 PT / RTX PT / 扩展 ID）应用到发送器。
/// answer 回显远端取值，发送链必须同步使用，否则对端按协商值解析时
/// 会丢弃媒体或扩展解析错误。两处调用：sender 创建时、remote_info
/// 更新时，覆盖 add_track 与 set_remote_description 的任意先后顺序。
/// @pre 调用方持有 state_mu。
static void pc_apply_remote_sender_params(XrtcPeerConnection *pc,
                                          XrtcRtpTransceiver *tx,
                                          XrtcRtpSender *sender) {
    const XrtcSdpRemoteMediaInfo *m = pc_find_remote_media_by_mid(pc, tx->mid);
    if (m == NULL)
        return;
    const bool is_video = tx->kind == XRTC_MEDIA_VIDEO;
    const uint8_t pt = m->payload_type != 0
                           ? m->payload_type
                           : (is_video ? XRTC_SDP_PT_H264 : XRTC_SDP_PT_OPUS);
    xrtc_rtp_sender_configure(sender, xrtc_rtp_sender_ssrc(sender), pt, 0);
    if (is_video && xrtc_rtp_sender_rtx_ssrc(sender) != 0) {
        xrtc_rtp_sender_configure_rtx(sender,
                                      xrtc_rtp_sender_rtx_ssrc(sender),
                                      m->rtx_payload_type);
    }
    xrtc_rtp_sender_configure_header_extensions(
        sender,
        m->abs_send_time_ext_id, m->twcc_ext_id,
        is_video ? m->abs_capture_time_ext_id : XRTC_SDP_EXT_ID_NONE);
}

/// @brief 为具备发送方向、但尚无发送引擎的收发器创建 RtpSender。
/// @pre 调用方持有 state_mu。
static void pc_create_rtp_sender(XrtcPeerConnection *pc,
                                 XrtcRtpTransceiver *tx) {
    if (tx == NULL || tx->sender != NULL)
        return;
    if (!xrtc_sdp_direction_sends(pc_to_sdp_direction(tx->direction)))
        return;
    if (pc->sender_count >= XRTC_SDP_MAX_MEDIA) {
        XRTC_LOGE("pc: too many senders");
        return;
    }
    const XrtcMediaKind kind = tx->kind;
    const bool is_video = kind == XRTC_MEDIA_VIDEO;
    XrtcRtpSender *sender = xrtc_rtp_sender_create(pc_to_jb_kind(kind));
    if (sender == NULL)
        return;
    const uint32_t ssrc = xrtc_random_u32();
    // PT 与扩展 id 常量见 sdp/sdp_negotiation.h（XRTC_SDP_PT_* /
    // XRTC_SDP_EXT_ID_*）。
    xrtc_rtp_sender_configure(sender, ssrc,
                              is_video ? XRTC_SDP_PT_H264 : XRTC_SDP_PT_OPUS,
                              0);
    // 音频 NACK 走原始包重传，不配置 RTX；视频才需要独立 RTX 流。
    if (is_video)
        xrtc_rtp_sender_configure_rtx(sender, xrtc_random_u32(),
                                      XRTC_SDP_PT_H264_RTX);
    xrtc_rtp_sender_configure_header_extensions(
        sender, XRTC_SDP_EXT_ID_ABS_SEND_TIME, XRTC_SDP_EXT_ID_TWCC,
        is_video ? XRTC_SDP_EXT_ID_ABS_CAPTURE_TIME : XRTC_SDP_EXT_ID_NONE);
    // RtpSender 不依赖 ICE：PC 在这里注入明文 RTP 出口。
    xrtc_rtp_sender_set_send(sender, pc_ice_send, pc);
    // 所有发送流共享会话级 transport-wide 序号空间。
    xrtc_rtp_sender_set_twcc_allocator(sender, &pc->twcc_alloc);
    xrtc_rtp_sender_set_on_twcc_sent(sender, pc_on_twcc_sent, pc);
    xrtc_rtp_sender_set_probe_reserve(sender, pc_probe_reserve, pc);
    // 远端协商参数（answerer 关键）同步到发送链。
    pc_apply_remote_sender_params(pc, tx, sender);

    pc->senders[pc->sender_count++] = sender;
    if (pc->rtcp != NULL) {
        const XrtcRtcpSenderOps ops = {
            sender,          pc_ops_sender_ssrc,       pc_ops_sender_handle_nack,
            pc_ops_sender_rtp_ts_now, pc_ops_sender_packets_sent,
            pc_ops_sender_octets_sent,
        };
        xrtc_rtcp_agent_add_sender(pc->rtcp, &ops);
    }
    xrtc_transceiver_set_sender(tx, sender);
    if (tx->local_track != NULL)
        xrtc_track_bind_sender(tx->local_track, sender);
}

/// @brief 按 MID 查找已配对的收发器。
/// @pre 调用方持有 state_mu。
static XrtcRtpTransceiver *pc_find_transceiver_by_mid(XrtcPeerConnection *pc,
                                                      const char *mid) {
    if (mid == NULL || mid[0] == '\0')
        return NULL;
    for (uint32_t i = 0; i < pc->transceiver_count; ++i) {
        if (strcmp(pc->transceivers[i]->mid, mid) == 0)
            return pc->transceivers[i];
    }
    return NULL;
}

/// @brief 按媒体序号（m-line 下标）查找收发器。
static XrtcRtpTransceiver *
pc_find_transceiver_by_index(XrtcPeerConnection *pc, uint32_t media_ordinal) {
    return media_ordinal < pc->transceiver_count
               ? pc->transceivers[media_ordinal]
               : NULL;
}

/// @brief 为远端 offer 的 m-line 复用或创建收发器：优先复用未分配 MID 的
/// 同类收发器；否则创建一个方向反转、MID 回显的新收发器。
static XrtcRtpTransceiver *
pc_adopt_or_create_transceiver(XrtcPeerConnection *pc,
                               const XrtcSdpRemoteMediaInfo *m,
                               uint32_t media_ordinal) {
    XrtcRtpTransceiver *tx = pc_find_transceiver_by_mid(pc, m->mid);
    if (tx != NULL)
        return tx;
    const XrtcMediaKind kind =
        m->kind == XRTC_SDP_MEDIA_VIDEO ? XRTC_MEDIA_VIDEO : XRTC_MEDIA_AUDIO;
    for (uint32_t i = 0; i < pc->transceiver_count; ++i) {
        tx = pc->transceivers[i];
        if (tx->mid[0] == '\0' && tx->kind == kind) {
            char fallback[12];
            snprintf(fallback, sizeof(fallback), "%u", media_ordinal);
            xrtc_transceiver_set_mid(
                tx, m->mid[0] != '\0' ? m->mid : fallback);
            return tx;
        }
    }
    if (pc->transceiver_count >= XRTC_SDP_MAX_MEDIA) {
        XRTC_LOGE("pc: too many transceivers");
        return NULL;
    }
    tx = xrtc_transceiver_create(
        kind,
        pc_reverse_direction(pc_from_sdp_direction(m->direction)));
    if (tx == NULL)
        return NULL;
    char fallback[12];
    snprintf(fallback, sizeof(fallback), "%u", media_ordinal);
    xrtc_transceiver_set_mid(tx, m->mid[0] != '\0' ? m->mid : fallback);
    pc->transceivers[pc->transceiver_count++] = tx; // 表持有一份引用
    return tx;
}

/// @brief 按 mid 查找远端媒体参数；mid 为空或未命中时按序号兜底。
static const XrtcSdpRemoteMediaInfo *
pc_find_remote_media_by_mid(XrtcPeerConnection *pc, const char *mid) {
    if (mid == NULL || mid[0] == '\0')
        return NULL;
    for (uint32_t i = 0; i < pc->remote_info.media_count; ++i) {
        const XrtcSdpRemoteMediaInfo *m = &pc->remote_info.media[i];
        if (!m->is_application && strcmp(m->mid, mid) == 0)
            return m;
    }
    // mid 是库内按序号分配的（"0","1",...），可作序号兜底。
    char *end = NULL;
    const unsigned long idx = strtoul(mid, &end, 10);
    if (end != mid && *end == '\0' && idx < pc->remote_info.media_count &&
        !pc->remote_info.media[idx].is_application) {
        return &pc->remote_info.media[idx];
    }
    return NULL;
}

// ============================================================================
// 接收路径
// ============================================================================

/// @brief 远端轨组帧完成（ICE I/O 线程，调用链已持 rx_mu）：深拷贝后
/// 投递到用户队列，禁止在接收锁内直接执行应用回调。
static void pc_on_receiver_frame(const XrtcFrame *frame, void *user) {
    PcReceiverSlot *slot = (PcReceiverSlot *)user;
    pc_post_frame(slot->pc, slot->track, frame);
}

/// @brief 接收端 NACK 请求：经 RtcpHandler 封装发送。
static void pc_on_receiver_nack(uint32_t media_ssrc, const uint16_t *seqs,
                                uint32_t count, void *user) {
    XrtcPeerConnection *pc = (XrtcPeerConnection *)user;
    if (pc->rtcp != NULL) {
        xrtc_rtcp_handler_send_nack(xrtc_rtcp_agent_handler(pc->rtcp),
                                    media_ssrc, seqs, count);
    }
}

/// @brief 入站包携带 transport-wide 序号：记录到反馈生成器。
static void pc_on_twcc_received(uint16_t sequence, uint64_t arrival_us,
                                uint32_t media_ssrc, void *user) {
    XrtcPeerConnection *pc = (XrtcPeerConnection *)user;
    if (pc->twcc_fb != NULL)
        xrtc_twcc_fb_add_packet(pc->twcc_fb, sequence, arrival_us, media_ssrc);
}

/// @brief 移除并销毁槽位当前 receiver（调用方须持 rx_mu）。
static void pc_slot_drop_receiver(XrtcPeerConnection *pc, PcReceiverSlot *slot) {
    if (slot->receiver == NULL)
        return;
    if (pc->rtcp != NULL)
        xrtc_rtcp_agent_remove_receiver(pc->rtcp, slot);
    xrtc_rtp_receiver_destroy(slot->receiver);
    slot->receiver = NULL;
}

/// @brief 按当前协商状态增量同步接收槽位：
///   - DTLS 连通且远端发送：保证槽位存在匹配 SSRC/PT 的 receiver；同 mid
///     同 SSRC 保留既有 receiver（不重注册 RTCP）；
///   - inactive/rejected/无远端轨：移除 receiver 并解除轨道持有；
///   - 槽位复用（新轨/新 SSRC）：销毁旧 receiver 后按新参数重建。
/// @details 先取 rx_mu 再取 state_mu（锁序固定，避免与帧投递路径死锁）。
static void pc_sync_rtp_receivers(XrtcPeerConnection *pc) {
    xrtc_plat_mutex_lock(&pc->rx_mu);
    xrtc_plat_mutex_lock(&pc->state_mu);
    const bool connected = pc->dtls_connected;
    for (uint32_t i = 0; i < XRTC_SDP_MAX_MEDIA; ++i) {
        PcReceiverSlot *slot = &pc->receiver_slots[i];
        slot->pc = pc;
        slot->tx = i < pc->transceiver_count ? pc->transceivers[i] : NULL;
    }
    for (uint32_t i = 0; i < pc->transceiver_count; ++i) {
        XrtcRtpTransceiver *tx = pc->transceivers[i];
        PcReceiverSlot *slot = &pc->receiver_slots[i];
        const XrtcSdpRemoteMediaInfo *m =
            connected ? pc_find_remote_media_by_mid(pc, tx->mid) : NULL;
        const bool active = connected && tx->remote_track != NULL &&
                            m != NULL && !m->rejected &&
                            xrtc_sdp_direction_sends(m->direction);
        XrtcMediaTrack *track = active ? tx->remote_track : NULL;
        // 轨道变化：更新槽位持有引用；旧轨清空帧回调防止残留事件误投。
        if (slot->track != track) {
            if (slot->track != NULL) {
                xrtc_track_on_frame(slot->track, NULL, NULL);
                xrtc_track_unref(slot->track);
            }
            slot->track = track;
            if (slot->track != NULL)
                xrtc_track_ref(slot->track);
        }
        if (!active) {
            if (slot->receiver != NULL) {
                XRTC_LOGI("pc: stop receiver mid=%s",
                          tx->mid[0] != '\0' ? tx->mid : "-");
            }
            pc_slot_drop_receiver(pc, slot);
            slot->ssrc = 0;
            slot->payload_type = 0;
            slot->rtx_ssrc = 0;
            slot->rtx_payload_type = 0;
            slot->nack_enabled = false;
            slot->twcc_ext_id = 0;
            slot->abs_send_time_ext_id = 0;
            continue;
        }
        const XrtcMediaKind kind = tx->kind;
        const bool is_video = kind == XRTC_MEDIA_VIDEO;
        const uint32_t ssrc = m->ssrc;
        const uint8_t pt = m->payload_type != 0
                               ? m->payload_type
                               : (is_video ? XRTC_SDP_PT_H264 : XRTC_SDP_PT_OPUS);
        const uint32_t rtx_ssrc = is_video ? m->rtx_ssrc : 0;
        const uint8_t rtx_pt = is_video ? m->rtx_payload_type : 0;
        const uint8_t twcc_ext_id =
            m->twcc_ext_id != 0 ? m->twcc_ext_id : XRTC_SDP_EXT_ID_TWCC;
        const uint8_t abs_send_time_ext_id =
            m->abs_send_time_ext_id != 0 ? m->abs_send_time_ext_id
                                         : XRTC_SDP_EXT_ID_ABS_SEND_TIME;
        if (slot->receiver != NULL && slot->ssrc == ssrc &&
            slot->payload_type == pt && slot->rtx_ssrc == rtx_ssrc &&
            slot->rtx_payload_type == rtx_pt &&
            slot->nack_enabled == m->nack_enabled &&
            slot->twcc_ext_id == twcc_ext_id &&
            slot->abs_send_time_ext_id == abs_send_time_ext_id) {
            continue; // 协商参数完全一致的既有 receiver 保持运行。
        }
        pc_slot_drop_receiver(pc, slot);
        slot->ssrc = ssrc;
        slot->payload_type = pt;
        slot->rtx_ssrc = rtx_ssrc;
        slot->rtx_payload_type = rtx_pt;
        slot->nack_enabled = m->nack_enabled;
        slot->twcc_ext_id = twcc_ext_id;
        slot->abs_send_time_ext_id = abs_send_time_ext_id;
        const uint32_t clock = is_video ? 90000u : 48000u;
        XrtcRtpReceiver *r =
            xrtc_rtp_receiver_create(pc_to_jb_kind(kind), ssrc, pt, clock);
        if (r == NULL)
            continue;
        XRTC_LOGI("pc: create %s receiver pt=%u ssrc=%u mid=%s",
                  is_video ? "video" : "audio", (unsigned)pt, ssrc, tx->mid);
        if (is_video)
            xrtc_rtp_receiver_configure_rtx(r, rtx_ssrc, rtx_pt);
        xrtc_rtp_receiver_set_nack_enabled(r, m->nack_enabled);
        xrtc_rtp_receiver_set_on_frame(r, pc_on_receiver_frame, slot);
        xrtc_rtp_receiver_set_nack_handler(r, pc_on_receiver_nack, pc);
        xrtc_rtp_receiver_set_twcc_ext_id(r, twcc_ext_id);
        xrtc_rtp_receiver_set_abs_send_time_ext_id(r, abs_send_time_ext_id);
        xrtc_rtp_receiver_set_on_twcc_received(r, pc_on_twcc_received, pc);
        if (pc->rtcp != NULL) {
            const XrtcRtcpReceiverOps ops = {
                slot, pc_ops_receiver_ssrc, pc_ops_receiver_collect_rr,
                pc_ops_receiver_scan_nacks, pc_ops_receiver_set_nack_rtt,
            };
            if (!xrtc_rtcp_agent_add_receiver(pc->rtcp, &ops)) {
                XRTC_LOGW("pc: rtcp receiver registry full, mid=%s", tx->mid);
            }
        }
        slot->receiver = r;
    }
    xrtc_plat_mutex_unlock(&pc->state_mu);
    xrtc_plat_mutex_unlock(&pc->rx_mu);
}

/// @brief 将入站明文 RTP 路由至对应的 RtpReceiver。
static bool pc_handle_incoming_rtp(XrtcPeerConnection *pc, const uint8_t *data,
                                   uint32_t len) {
    if (data == NULL || len < 12)
        return false;
    bool any = false;
    bool handled = false;
    // rx_mu 串行化接收器生命周期：handle_decrypted 内部触发帧回调
    // （pc_post_frame 取 state_mu，锁序 rx_mu→state_mu 一致）。
    xrtc_plat_mutex_lock(&pc->rx_mu);
    for (uint32_t i = 0; i < XRTC_SDP_MAX_MEDIA; ++i) {
        XrtcRtpReceiver *r = pc->receiver_slots[i].receiver;
        if (r == NULL)
            continue;
        any = true;
        if (xrtc_rtp_receiver_handle_decrypted(r, data, len)) {
            handled = true;
            break;
        }
    }
    xrtc_plat_mutex_unlock(&pc->rx_mu);
    if (!any)
        XRTC_LOGW("pc: discard RTP before receivers are initialized (%u bytes)",
                  len);
    return handled;
}

// ============================================================================
// ICE / DTLS 事件回调
// ============================================================================

/// @brief 处理 ICE 解复用和 SRTP 解密后的明文 RTP/RTCP。
static void pc_on_ice_data(const uint8_t *data, uint32_t len,
                           const XrtcSocketAddress *from, void *user) {
    (void)from;
    XrtcPeerConnection *pc = (XrtcPeerConnection *)user;
    if (data == NULL || len < 2)
        return;
    // ICE 边界已完成分流与解密：到达这里的只有明文 RTP/RTCP。
    if (xrtc_is_rtcp_payload_type(data[1])) {
        if (pc->rtcp != NULL) {
            xrtc_rtcp_handler_handle_decrypted(
                xrtc_rtcp_agent_handler(pc->rtcp), data, len);
        }
        return;
    }
    if (pc_handle_incoming_rtp(pc, data, len)) {
        const uint32_t packet_index = pc->inbound_rtp_packets_seen++;
        if (packet_index == 0)
            XRTC_LOGI("pc: received first media packet (%u bytes)", len);
    }
}

/// @brief ICE 连接状态变化。
static void pc_on_ice_state(XrtcIceAgentState s, void *user) {
    XrtcPeerConnection *pc = (XrtcPeerConnection *)user;
    if (s == XRTC_ICE_FAILED) {
        // 终态：连接彻底死亡，应用监听后重建整个 PeerConnection。
        pc_set_connection_state(pc, XRTC_PC_FAILED);
    } else if (s == XRTC_ICE_DISCONNECTED) {
        // 静默降级：仍继续发送 STUN 心跳，对端恢复可自愈。
        pc_set_connection_state(pc, XRTC_PC_DISCONNECTED);
    } else if (s == XRTC_ICE_READY) {
        // 仅当此前处于 DISCONNECTED 时才视为自愈恢复并切回 CONNECTED；
        // 首次 ICE Ready 仍由 DTLS Connected 负责切 CONNECTED。
        if (xrtc_pc_connection_state(pc) == XRTC_PC_DISCONNECTED)
            pc_set_connection_state(pc, XRTC_PC_CONNECTED);
    }
}

/// @brief 本端 gather 到新 ICE 候选。
static void pc_on_local_candidate(const XrtcIceCandidateInfo *c, void *user) {
    XrtcPeerConnection *pc = (XrtcPeerConnection *)user;
    PcUserEvent *ev = NULL;
    xrtc_plat_mutex_lock(&pc->state_mu);
    if (pc->local_candidate_count < XRTC_SDP_MAX_CANDIDATES)
        pc->local_candidates[pc->local_candidate_count++] = *c;
    if (pc->on_ice_candidate != NULL) {
        ev = pc_event_alloc(pc, true);
        if (ev != NULL) {
            ev->kind = PC_EV_CANDIDATE;
            ev->u.candidate.fn = pc->on_ice_candidate;
            ev->u.candidate.user = pc->on_ice_candidate_user;
            XrtcIceCandidate *api_c = &ev->u.candidate.candidate;
            memset(api_c, 0, sizeof(*api_c));
            strncpy(api_c->foundation, c->foundation,
                    sizeof(api_c->foundation) - 1);
            api_c->component = c->component;
            api_c->priority = c->priority;
            xrtc_addr_ip_to_string(&c->address, api_c->address,
                                   sizeof(api_c->address));
            api_c->port = xrtc_addr_port(&c->address);
            strncpy(api_c->type, xrtc_ice_candidate_type_name(c->type),
                    sizeof(api_c->type) - 1);
            strcpy(api_c->sdp_mid, "0");
            api_c->sdp_mline_index = 0;
        }
    }
    xrtc_plat_mutex_unlock(&pc->state_mu);
    if (ev != NULL && !pc_post_event(pc, ev)) {
        xrtc_plat_mutex_lock(&pc->state_mu);
        pc_event_recycle(pc, ev);
        xrtc_plat_mutex_unlock(&pc->state_mu);
    }
}

static void pc_probe_tick(XrtcPeerConnection *pc, uint64_t now_ms);

/// @brief 5 ms 周期 RTC 节拍回调：驱动 RTCP 报告、NACK 扫描、TWCC 反馈与探测。
static void pc_rtc_tick(void *user) {
    XrtcPeerConnection *pc = (XrtcPeerConnection *)user;
    xrtc_plat_mutex_lock(&pc->state_mu);
    const bool closed = pc->closed;
    xrtc_plat_mutex_unlock(&pc->state_mu);
    if (closed)
        return;
    const uint64_t now_ms = xrtc_plat_time_ms();
    if (pc->rtcp != NULL)
        xrtc_rtcp_agent_poll(pc->rtcp, now_ms);
    if (pc->twcc_fb != NULL)
        xrtc_twcc_fb_maybe_generate(pc->twcc_fb, now_ms);
    pc_probe_tick(pc, now_ms);
}

static void pc_start_rtc_tick(XrtcPeerConnection *pc) {
    if (pc->rtc_tick_timer != 0 || pc->rtc_queue == NULL || pc->rtcp == NULL)
        return;
    pc->rtc_tick_timer = xrtc_tq_add(pc->rtc_queue, PC_RTC_TICK_MS,
                                     PC_RTC_TICK_MS, pc_rtc_tick, pc);
}

/// @brief DTLS 传输状态变化。
static void pc_on_dtls_state(XrtcDtlsTransportState dtls_state, void *user) {
    XrtcPeerConnection *pc = (XrtcPeerConnection *)user;
    if (dtls_state == XRTC_DTLS_CONNECTED) {
        // 到达此回调时 ICE 内部已完成指纹校验 + SRTP 密钥导出。
        XRTC_LOGI("pc: DTLS connected; SRTP ready (ICE boundary)");
        xrtc_plat_mutex_lock(&pc->state_mu);
        pc->dtls_connected = true;
        xrtc_plat_mutex_unlock(&pc->state_mu);
        xrtc_plat_mutex_lock(&pc->gcc_mu);
        xrtc_gcc_reset_probe(&pc->gcc);
        xrtc_plat_mutex_unlock(&pc->gcc_mu);
        // 按当前协商结果增量建立接收器（重协商后新增的 m-line 也在此补齐）。
        pc_sync_rtp_receivers(pc);
        pc_start_rtc_tick(pc);
        // DataChannel：DTLS 连通后异步启动 SCTP association（投递到
        // rtc_queue，不在本回调所在的 ICE I/O 线程执行 usrsctp）。
        if (pc->dc_mgr != NULL)
            xrtc_dc_manager_start_async(pc->dc_mgr, pc_sctp_outbound, pc);
        pc_set_connection_state(pc, XRTC_PC_CONNECTED);
    } else if (dtls_state == XRTC_DTLS_FAILED) {
        xrtc_plat_mutex_lock(&pc->state_mu);
        pc->dtls_connected = false;
        xrtc_plat_mutex_unlock(&pc->state_mu);
        xrtc_plat_mutex_lock(&pc->gcc_mu);
        xrtc_gcc_reset_probe(&pc->gcc);
        xrtc_plat_mutex_unlock(&pc->gcc_mu);
        pc_set_connection_state(pc, XRTC_PC_FAILED);
    } else if (dtls_state == XRTC_DTLS_CLOSED) {
        xrtc_plat_mutex_lock(&pc->state_mu);
        pc->dtls_connected = false;
        xrtc_plat_mutex_unlock(&pc->state_mu);
        xrtc_plat_mutex_lock(&pc->gcc_mu);
        xrtc_gcc_reset_probe(&pc->gcc);
        xrtc_plat_mutex_unlock(&pc->gcc_mu);
        pc_set_connection_state(pc, XRTC_PC_DISCONNECTED);
    }
}

// GCC 发包记账入口（应用发送线程）与 TWCC 回执入口（ICE I/O 线程）。
static void pc_on_twcc_sent(uint16_t sequence, uint32_t bytes,
                            uint64_t send_time_us, uint16_t probe_id,
                            bool is_padding, void *user) {
    XrtcPeerConnection *pc = (XrtcPeerConnection *)user;
    xrtc_plat_mutex_lock(&pc->gcc_mu);
    xrtc_gcc_on_sent(&pc->gcc, sequence, bytes, send_time_us,
                      probe_id, is_padding);
    xrtc_plat_mutex_unlock(&pc->gcc_mu);
}

static uint32_t pc_probe_reserve(uint16_t probe_id, uint32_t min_bytes,
                                  uint32_t max_bytes, void *user) {
    XrtcPeerConnection *pc = (XrtcPeerConnection *)user;
    if (!xrtc_plat_mutex_trylock(&pc->gcc_mu))
        return 0;
    pc->probe_packet_reserved_bytes = xrtc_probe_controller_reserve(
        &pc->gcc.probe, probe_id, min_bytes, max_bytes, xrtc_plat_time_ms());
    xrtc_plat_mutex_unlock(&pc->gcc_mu);
    return pc->probe_packet_reserved_bytes;
}

// GCC 目标码率输出 → user_queue 投递。必须在释放 gcc_mu 之后调用
// （内部会取 state_mu；gcc_mu 内取 state_mu 会形成 state→track→gcc
// 循环等待死锁，已由专项测试复现）。
static void pc_post_target_bitrate(XrtcPeerConnection *pc, uint32_t bps) {
    PcUserEvent *ev = NULL;
    xrtc_plat_mutex_lock(&pc->state_mu);
    if (pc->on_target_bitrate != NULL) {
        ev = pc_event_alloc(pc, false);
        if (ev != NULL) {
            ev->kind = PC_EV_TARGET_BITRATE;
            ev->u.target_bitrate.fn = pc->on_target_bitrate;
            ev->u.target_bitrate.user = pc->on_target_bitrate_user;
            ev->u.target_bitrate.bps = bps;
        }
    }
    xrtc_plat_mutex_unlock(&pc->state_mu);
    if (ev != NULL && !pc_post_event(pc, ev)) {
        xrtc_plat_mutex_lock(&pc->state_mu);
        pc_event_recycle(pc, ev);
        xrtc_plat_mutex_unlock(&pc->state_mu);
    }
}

static void pc_on_twcc_raw(const uint8_t *data, uint32_t len, void *user) {
    XrtcPeerConnection *pc = (XrtcPeerConnection *)user;
    xrtc_plat_mutex_lock(&pc->gcc_event_mu);
    xrtc_plat_mutex_lock(&pc->gcc_mu);
    const uint32_t old_bps = xrtc_gcc_target_bps(&pc->gcc);
    xrtc_gcc_on_feedback(&pc->gcc, data, len, xrtc_plat_time_ms());
    const uint32_t new_bps = xrtc_gcc_target_bps(&pc->gcc);
    xrtc_plat_mutex_unlock(&pc->gcc_mu);
    if (new_bps != old_bps)
        pc_post_target_bitrate(pc, new_bps); // 锁外投递，断绝锁环
    xrtc_plat_mutex_unlock(&pc->gcc_event_mu);
}

static XrtcRtpSender *pc_probe_sender(XrtcPeerConnection *pc) {
    if (pc->closed || !pc->dtls_connected)
        return NULL;
    XrtcRtpSender *audio = NULL;
    for (uint32_t i = 0; i < pc->transceiver_count; ++i) {
        XrtcRtpTransceiver *tx = pc->transceivers[i];
        const XrtcSdpRemoteMediaInfo *m = pc_find_remote_media_by_mid(pc, tx->mid);
        if (tx->sender == NULL || tx->local_track == NULL || m == NULL ||
            m->twcc_ext_id == 0 || m->rtx_payload_type == 0 ||
            !xrtc_rtp_sender_rtx_enabled(tx->sender) ||
            !xrtc_sdp_direction_sends(pc_to_sdp_direction(tx->current_direction)) ||
            !xrtc_rtp_sender_probe_ready(tx->sender))
            continue;
        if (tx->kind == XRTC_MEDIA_VIDEO)
            return tx->sender;
        audio = tx->sender;
    }
    return audio;
}

static void pc_probe_tick(XrtcPeerConnection *pc, uint64_t now_ms) {
    const uint64_t tick_start_us = xrtc_plat_time_us();
    if (!xrtc_plat_mutex_trylock(&pc->state_mu))
        return;
    XrtcRtpSender *ready_sender = pc_probe_sender(pc);
    const bool ready = ready_sender != NULL;
    const uint32_t min_probe_bytes =
        ready_sender != NULL ? xrtc_rtp_sender_min_probe_bytes(ready_sender) : 25u;
    xrtc_plat_mutex_unlock(&pc->state_mu);
    if (!xrtc_plat_mutex_trylock(&pc->gcc_mu))
        return;
    const XrtcProbePlan plan = xrtc_gcc_probe_tick(&pc->gcc, ready, now_ms);
    xrtc_plat_mutex_unlock(&pc->gcc_mu);
    if (plan.probe_id == 0)
        return;
    bool ok = true;
    bool deferred = false;
    uint32_t tick_bytes = 0;
    pc->probe_packet_reserved_bytes = 0;
    for (uint32_t i = 0; i < XRTC_PROBE_MAX_TICK_PACKETS && tick_bytes < plan.bytes; ++i) {
        if (xrtc_plat_time_us() - tick_start_us >= 2000u ||
            !xrtc_plat_mutex_trylock(&pc->state_mu)) {
            deferred = true;
            break;
        }
        XrtcRtpSender *sender = pc_probe_sender(pc);
        pc->probe_packet_reserved_bytes = 0;
        uint32_t bytes = 0;
        ok = sender != NULL && xrtc_rtp_sender_try_send_probe_padding(
            sender, plan.probe_id, plan.bytes - tick_bytes, &bytes);
        xrtc_plat_mutex_unlock(&pc->state_mu);
        tick_bytes += bytes;
        if (!ok || bytes == 0) {
            deferred = ok;
            break;
        }
    }
    deferred = deferred || tick_bytes < plan.bytes;
    xrtc_plat_mutex_lock(&pc->gcc_event_mu);
    xrtc_plat_mutex_lock(&pc->gcc_mu);
    const uint32_t old_bps = xrtc_gcc_target_bps(&pc->gcc);
    if (!ok) {
        xrtc_probe_controller_release(&pc->gcc.probe, plan.probe_id,
                                       pc->probe_packet_reserved_bytes);
        xrtc_probe_controller_send_failed(&pc->gcc.probe, plan.probe_id,
                                          plan.finish_sending, xrtc_plat_time_ms());
    } else if (plan.finish_sending && xrtc_probe_controller_active(&pc->gcc.probe)) {
        const XrtcProbeCluster *cluster = &pc->gcc.probe.clusters[pc->gcc.probe.active_index];
        const uint64_t remaining =
            xrtc_probe_controller_remaining_budget(&pc->gcc.probe, plan.probe_id);
        if ((deferred && remaining >= min_probe_bytes) || cluster->reserved_bytes != 0u)
            xrtc_probe_controller_send_deferred(&pc->gcc.probe, plan.probe_id,
                                                xrtc_plat_time_ms());
        else
            xrtc_gcc_probe_finish(&pc->gcc, plan.probe_id, xrtc_plat_time_ms());
    }
    const uint32_t new_bps = xrtc_gcc_target_bps(&pc->gcc);
    xrtc_plat_mutex_unlock(&pc->gcc_mu);
    if (new_bps != old_bps)
        pc_post_target_bitrate(pc, new_bps);
    xrtc_plat_mutex_unlock(&pc->gcc_event_mu);
}

void xrtc_pc_get_probe_snapshot(XrtcPeerConnection *pc,
                                XrtcProbeSnapshot *snapshot) {
    xrtc_plat_mutex_lock(&pc->gcc_mu);
    *snapshot = pc->gcc.probe.snapshot;
    xrtc_plat_mutex_unlock(&pc->gcc_mu);
}

/// @brief 远端关键帧请求（PLI/FIR）：匹配本端发送流后经用户队列上抛。
static void pc_on_key_frame_requested(uint32_t media_ssrc, void *user) {
    XrtcPeerConnection *pc = (XrtcPeerConnection *)user;
    PcUserEvent *ev = NULL;
    xrtc_plat_mutex_lock(&pc->state_mu);
    XrtcMediaKind kind = XRTC_MEDIA_VIDEO;
    bool matched = false;
    for (uint32_t i = 0; i < pc->sender_count; ++i) {
        if (pc->senders[i] != NULL &&
            xrtc_rtp_sender_ssrc(pc->senders[i]) == media_ssrc) {
            kind = xrtc_rtp_sender_kind(pc->senders[i]) == XRTC_JB_AUDIO
                       ? XRTC_MEDIA_AUDIO
                       : XRTC_MEDIA_VIDEO;
            matched = true;
            break;
        }
    }
    if (!matched) {
        xrtc_plat_mutex_unlock(&pc->state_mu);
        XRTC_LOGW("pc: key frame request for unknown media_ssrc=%u",
                  media_ssrc);
        return;
    }
    if (pc->on_key_frame != NULL) {
        ev = pc_event_alloc(pc, true);
        if (ev != NULL) {
            ev->kind = PC_EV_KEYFRAME;
            ev->u.keyframe.fn = pc->on_key_frame;
            ev->u.keyframe.user = pc->on_key_frame_user;
            ev->u.keyframe.kind = kind;
            ev->u.keyframe.media_ssrc = media_ssrc;
        }
    }
    xrtc_plat_mutex_unlock(&pc->state_mu);
    if (ev != NULL && !pc_post_event(pc, ev)) {
        xrtc_plat_mutex_lock(&pc->state_mu);
        pc_event_recycle(pc, ev);
        xrtc_plat_mutex_unlock(&pc->state_mu);
    }
}

// ============================================================================
// 生命周期
// ============================================================================

XrtcPeerConnection *xrtc_pc_create(const XrtcConfiguration *config) {
    XrtcPeerConnection *pc = (XrtcPeerConnection *)calloc(1, sizeof(*pc));
    if (pc == NULL)
        return NULL;
    xrtc_plat_mutex_init(&pc->rx_mu);
    xrtc_plat_mutex_init(&pc->state_mu);
    xrtc_plat_mutex_init(&pc->gcc_mu);
    xrtc_plat_mutex_init(&pc->gcc_event_mu);
    xrtc_gcc_init(&pc->gcc, NULL); // 默认 30k/300k/10M
    {
        const char *loss = getenv("XRTC_FAKE_LOSS_PERCENT");
        if (loss != NULL) {
            pc->fake_loss_percent = (uint32_t)atoi(loss);
            if (pc->fake_loss_percent > 100)
                pc->fake_loss_percent = 100;
            if (pc->fake_loss_percent > 0)
                XRTC_LOGW("pc: FAKE LOSS enabled %u%% (diagnostic only)",
                          pc->fake_loss_percent);
        }
    }
    // 目标码率不在控制器回调里直接投递，而是各入口比较 old/new 后
    // 锁外投递（见 pc_on_twcc_raw / xrtc_pc_set_send_bitrate_limits）。
    pc->state = XRTC_PC_NEW;
    pc->remote_setup = XRTC_SDP_SETUP_ACTPASS;

    pc->rtc_queue = xrtc_tq_create();
    pc->user_queue = xrtc_work_queue_create();
    pc->tref = xrtc_task_ref_create(pc, NULL);
    pc->ice = xrtc_ice_create();
    pc->rtcp = xrtc_rtcp_agent_create();
    pc->twcc_fb = xrtc_twcc_fb_create();
    pc->dc_mgr = xrtc_dc_manager_create(pc->rtc_queue, pc_dc_post_event, pc);
    xrtc_twcc_seq_alloc_init(&pc->twcc_alloc);
    if (pc->rtc_queue == NULL || pc->user_queue == NULL || pc->tref == NULL ||
        pc->ice == NULL || pc->rtcp == NULL || pc->twcc_fb == NULL ||
        pc->dc_mgr == NULL) {
        XRTC_LOGE("pc: subsystem create failed");
        xrtc_pc_destroy(pc);
        return NULL;
    }

    // ICE 装配：rtc_queue 注入给 DTLS 重传，STUN 服务器由 ICE 模块解析。
    if (!xrtc_ice_init(pc->ice, pc->rtc_queue)) {
        XRTC_LOGE("pc: ice init failed");
        xrtc_pc_destroy(pc);
        return NULL;
    }
    if (config != NULL) {
        for (uint32_t i = 0; i < config->ice_server_count &&
                            i < XRTC_MAX_ICE_SERVERS;
             ++i) {
            xrtc_ice_add_stun_server_url(pc->ice, config->ice_servers[i].url);
        }
    }
    xrtc_ice_set_on_local_candidate(pc->ice, pc_on_local_candidate, pc);
    xrtc_ice_set_on_data(pc->ice, pc_on_ice_data, pc);
    xrtc_ice_set_on_state(pc->ice, pc_on_ice_state, pc);
    xrtc_ice_set_on_dtls_state(pc->ice, pc_on_dtls_state, pc);
    // DataChannel：DTLS 解出的 SCTP 应用数据喂给 dc manager。
    xrtc_ice_set_on_sctp_data(pc->ice, pc_on_sctp_data, pc);

    // RTCP 装配：发送通道 + 关键帧请求上抛。
    xrtc_rtcp_agent_set_send(pc->rtcp, pc_ice_send, pc);
    xrtc_rtcp_agent_set_on_key_frame(pc->rtcp, pc_on_key_frame_requested, pc);

    // 接收端 TWCC 反馈生成器。
    xrtc_twcc_fb_set_sender_ssrc(
        pc->twcc_fb,
        xrtc_rtcp_handler_local_ssrc(xrtc_rtcp_agent_handler(pc->rtcp)));
    xrtc_twcc_fb_set_send(pc->twcc_fb, pc_ice_send, pc);
    // 发送端 GCC：TWCC 回执喂给控制器。
    xrtc_rtcp_handler_set_on_twcc_raw(
        xrtc_rtcp_agent_handler(pc->rtcp), pc_on_twcc_raw, pc);

    // 启动 ICE IO 线程并开始候选收集；仅收集，不启动 DTLS。
    if (!xrtc_ice_start(pc->ice)) {
        XRTC_LOGE("pc: ice start failed");
        xrtc_pc_destroy(pc);
        return NULL;
    }
    // 初始化后进入 Connecting 状态，等待 ICE 连通。
    pc_set_connection_state(pc, XRTC_PC_CONNECTING);
    return pc;
}

void xrtc_pc_close(XrtcPeerConnection *pc) {
    if (pc == NULL)
        return;
    xrtc_plat_mutex_lock(&pc->state_mu);
    if (pc->closed) {
        xrtc_plat_mutex_unlock(&pc->state_mu);
        return;
    }
    pc->closed = true;
    xrtc_plat_mutex_unlock(&pc->state_mu);

    if (pc->rtc_queue != NULL && pc->rtc_tick_timer != 0) {
        xrtc_tq_cancel(pc->rtc_queue, pc->rtc_tick_timer);
        pc->rtc_tick_timer = 0;
    }
    // 解绑本地轨的发送引擎：此后外部持有的 track/transceiver 不再回指 PC
    // 内部对象，write_frame 安全返回 false。
    xrtc_plat_mutex_lock(&pc->state_mu);
    for (uint32_t i = 0; i < pc->transceiver_count; ++i) {
        XrtcRtpTransceiver *tx = pc->transceivers[i];
        xrtc_transceiver_set_sender(tx, NULL);
        if (tx->local_track != NULL)
            xrtc_track_bind_sender(tx->local_track, NULL);
    }
    xrtc_plat_mutex_unlock(&pc->state_mu);
    // DataChannel 先于 ICE 关闭：通道收口 + SCTP 回调排空在
    // ICE I/O 线程停掉之前完成，保证出站回调仍可达 ICE。
    if (pc->dc_mgr != NULL)
        xrtc_dc_manager_close(pc->dc_mgr);
    // 先停 ICE IO 线程：join 返回后不会再有入站回调。
    if (pc->ice != NULL)
        xrtc_ice_close(pc->ice);
    if (pc->rtc_queue != NULL)
        xrtc_tq_shutdown(pc->rtc_queue);
    xrtc_plat_mutex_lock(&pc->gcc_mu);
    xrtc_gcc_reset_probe(&pc->gcc);
    xrtc_plat_mutex_unlock(&pc->gcc_mu);

    pc_set_connection_state(pc, XRTC_PC_CLOSED);

    // 排空用户队列（含已排队的 CLOSED 回调），此后不再接受任务。
    if (pc->user_queue != NULL)
        xrtc_work_queue_shutdown(pc->user_queue);
    // 队列已排空，此后投递无消费者；置存活标记为 false 防悬垂。
    if (pc->tref != NULL)
        xrtc_task_ref_kill(pc->tref);
}

void xrtc_pc_destroy(XrtcPeerConnection *pc) {
    if (pc == NULL)
        return;
    xrtc_pc_close(pc);
    for (uint32_t i = 0; i < pc->sender_count; ++i)
        xrtc_rtp_sender_destroy(pc->senders[i]);
    // 接收器先于 RTCP agent 注销再销毁；槽位持有的轨道引用一并归还。
    xrtc_plat_mutex_lock(&pc->rx_mu);
    for (uint32_t i = 0; i < XRTC_SDP_MAX_MEDIA; ++i) {
        PcReceiverSlot *slot = &pc->receiver_slots[i];
        pc_slot_drop_receiver(pc, slot);
        if (slot->track != NULL) {
            xrtc_track_on_frame(slot->track, NULL, NULL);
            xrtc_track_unref(slot->track);
            slot->track = NULL;
        }
    }
    xrtc_plat_mutex_unlock(&pc->rx_mu);
    for (uint32_t i = 0; i < pc->transceiver_count; ++i)
        xrtc_transceiver_unref(pc->transceivers[i]);
    if (pc->twcc_fb != NULL)
        xrtc_twcc_fb_destroy(pc->twcc_fb);
    xrtc_twcc_seq_alloc_deinit(&pc->twcc_alloc);
    if (pc->rtcp != NULL)
        xrtc_rtcp_agent_destroy(pc->rtcp);
    if (pc->dc_mgr != NULL)
        xrtc_dc_manager_destroy(pc->dc_mgr);
    if (pc->ice != NULL)
        xrtc_ice_destroy(pc->ice);
    if (pc->rtc_queue != NULL)
        xrtc_tq_destroy(pc->rtc_queue);
    if (pc->user_queue != NULL)
        xrtc_work_queue_destroy(pc->user_queue);
    if (pc->tref != NULL)
        xrtc_task_ref_release(pc->tref);
    pc_events_destroy_all(pc);
    free(pc->local_description_sdp);
    xrtc_plat_mutex_deinit(&pc->gcc_event_mu);
    xrtc_plat_mutex_deinit(&pc->gcc_mu);
    xrtc_plat_mutex_deinit(&pc->state_mu);
    xrtc_plat_mutex_deinit(&pc->rx_mu);
    free(pc);
}

// ============================================================================
// SDP 协商与 ICE 候选
// ============================================================================

bool xrtc_pc_create_offer(XrtcPeerConnection *pc, char *out_sdp,
                          uint32_t out_cap) {
    if (pc == NULL || out_sdp == NULL || pc->ice == NULL)
        return false;

    // 生成 offer 时，ICE 代理必须进入控制状态，才能发送数据。
    xrtc_ice_set_controlling(pc->ice, true);

    XrtcSdpBuildOptions opt;
    memset(&opt, 0, sizeof(opt));
    strncpy(opt.ice_ufrag, xrtc_ice_local_ufrag(pc->ice),
            sizeof(opt.ice_ufrag) - 1);
    strncpy(opt.ice_pwd, xrtc_ice_local_pwd(pc->ice), sizeof(opt.ice_pwd) - 1);
    // ICE 侧要求输出缓冲 >= FINGERPRINT_BUF_LEN（256）；实际指纹 95 字符，
    // 经临时缓冲拷入协商结构（128 容量）。
    char fingerprint[256];
    if (!xrtc_ice_local_dtls_fingerprint(pc->ice, fingerprint,
                                         sizeof(fingerprint)))
        return false;
    strncpy(opt.fingerprint_value, fingerprint,
            sizeof(opt.fingerprint_value) - 1);
    strcpy(opt.cname, "xrtc");
    // 有本地通道或远端已声明 application 时，offer 附带 m=application。
    opt.include_data_channel =
        pc->dc_mgr != NULL && xrtc_dc_manager_want(pc->dc_mgr);

    xrtc_plat_mutex_lock(&pc->state_mu);
    for (uint32_t i = 0; i < pc->transceiver_count; ++i) {
        XrtcRtpTransceiver *tx = pc->transceivers[i];
        pc_create_rtp_sender(pc, tx);
        // mid 在首次生成 offer 时按 m-line 序号分配。
        if (tx->mid[0] == '\0') {
            char fallback[12];
            snprintf(fallback, sizeof(fallback), "%u", i);
            xrtc_transceiver_set_mid(tx, fallback);
        }
        // msid 身份：stream_id 为 add_track 传入值，track_id 为本地轨 id。
        XrtcSdpMediaLineOptions *line = &opt.media_lines[opt.media_line_count];
        memset(line, 0, sizeof(*line));
        line->kind = tx->kind == XRTC_MEDIA_VIDEO ? XRTC_SDP_MEDIA_VIDEO
                                                  : XRTC_SDP_MEDIA_AUDIO;
        line->direction = pc_to_sdp_direction(tx->direction);
        strncpy(line->mid, tx->mid, sizeof(line->mid) - 1);
        if (tx->sender != NULL) {
            line->ssrc = xrtc_rtp_sender_ssrc(tx->sender);
            line->rtx_ssrc = xrtc_rtp_sender_rtx_ssrc(tx->sender);
        }
        strncpy(line->stream_id, tx->stream_id, sizeof(line->stream_id) - 1);
        if (tx->local_track != NULL)
            strncpy(line->track_id, tx->local_track->track_id,
                    sizeof(line->track_id) - 1);
        ++opt.media_line_count;
    }
    memcpy(opt.local_candidates, pc->local_candidates,
           pc->local_candidate_count * sizeof(opt.local_candidates[0]));
    opt.local_candidate_count = pc->local_candidate_count;
    xrtc_plat_mutex_unlock(&pc->state_mu);

    return xrtc_sdp_build_offer(&opt, out_sdp, out_cap);
}

/// @brief 由 transceiver 组装 answer 媒体行的本地侧输入：无本地轨时不具备
/// 发送能力，意愿方向降级（sendonly→inactive, sendrecv→recvonly），避免
/// answer 承诺发送。
static void pc_make_answer_line_input(const XrtcRtpTransceiver *tx,
                                      XrtcSdpAnswerLineInput *in) {
    memset(in, 0, sizeof(*in));
    if (tx == NULL)
        return;
    XrtcSdpDirection dir = pc_to_sdp_direction(tx->direction);
    if (tx->local_track == NULL) {
        if (dir == XRTC_SDP_DIR_SENDONLY) {
            dir = XRTC_SDP_DIR_INACTIVE;
        } else if (dir == XRTC_SDP_DIR_SENDRECV) {
            dir = XRTC_SDP_DIR_RECVONLY;
        }
    }
    in->local_direction = dir;
    strncpy(in->stream_id, tx->stream_id, sizeof(in->stream_id) - 1);
    if (tx->local_track != NULL)
        strncpy(in->track_id, tx->local_track->track_id,
                sizeof(in->track_id) - 1);
    if (tx->sender != NULL) {
        in->ssrc = xrtc_rtp_sender_ssrc(tx->sender);
        in->rtx_ssrc = xrtc_rtp_sender_rtx_ssrc(tx->sender);
    }
}

bool xrtc_pc_create_answer(XrtcPeerConnection *pc, char *out_sdp,
                           uint32_t out_cap) {
    if (pc == NULL || out_sdp == NULL || pc->ice == NULL)
        return false;
    // 必须已 set_remote_description(offer)。
    if (pc->remote_info.media_count == 0) {
        XRTC_LOGE("pc: cannot create answer before remote offer");
        return false;
    }

    XrtcSdpBuildOptions opt;
    memset(&opt, 0, sizeof(opt));
    strncpy(opt.ice_ufrag, xrtc_ice_local_ufrag(pc->ice),
            sizeof(opt.ice_ufrag) - 1);
    strncpy(opt.ice_pwd, xrtc_ice_local_pwd(pc->ice), sizeof(opt.ice_pwd) - 1);
    char fingerprint[256];
    if (!xrtc_ice_local_dtls_fingerprint(pc->ice, fingerprint,
                                         sizeof(fingerprint)))
        return false;
    strncpy(opt.fingerprint_value, fingerprint,
            sizeof(opt.fingerprint_value) - 1);
    strcpy(opt.cname, "xrtc");
    // 本地通道意愿同样计入 answer 的协商输入。
    opt.include_data_channel =
        pc->dc_mgr != NULL && xrtc_dc_manager_want(pc->dc_mgr);

    // answer 的 m-line 与 offer 一一对应：按 mid 把 transceiver 对到远端
    // m-line，逐条预计算 answer 行参数，生成成功后回写 current_direction。
    struct {
        XrtcRtpTransceiver *tx;
        XrtcTransceiverDirection dir;
    } answered[XRTC_SDP_MAX_MEDIA];
    uint32_t answered_count = 0;

    xrtc_plat_mutex_lock(&pc->state_mu);
    memcpy(opt.local_candidates, pc->local_candidates,
           pc->local_candidate_count * sizeof(opt.local_candidates[0]));
    opt.local_candidate_count = pc->local_candidate_count;
    for (uint32_t i = 0; i < pc->remote_info.media_count; ++i) {
        const XrtcSdpRemoteMediaInfo *m = &pc->remote_info.media[i];
        XrtcSdpMediaLineOptions *line = &opt.media_lines[opt.media_line_count];
        memset(line, 0, sizeof(*line));
        if (m->is_application) {
            // 数据通道行只需回显 mid 占位对齐。
            strncpy(line->mid, m->mid, sizeof(line->mid) - 1);
            ++opt.media_line_count;
            continue;
        }
        XrtcRtpTransceiver *tx = pc_find_transceiver_by_mid(pc, m->mid);
        if (tx != NULL)
            pc_create_rtp_sender(pc, tx);
        XrtcSdpAnswerLineInput input;
        pc_make_answer_line_input(tx, &input);
        const XrtcSdpDirection answer_dir =
            xrtc_sdp_make_answer_media_line(m, &input, line);
        ++opt.media_line_count;
        if (tx != NULL && answered_count < XRTC_SDP_MAX_MEDIA) {
            answered[answered_count].tx = tx;
            answered[answered_count].dir = pc_from_sdp_direction(answer_dir);
            ++answered_count;
        }
    }
    const bool ok = xrtc_sdp_build_answer(&opt, &pc->remote_info, out_sdp,
                                          out_cap);
    if (ok) {
        // 生成成功：把协商出的方向回写为各 transceiver 的当前生效方向。
        for (uint32_t i = 0; i < answered_count; ++i) {
            xrtc_transceiver_set_current_direction(answered[i].tx,
                                                   answered[i].dir);
        }
    }
    xrtc_plat_mutex_unlock(&pc->state_mu);
    return ok;
}

bool xrtc_pc_set_local_description(XrtcPeerConnection *pc, XrtcSdpType type,
                                   const char *sdp) {
    if (pc == NULL || sdp == NULL || sdp[0] == '\0')
        return false;
    const bool is_offerer = type == XRTC_SDP_OFFER;
    char *copy = (char *)malloc(strlen(sdp) + 1);
    if (copy == NULL)
        return false;
    strcpy(copy, sdp);
    bool remote_ice_lite;
    xrtc_plat_mutex_lock(&pc->state_mu);
    remote_ice_lite = pc->remote_ice_lite;
    pc->has_local_description = true;
    pc->local_description_type = type;
    free(pc->local_description_sdp);
    pc->local_description_sdp = copy;
    xrtc_plat_mutex_unlock(&pc->state_mu);
    // 远端 ICE-lite 永远是 controlled，且不会发 USE-CANDIDATE。answer 不能
    // 把本端打回 controlled，否则提名超时（约 12s）会拆掉连接。
    if (pc->ice != NULL)
        xrtc_ice_set_controlling(pc->ice, remote_ice_lite || is_offerer);
    return true;
}

bool xrtc_pc_set_remote_description(XrtcPeerConnection *pc, XrtcSdpType type,
                                    const char *sdp) {
    if (pc == NULL || sdp == NULL || sdp[0] == '\0')
        return false;
    XrtcSdpDescription parsed;
    if (!xrtc_sdp_parse(&parsed, sdp)) {
        XRTC_LOGE("pc: remote sdp parse failed");
        return false;
    }
    XrtcSdpRemoteInfo info;
    if (!xrtc_sdp_extract_remote_info(&parsed, &info)) {
        XRTC_LOGE("pc: remote sdp extract failed");
        return false;
    }
    if (pc->ice != NULL) {
        if (info.ice_lite) {
            XRTC_LOGI("pc: remote is ice-lite; local ICE role stays controlling");
            xrtc_ice_set_controlling(pc->ice, true);
        } else if (type == XRTC_SDP_OFFER) {
            xrtc_ice_set_controlling(pc->ice, false);
        }
    }

    XrtcRtpTransceiver *track_events[XRTC_SDP_MAX_MEDIA];
    XrtcMediaTrack *track_event_tracks[XRTC_SDP_MAX_MEDIA];
    uint32_t track_event_count = 0;
    XrtcOnTrackFn on_track_cb = NULL;
    void *on_track_user = NULL;
    {
        xrtc_plat_mutex_lock(&pc->state_mu);
        // 覆盖 remote_info 前记录各既有收发器的旧 SSRC：同一 mid 槽位复用
        // （SSRC 变化）时需要重新创建远端轨并重发 ontrack。
        uint32_t old_ssrc[XRTC_SDP_MAX_MEDIA];
        memset(old_ssrc, 0, sizeof(old_ssrc));
        for (uint32_t i = 0; i < pc->transceiver_count; ++i) {
            const XrtcSdpRemoteMediaInfo *om =
                pc_find_remote_media_by_mid(pc, pc->transceivers[i]->mid);
            if (om != NULL)
                old_ssrc[i] = om->ssrc;
        }
        pc->remote_setup = info.setup;
        pc->remote_ice_lite = info.ice_lite;
        pc->remote_info = info;
        // 已存在的发送器同步协商参数（add_track 先于远端 offer 的场景）。
        for (uint32_t i = 0; i < pc->transceiver_count; ++i) {
            XrtcRtpTransceiver *tx = pc->transceivers[i];
            if (tx->sender != NULL)
                pc_apply_remote_sender_params(pc, tx, tx->sender);
        }

        // 按远端 m-line 配对/创建 transceiver 并回写协商结果。
        // 支持服务端主动重协商：同一 mid 的 m-line 复用既有 transceiver，
        // 方向/inactive/SSRC 变化会更新收发器并重建远端轨。
        uint32_t media_ordinal = 0; // 媒体 m-line 序号（不含 application 段）
        for (uint32_t i = 0; i < info.media_count; ++i) {
            const XrtcSdpRemoteMediaInfo *m = &info.media[i];
            if (m->is_application) {
                // DataChannel：application 段触发 SCTP 启动意愿。
                if (!m->rejected && pc->dc_mgr != NULL)
                    xrtc_dc_manager_set_want(pc->dc_mgr);
                continue;
            }
            if (m->rejected) {
                // 被拒 m-line 无论 offer/answer 都停止接收并清理远端轨。
                XrtcRtpTransceiver *tx =
                    pc_find_transceiver_by_mid(pc, m->mid);
                if (tx == NULL)
                    tx = pc_find_transceiver_by_index(pc, media_ordinal);
                if (tx != NULL) {
                    xrtc_transceiver_set_current_direction(
                        tx, XRTC_DIRECTION_INACTIVE);
                    if (tx->remote_track != NULL) {
                        xrtc_track_on_frame(tx->remote_track, NULL, NULL);
                        xrtc_transceiver_set_remote_track(tx, NULL);
                    }
                }
                ++media_ordinal;
                continue;
            }
            XrtcRtpTransceiver *tx = NULL;
            if (type == XRTC_SDP_OFFER) {
                tx = pc_adopt_or_create_transceiver(pc, m, media_ordinal);
                if (tx != NULL) {
                    // 服务端重协商时同一 mid 的方向可能变化（发送 ↔
                    // inactive），本端意愿方向取对端方向的反向。
                    xrtc_transceiver_set_direction(
                        tx, pc_reverse_direction(
                                pc_from_sdp_direction(m->direction)));
                }
            } else {
                // answer：transceiver 已由本端 add_track/add_transceiver 创建。
                tx = pc_find_transceiver_by_mid(pc, m->mid);
                if (tx == NULL)
                    tx = pc_find_transceiver_by_index(pc, media_ordinal);
                if (tx != NULL && tx->mid[0] == '\0' && m->mid[0] != '\0')
                    xrtc_transceiver_set_mid(tx, m->mid);
                if (tx != NULL) {
                    // answer 方向是对端视角，翻转后即本端协商结果。
                    xrtc_transceiver_set_current_direction(
                        tx, pc_reverse_direction(
                                pc_from_sdp_direction(m->direction)));
                }
            }
            ++media_ordinal;
            if (tx == NULL)
                continue;
            if (!xrtc_sdp_direction_sends(m->direction)) {
                // inactive/recvonly：远端不再发送，清理远端轨并停止接收。
                if (type == XRTC_SDP_OFFER)
                    xrtc_transceiver_set_current_direction(
                        tx, XRTC_DIRECTION_INACTIVE);
                if (tx->remote_track != NULL) {
                    xrtc_track_on_frame(tx->remote_track, NULL, NULL);
                    xrtc_transceiver_set_remote_track(tx, NULL);
                }
                continue;
            }
            // 远端会发送 → 首次协商或槽位复用变更时创建/替换 remote track
            // （对应 WebRTC ontrack 时 track 已就绪）；RtpReceiver 由
            // pc_sync_rtp_receivers 按 DTLS 状态与最新 SDP 增量维护。
            uint32_t tx_index = XRTC_SDP_MAX_MEDIA;
            for (uint32_t j = 0; j < pc->transceiver_count; ++j) {
                if (pc->transceivers[j] == tx) {
                    tx_index = j;
                    break;
                }
            }
            char fallback[12];
            snprintf(fallback, sizeof(fallback), "%u", i);
            const char *track_id =
                m->track_id[0] != '\0' ? m->track_id
                : m->mid[0] != '\0'    ? m->mid
                                       : fallback;
            const XrtcMediaKind want_kind =
                m->kind == XRTC_SDP_MEDIA_VIDEO ? XRTC_MEDIA_VIDEO
                                                : XRTC_MEDIA_AUDIO;
            XrtcMediaTrack *old_track = tx->remote_track;
            bool need_new = old_track == NULL;
            if (old_track != NULL) {
                const uint32_t prev_ssrc =
                    tx_index < XRTC_SDP_MAX_MEDIA ? old_ssrc[tx_index] : 0;
                if (old_track->kind != want_kind ||
                    prev_ssrc != m->ssrc ||
                    strcmp(old_track->track_id, track_id) != 0 ||
                    strcmp(old_track->stream_id, m->stream_id) != 0)
                    need_new = true;
            }
            if (need_new) {
                if (old_track != NULL) {
                    xrtc_track_on_frame(old_track, NULL, NULL);
                    xrtc_transceiver_set_remote_track(tx, NULL);
                }
                XrtcMediaTrack *track =
                    xrtc_track_create(want_kind, track_id, true);
                if (track != NULL) {
                    xrtc_track_set_stream_id(track, m->stream_id);
                    xrtc_transceiver_set_remote_track(tx, track);
                    xrtc_track_unref(track); // 表持有引用，归还初始引用
                    if (track_event_count < XRTC_SDP_MAX_MEDIA) {
                        xrtc_transceiver_ref(tx); // 事件持有，dispatch 归还
                        xrtc_track_ref(track);
                        track_events[track_event_count] = tx;
                        track_event_tracks[track_event_count] = track;
                        ++track_event_count;
                    }
                }
            }
        }
        on_track_cb = pc->on_track;
        on_track_user = pc->on_track_user;
        xrtc_plat_mutex_unlock(&pc->state_mu);
    }

    // WebRTC ontrack：先投递控制事件，再启用 receiver，缩短应用安装帧
    // 回调前媒体已经到达的窗口。事件持有创建时的 track 引用。
    for (uint32_t i = 0; i < track_event_count; ++i) {
        PcUserEvent *ev = NULL;
        xrtc_plat_mutex_lock(&pc->state_mu);
        if (on_track_cb != NULL)
            ev = pc_event_alloc(pc, true);
        if (ev != NULL) {
            ev->kind = PC_EV_TRACK;
            ev->u.track.fn = on_track_cb;
            ev->u.track.user = on_track_user;
            ev->u.track.tx = track_events[i]; // 引用随事件转移
            ev->u.track.remote_track = track_event_tracks[i];
        }
        xrtc_plat_mutex_unlock(&pc->state_mu);
        if (ev == NULL) {
            xrtc_track_unref(track_event_tracks[i]);
            xrtc_transceiver_unref(track_events[i]);
            continue;
        }
        if (!pc_post_event(pc, ev)) {
            xrtc_track_unref(track_event_tracks[i]);
            ev->u.track.remote_track = NULL;
            xrtc_transceiver_unref(track_events[i]);
            xrtc_plat_mutex_lock(&pc->state_mu);
            pc_event_recycle(pc, ev);
            xrtc_plat_mutex_unlock(&pc->state_mu);
        }
    }

    // 按最新 remote_info/收发器状态增量同步接收槽位。
    pc_sync_rtp_receivers(pc);

    // SDP 确定本端 DTLS 角色：SCTP 未启动时按 RFC 8832 重排自动分配的
    // stream id 奇偶（client 偶数、server 奇数）。
    if (pc->dc_mgr != NULL)
        xrtc_dc_manager_set_local_is_dtls_client(
            pc->dc_mgr, info.setup != XRTC_SDP_SETUP_ACTIVE);

    if (pc->ice != NULL) {
        // 远端 ICE 凭证（RFC 8445）下发。
        xrtc_ice_set_remote_ice_credentials(pc->ice, info.ice_ufrag,
                                            info.ice_pwd);
        for (uint32_t i = 0; i < info.candidate_count; ++i)
            xrtc_ice_add_remote_candidate(pc->ice, &info.candidates[i]);
        // 远端 DTLS 参数（指纹 + 角色）下发；连通后由 ICE 内部启动握手。
        xrtc_ice_set_remote_dtls_parameters(
            pc->ice, info.fingerprint_value,
            info.setup == XRTC_SDP_SETUP_ACTIVE);
    }
    return true;
}

bool xrtc_pc_add_ice_candidate(XrtcPeerConnection *pc,
                               const char *candidate_sdp) {
    if (pc == NULL || pc->ice == NULL || candidate_sdp == NULL)
        return false;
    const char *value = candidate_sdp;
    if (strncmp(value, "a=", 2) == 0)
        value += 2;
    if (strncmp(value, "candidate:", 10) == 0)
        value += 10;
    // 去掉行尾 \r\n 与空白（信令文本常带行结束符）。
    char line[256];
    size_t n = strlen(value);
    while (n > 0 && (value[n - 1] == ' ' || value[n - 1] == '\t' ||
                     value[n - 1] == '\r' || value[n - 1] == '\n'))
        --n;
    if (n == 0 || n >= sizeof(line))
        return false;
    memcpy(line, value, n);
    line[n] = '\0';
    XrtcIceCandidateInfo info;
    if (!xrtc_sdp_parse_candidate_line(line, &info))
        return false;
    return xrtc_ice_add_remote_candidate(pc->ice, &info);
}

// ============================================================================
// 媒体轨与收发器
// ============================================================================

XrtcMediaTrack *xrtc_pc_create_local_track(XrtcPeerConnection *pc,
                                           XrtcMediaKind kind,
                                           const char *track_id) {
    if (pc == NULL || track_id == NULL)
        return NULL;
    return xrtc_track_create(kind, track_id, false);
}

XrtcRtpTransceiver *xrtc_pc_add_track(XrtcPeerConnection *pc,
                                      XrtcMediaTrack *local_track,
                                      const char *stream_id) {
    if (pc == NULL || local_track == NULL || local_track->is_remote)
        return NULL;
    xrtc_plat_mutex_lock(&pc->state_mu);
    // WebRTC addTrack：优先复用同 kind、无 local track 且未发送的
    // transceiver（仅 recvonly/inactive 可升级出发送方向）。
    XrtcRtpTransceiver *tx = NULL;
    for (uint32_t i = 0; i < pc->transceiver_count; ++i) {
        XrtcRtpTransceiver *t = pc->transceivers[i];
        if (t->kind != local_track->kind || t->local_track != NULL)
            continue;
        const XrtcTransceiverDirection dir = t->direction;
        if (dir == XRTC_DIRECTION_RECVONLY || dir == XRTC_DIRECTION_INACTIVE) {
            // 方向升级：recvonly 变双向，inactive 仅补发送。
            xrtc_transceiver_set_direction(
                t, dir == XRTC_DIRECTION_RECVONLY ? XRTC_DIRECTION_SENDRECV
                                                  : XRTC_DIRECTION_SENDONLY);
            tx = t;
            break;
        }
    }
    if (tx == NULL) {
        if (pc->transceiver_count >= XRTC_SDP_MAX_MEDIA) {
            xrtc_plat_mutex_unlock(&pc->state_mu);
            XRTC_LOGE("pc: too many transceivers");
            return NULL;
        }
        tx = xrtc_transceiver_create(local_track->kind,
                                     XRTC_DIRECTION_SENDRECV);
        if (tx == NULL) {
            xrtc_plat_mutex_unlock(&pc->state_mu);
            return NULL;
        }
        pc->transceivers[pc->transceiver_count++] = tx; // 表持有一份引用
    }
    xrtc_transceiver_assign_local_track(tx, local_track);
    // 记录 msid 身份（transceiver 供 SDP 生成，track 供 StreamId 查询）。
    xrtc_transceiver_set_stream_id(tx, stream_id);
    xrtc_track_set_stream_id(local_track, stream_id);
    // 两条路径统一在此创建 sender：ssrc 须在 offer/answer 生成前就绪。
    pc_create_rtp_sender(pc, tx);
    // 返回给调用方一份新引用（表引用之外的独立持有）。
    xrtc_transceiver_ref(tx);
    xrtc_plat_mutex_unlock(&pc->state_mu);
    return tx;
}

XrtcRtpTransceiver *
xrtc_pc_add_transceiver(XrtcPeerConnection *pc, XrtcMediaKind kind,
                        XrtcTransceiverDirection direction) {
    if (pc == NULL)
        return NULL;
    XrtcRtpTransceiver *tx = xrtc_transceiver_create(kind, direction);
    if (tx == NULL)
        return NULL;
    xrtc_plat_mutex_lock(&pc->state_mu);
    if (pc->transceiver_count >= XRTC_SDP_MAX_MEDIA) {
        xrtc_plat_mutex_unlock(&pc->state_mu);
        XRTC_LOGE("pc: too many transceivers");
        xrtc_transceiver_unref(tx);
        return NULL;
    }
    pc->transceivers[pc->transceiver_count++] = tx; // 表持有一份引用
    // kind-only 形式无本地轨；但有发送方向时仍即刻创建引擎分配 ssrc，
    // 保证 ssrc 在 offer/answer 生成前就绪（本地轨随后经 add_track 挂接）。
    pc_create_rtp_sender(pc, tx);
    xrtc_transceiver_ref(tx); // 调用方持有一份引用
    xrtc_plat_mutex_unlock(&pc->state_mu);
    return tx;
}

uint32_t xrtc_pc_get_transceivers(XrtcPeerConnection *pc,
                                  XrtcRtpTransceiver **out, uint32_t cap) {
    if (pc == NULL)
        return 0;
    xrtc_plat_mutex_lock(&pc->state_mu);
    uint32_t n = pc->transceiver_count;
    if (out != NULL) {
        if (n > cap)
            n = cap;
        memcpy(out, pc->transceivers, n * sizeof(out[0]));
    }
    const uint32_t total = pc->transceiver_count;
    xrtc_plat_mutex_unlock(&pc->state_mu);
    return out != NULL ? n : total;
}

// ============================================================================
// DataChannel
// ============================================================================

XrtcDataChannel *xrtc_pc_create_data_channel(XrtcPeerConnection *pc,
                                             const char *label,
                                             const XrtcDataChannelInit *init) {
    if (pc == NULL || label == NULL || pc->dc_mgr == NULL)
        return NULL;
    // 初始引用归调用方（registry 另持一份）。
    return xrtc_dc_manager_create_channel(pc->dc_mgr, label, init);
}

void xrtc_pc_on_data_channel(XrtcPeerConnection *pc, XrtcOnDataChannelFn fn,
                             void *user) {
    if (pc == NULL)
        return;
    xrtc_plat_mutex_lock(&pc->state_mu);
    pc->on_data_channel = fn;
    pc->on_data_channel_user = user;
    xrtc_plat_mutex_unlock(&pc->state_mu);
}

// ============================================================================
// 回调注册
// ============================================================================

void xrtc_pc_on_ice_candidate(XrtcPeerConnection *pc, XrtcOnIceCandidateFn fn,
                              void *user) {
    if (pc == NULL)
        return;
    xrtc_plat_mutex_lock(&pc->state_mu);
    pc->on_ice_candidate = fn;
    pc->on_ice_candidate_user = user;
    xrtc_plat_mutex_unlock(&pc->state_mu);
}

void xrtc_pc_on_connection_state(XrtcPeerConnection *pc,
                                 XrtcOnConnectionStateFn fn, void *user) {
    if (pc == NULL)
        return;
    xrtc_plat_mutex_lock(&pc->state_mu);
    pc->on_state = fn;
    pc->on_state_user = user;
    xrtc_plat_mutex_unlock(&pc->state_mu);
}

void xrtc_pc_on_track(XrtcPeerConnection *pc, XrtcOnTrackFn fn, void *user) {
    if (pc == NULL)
        return;
    xrtc_plat_mutex_lock(&pc->state_mu);
    pc->on_track = fn;
    pc->on_track_user = user;
    xrtc_plat_mutex_unlock(&pc->state_mu);
}

void xrtc_pc_on_key_frame_requested(XrtcPeerConnection *pc,
                                    XrtcOnKeyFrameFn fn, void *user) {
    if (pc == NULL)
        return;
    xrtc_plat_mutex_lock(&pc->state_mu);
    pc->on_key_frame = fn;
    pc->on_key_frame_user = user;
    xrtc_plat_mutex_unlock(&pc->state_mu);
}

void xrtc_pc_on_target_bitrate(XrtcPeerConnection *pc,
                               XrtcOnTargetBitrateFn fn, void *user) {
    if (pc == NULL)
        return;
    xrtc_plat_mutex_lock(&pc->state_mu);
    pc->on_target_bitrate = fn;
    pc->on_target_bitrate_user = user;
    xrtc_plat_mutex_unlock(&pc->state_mu);
}

void xrtc_pc_set_send_bitrate_start(XrtcPeerConnection *pc,
                                    uint32_t start_bps) {
    if (pc == NULL)
        return;
    xrtc_plat_mutex_lock(&pc->gcc_event_mu);
    xrtc_plat_mutex_lock(&pc->gcc_mu);
    const uint32_t old_bps = xrtc_gcc_target_bps(&pc->gcc);
    xrtc_gcc_set_start_bps(&pc->gcc, start_bps);
    const uint32_t new_bps = xrtc_gcc_target_bps(&pc->gcc);
    xrtc_plat_mutex_unlock(&pc->gcc_mu);
    if (new_bps != old_bps)
        pc_post_target_bitrate(pc, new_bps);
    xrtc_plat_mutex_unlock(&pc->gcc_event_mu);
}

void xrtc_pc_set_send_bitrate_limits(XrtcPeerConnection *pc,
                                     uint32_t min_bps, uint32_t max_bps) {
    if (pc == NULL)
        return;
    xrtc_plat_mutex_lock(&pc->gcc_event_mu);
    xrtc_plat_mutex_lock(&pc->gcc_mu);
    const uint32_t old_bps = xrtc_gcc_target_bps(&pc->gcc);
    xrtc_gcc_set_bitrate_limits(&pc->gcc, min_bps, max_bps);
    const uint32_t new_bps = xrtc_gcc_target_bps(&pc->gcc);
    xrtc_plat_mutex_unlock(&pc->gcc_mu);
    if (new_bps != old_bps)
        pc_post_target_bitrate(pc, new_bps);
    xrtc_plat_mutex_unlock(&pc->gcc_event_mu);
}

XrtcPeerConnectionState xrtc_pc_connection_state(XrtcPeerConnection *pc) {
    if (pc == NULL)
        return XRTC_PC_CLOSED;
    xrtc_plat_mutex_lock(&pc->state_mu);
    const XrtcPeerConnectionState s = pc->state;
    xrtc_plat_mutex_unlock(&pc->state_mu);
    return s;
}

uint32_t xrtc_pc_get_stats(XrtcPeerConnection *pc, XrtcStats *out,
                           uint32_t cap) {
    if (pc == NULL)
        return 0;
    // 锁序 rx_mu → state_mu：持有接收槽位锁收集 receiver 列表再汇总，
    // 避免统计期间槽位重建导致指针悬垂。
    XrtcRtpReceiver *receivers[XRTC_SDP_MAX_MEDIA];
    uint32_t receiver_count = 0;
    xrtc_plat_mutex_lock(&pc->rx_mu);
    for (uint32_t i = 0; i < XRTC_SDP_MAX_MEDIA; ++i) {
        if (pc->receiver_slots[i].receiver != NULL)
            receivers[receiver_count++] = pc->receiver_slots[i].receiver;
    }
    xrtc_plat_mutex_lock(&pc->state_mu);
    const uint32_t n = xrtc_pc_collect_stats(
        pc->senders, pc->sender_count, receivers, receiver_count, pc->rtcp,
        pc->dc_mgr, out, cap);
    xrtc_plat_mutex_unlock(&pc->state_mu);
    xrtc_plat_mutex_unlock(&pc->rx_mu);
    return n;
}
