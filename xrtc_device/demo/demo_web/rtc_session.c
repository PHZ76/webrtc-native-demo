// rtc_session.c — 单 viewer 会话实现。

#include "rtc_session.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rtc_json_util.h"
#include "platform/plat_thread.h"
#include "util/log.h"
// answer 到达前暂存的远端候选上限
#define RTC_SESSION_MAX_PENDING_ICE 32

struct RtcSession {
    XrtcPeerConnection *pc; // owned
    XrtcMediaTrack *v_track; // owned ref（可空）
    XrtcMediaTrack *a_track; // owned ref（可空）
    XrtcDataChannel *dc;     // owned ref（可空）
    RtcSessionOnIceFn ice_fn;
    void *ice_user;
    RtcSessionOnStateFn state_fn;
    void *state_user;
    RtcSessionOnKeyframeFn kf_fn;
    void *kf_user;
    // answer 到达前暂存的远端候选
    XrtcPlatMutex pend_mu;
    char *pending_ice[RTC_SESSION_MAX_PENDING_ICE];
    uint32_t pending_count;
    bool answer_applied;
    // 上行统计计数
    volatile uint64_t in_v_frames;
    volatile uint64_t in_v_bytes;
    volatile uint64_t in_a_frames;
    volatile uint64_t in_a_bytes;
};

// 将本地候选序列化为 RFC8829 JSON
static void session_candidate_to_json(const XrtcIceCandidate *c, char *out,
                                      uint32_t cap) {
    char cand_line[512];
    snprintf(cand_line, sizeof(cand_line),
             "candidate:%s %u udp %u %s %u typ %s", c->foundation,
             c->component, c->priority, c->address, (unsigned)c->port, c->type);
    int n = snprintf(out, cap,
                     "{\"candidate\":\"%s\",\"sdpMid\":\"%s\","
                     "\"sdpMLineIndex\":%u}",
                     cand_line, c->sdp_mid, (unsigned)c->sdp_mline_index);
    if (n < 0 || (uint32_t)n >= cap)
        out[0] = '\0';
}

static void session_on_ice(const XrtcIceCandidate *c, void *user) {
    RtcSession *s = (RtcSession *)user;
    char json[640];
    session_candidate_to_json(c, json, sizeof(json));
    if (json[0] == '\0')
        return;
    XRTC_LOGD("[rtc_session] local ice %s", json);
    if (s->ice_fn != NULL)
        s->ice_fn(json, s->ice_user);
}

static void session_on_state(XrtcPeerConnectionState state, void *user) {
    RtcSession *s = (RtcSession *)user;
    XRTC_LOGI("[rtc_session] connection state -> %d", (int)state);
    if (s->state_fn != NULL)
        s->state_fn(state, s->state_user);
}

static void session_on_frame(const XrtcFrame *frame, void *user) {
    RtcSession *s = (RtcSession *)user;
    if (frame->kind == XRTC_MEDIA_VIDEO) {
        ++s->in_v_frames;
        s->in_v_bytes += frame->size;
    } else if (frame->kind == XRTC_MEDIA_AUDIO) {
        ++s->in_a_frames;
        s->in_a_bytes += frame->size;
    }
}

static void session_on_track(XrtcRtpTransceiver *tx, void *user) {
    RtcSession *s = (RtcSession *)user;
    XrtcMediaTrack *remote = xrtc_transceiver_remote_track(tx);
    if (remote == NULL)
        return;
    XRTC_LOGI("[rtc_session] remote track kind=%d id=%s",
              (int)xrtc_transceiver_kind(tx), xrtc_track_id(remote));
    xrtc_track_on_frame(remote, session_on_frame, s);
}

static void session_on_dc_open(void *user) {
    RtcSession *s = (RtcSession *)user;
    static const char kHello[] = "hello from xrtc";
    XRTC_LOGI("[rtc_session] data channel open, send hello");
    (void)xrtc_dc_send_text(s->dc, kHello);
}

static void session_on_dc_message(const XrtcDataChannelMessage *msg,
                                  void *user) {
    (void)user;
    const uint32_t preview = msg->size > 128 ? 128 : msg->size;
    XRTC_LOGI("[rtc_session] dc message binary=%d size=%u text=\"%.*s\"",
              msg->binary ? 1 : 0, msg->size, (int)preview,
              msg->binary || msg->data == NULL ? "" : (const char *)msg->data);
}

static void session_on_remote_dc(XrtcDataChannel *dc, void *user) {
    (void)user;
    XRTC_LOGI("[rtc_session] remote data channel: label=%s id=%u",
              xrtc_dc_label(dc), (unsigned)xrtc_dc_id(dc));
}

static void rtc_session_add_ice_real(RtcSession *s, const char *line) {
    if (!xrtc_pc_add_ice_candidate(s->pc, line))
        XRTC_LOGW("[rtc_session] add_ice_candidate failed: %s", line);
}

RtcSession *rtc_session_create(const RtcSessionOpts *opts) {
    RtcSession *s = (RtcSession *)calloc(1, sizeof(*s));
    if (s == NULL)
        return NULL;
    s->pc = xrtc_pc_create(NULL); // demo 默认无 STUN 服务器
    if (s->pc == NULL) {
        free(s);
        return NULL;
    }
    xrtc_plat_mutex_init(&s->pend_mu);

    xrtc_pc_on_ice_candidate(s->pc, session_on_ice, s);
    xrtc_pc_on_connection_state(s->pc, session_on_state, s);
    xrtc_pc_on_track(s->pc, session_on_track, s);
    xrtc_pc_on_data_channel(s->pc, session_on_remote_dc, s);

    if (opts->send_video) {
        s->v_track = xrtc_pc_create_local_track(s->pc, XRTC_MEDIA_VIDEO, "v0");
        if (s->v_track == NULL ||
            xrtc_pc_add_track(s->pc, s->v_track, "s0") == NULL) {
            XRTC_LOGE("[rtc_session] video track setup failed");
            rtc_session_destroy(s);
            return NULL;
        }
    }
    if (opts->send_audio) {
        s->a_track = xrtc_pc_create_local_track(s->pc, XRTC_MEDIA_AUDIO, "a0");
        if (s->a_track == NULL ||
            xrtc_pc_add_track(s->pc, s->a_track, "s0") == NULL) {
            XRTC_LOGE("[rtc_session] audio track setup failed");
            rtc_session_destroy(s);
            return NULL;
        }
    }
    if (opts->enable_data_channel) {
        s->dc = xrtc_pc_create_data_channel(s->pc, "xrtc-control", NULL);
        if (s->dc != NULL) {
            xrtc_dc_on_open(s->dc, session_on_dc_open, s);
            xrtc_dc_on_message(s->dc, session_on_dc_message, s);
        }
    }
    return s;
}

void rtc_session_set_on_ice(RtcSession *s, RtcSessionOnIceFn fn,
                             void *user) {
    s->ice_fn = fn;
    s->ice_user = user;
}

void rtc_session_set_on_state(RtcSession *s, RtcSessionOnStateFn fn,
                               void *user) {
    s->state_fn = fn;
    s->state_user = user;
}

// 远端关键帧请求回调适配
static void session_on_keyframe(XrtcMediaKind kind, uint32_t media_ssrc,
                                void *user) {
    (void)media_ssrc;
    RtcSession *s = (RtcSession *)user;
    if (s->kf_fn != NULL)
        s->kf_fn(kind, s->kf_user);
}

void rtc_session_set_on_keyframe(RtcSession *s, RtcSessionOnKeyframeFn fn,
                                  void *user) {
    s->kf_fn = fn;
    s->kf_user = user;
    xrtc_pc_on_key_frame_requested(s->pc, session_on_keyframe, s);
}

bool rtc_rtc_session_create_offer(RtcSession *s, char *out_sdp,
                               uint32_t out_cap) {
    if (!xrtc_pc_create_offer(s->pc, out_sdp, out_cap))
        return false;
    return xrtc_pc_set_local_description(s->pc, XRTC_SDP_OFFER, out_sdp);
}

bool rtc_session_apply_answer(RtcSession *s, const char *sdp) {
    if (!xrtc_pc_set_remote_description(s->pc, XRTC_SDP_ANSWER, sdp))
        return false;
    // flush 暂存的远端候选
    char *pend[RTC_SESSION_MAX_PENDING_ICE];
    uint32_t n = 0;
    xrtc_plat_mutex_lock(&s->pend_mu);
    s->answer_applied = true;
    n = s->pending_count;
    for (uint32_t i = 0; i < n; ++i)
        pend[i] = s->pending_ice[i];
    s->pending_count = 0;
    xrtc_plat_mutex_unlock(&s->pend_mu);
    for (uint32_t i = 0; i < n; ++i) {
        rtc_session_add_ice_real(s, pend[i]);
        free(pend[i]);
    }
    return true;
}

void rtc_session_add_ice(RtcSession *s, const char *candidate_line) {
    if (candidate_line == NULL)
        return;
    // 去掉 "candidate:" 前缀
    static const char kPrefix[] = "candidate:";
    if (strncmp(candidate_line, kPrefix, sizeof(kPrefix) - 1) == 0)
        candidate_line += sizeof(kPrefix) - 1;
    if (*candidate_line == '\0')
        return;
    xrtc_plat_mutex_lock(&s->pend_mu);
    if (!s->answer_applied) {
        if (s->pending_count < RTC_SESSION_MAX_PENDING_ICE) {
            char *copy = (char *)malloc(strlen(candidate_line) + 1);
            if (copy != NULL) {
                strcpy(copy, candidate_line);
                s->pending_ice[s->pending_count++] = copy;
            }
        } else {
            XRTC_LOGW("[rtc_session] pending ice full, drop candidate");
        }
        xrtc_plat_mutex_unlock(&s->pend_mu);
        return;
    }
    xrtc_plat_mutex_unlock(&s->pend_mu);
    rtc_session_add_ice_real(s, candidate_line);
}

XrtcMediaTrack *rtc_session_video_track(RtcSession *s) {
    return s->v_track;
}

XrtcMediaTrack *rtc_session_audio_track(RtcSession *s) {
    return s->a_track;
}

void rtc_session_stats_snapshot(RtcSession *s, RtcSessionStats *out) {
    out->inbound_video_frames = s->in_v_frames;
    out->inbound_video_bytes = s->in_v_bytes;
    out->inbound_audio_frames = s->in_a_frames;
    out->inbound_audio_bytes = s->in_a_bytes;
}

void rtc_session_destroy(RtcSession *s) {
    if (s == NULL)
        return;
    // 释放未 flush 的暂存候选
    xrtc_plat_mutex_lock(&s->pend_mu);
    for (uint32_t i = 0; i < s->pending_count; ++i)
        free(s->pending_ice[i]);
    s->pending_count = 0;
    xrtc_plat_mutex_unlock(&s->pend_mu);
    // 先销毁 PC 停掉回调，再释放各子对象引用
    xrtc_pc_destroy(s->pc);
    if (s->dc != NULL)
        xrtc_dc_unref(s->dc);
    if (s->v_track != NULL)
        xrtc_track_unref(s->v_track);
    if (s->a_track != NULL)
        xrtc_track_unref(s->a_track);
    xrtc_plat_mutex_deinit(&s->pend_mu);
    free(s);
}
