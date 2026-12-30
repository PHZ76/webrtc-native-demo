// media_track.c — MediaTrack 与 RtpTransceiver 内部实现。

#include "pc/media_track.h"

#include <stdlib.h>
#include <string.h>

// ============================================================================
// MediaTrack
// ============================================================================

XrtcMediaTrack *xrtc_track_create(XrtcMediaKind kind, const char *track_id,
                                  bool is_remote) {
    XrtcMediaTrack *t = (XrtcMediaTrack *)calloc(1, sizeof(*t));
    if (t == NULL)
        return NULL;
    t->kind = kind;
    t->is_remote = is_remote;
    if (track_id != NULL) {
        strncpy(t->track_id, track_id, sizeof(t->track_id) - 1);
    }
    t->refs = 1;
    xrtc_plat_mutex_init(&t->mu);
    return t;
}

void xrtc_track_ref(XrtcMediaTrack *t) {
    if (t == NULL)
        return;
    xrtc_plat_mutex_lock(&t->mu);
    ++t->refs;
    xrtc_plat_mutex_unlock(&t->mu);
}

void xrtc_track_unref(XrtcMediaTrack *t) {
    if (t == NULL)
        return;
    xrtc_plat_mutex_lock(&t->mu);
    const uint32_t refs = --t->refs;
    xrtc_plat_mutex_unlock(&t->mu);
    if (refs == 0) {
        xrtc_plat_mutex_deinit(&t->mu);
        free(t);
    }
}

XrtcMediaKind xrtc_track_kind(const XrtcMediaTrack *t) {
    return t != NULL ? t->kind : XRTC_MEDIA_AUDIO;
}

const char *xrtc_track_id(const XrtcMediaTrack *t) {
    return t != NULL ? t->track_id : "";
}

const char *xrtc_track_stream_id(const XrtcMediaTrack *t) {
    // 返回内嵌缓冲（borrowed），调用方不应跨线程持有。
    return t != NULL ? t->stream_id : "";
}

bool xrtc_track_is_remote(const XrtcMediaTrack *t) {
    return t != NULL && t->is_remote;
}

bool xrtc_track_write_frame(XrtcMediaTrack *t, const XrtcFrame *frame) {
    if (t == NULL || frame == NULL)
        return false;
    // 持锁调用：PC Close 解绑 sender 也需要同一把锁，保证解绑与引擎销毁
    // 不会与发送并发（RtpSender 不回调本类，无死锁）。
    bool ok = false;
    xrtc_plat_mutex_lock(&t->mu);
    if (!t->is_remote && t->sender != NULL)
        ok = xrtc_rtp_sender_write_frame(t->sender, frame);
    xrtc_plat_mutex_unlock(&t->mu);
    return ok;
}

void xrtc_track_on_frame(XrtcMediaTrack *t, XrtcOnFrameFn fn, void *user) {
    if (t == NULL || !t->is_remote)
        return;
    xrtc_plat_mutex_lock(&t->mu);
    t->on_frame = fn;
    t->on_frame_user = user;
    xrtc_plat_mutex_unlock(&t->mu);
}

void xrtc_track_bind_sender(XrtcMediaTrack *t, XrtcRtpSender *sender) {
    if (t == NULL)
        return;
    xrtc_plat_mutex_lock(&t->mu);
    t->sender = sender;
    xrtc_plat_mutex_unlock(&t->mu);
}

void xrtc_track_set_stream_id(XrtcMediaTrack *t, const char *stream_id) {
    if (t == NULL)
        return;
    xrtc_plat_mutex_lock(&t->mu);
    strncpy(t->stream_id, stream_id != NULL ? stream_id : "",
            sizeof(t->stream_id) - 1);
    t->stream_id[sizeof(t->stream_id) - 1] = '\0';
    xrtc_plat_mutex_unlock(&t->mu);
}

void xrtc_track_deliver_frame(XrtcMediaTrack *t, const XrtcFrame *frame) {
    if (t == NULL || frame == NULL)
        return;
    xrtc_plat_mutex_lock(&t->mu);
    const XrtcOnFrameFn cb = t->on_frame;
    void *user = t->on_frame_user;
    xrtc_plat_mutex_unlock(&t->mu);
    if (cb != NULL)
        cb(frame, user);
}

// ============================================================================
// RtpTransceiver
// ============================================================================

XrtcRtpTransceiver *xrtc_transceiver_create(XrtcMediaKind kind,
                                            XrtcTransceiverDirection direction) {
    XrtcRtpTransceiver *tx = (XrtcRtpTransceiver *)calloc(1, sizeof(*tx));
    if (tx == NULL)
        return NULL;
    tx->kind = kind;
    tx->direction = direction;
    tx->current_direction = XRTC_DIRECTION_INACTIVE;
    tx->refs = 1;
    xrtc_plat_mutex_init(&tx->mu);
    return tx;
}

void xrtc_transceiver_ref(XrtcRtpTransceiver *tx) {
    if (tx == NULL)
        return;
    xrtc_plat_mutex_lock(&tx->mu);
    ++tx->refs;
    xrtc_plat_mutex_unlock(&tx->mu);
}

void xrtc_transceiver_unref(XrtcRtpTransceiver *tx) {
    if (tx == NULL)
        return;
    xrtc_plat_mutex_lock(&tx->mu);
    const uint32_t refs = --tx->refs;
    XrtcMediaTrack *local_track = tx->local_track;
    XrtcMediaTrack *remote_track = tx->remote_track;
    if (refs == 0) {
        tx->local_track = NULL;
        tx->remote_track = NULL;
    }
    xrtc_plat_mutex_unlock(&tx->mu);
    if (refs == 0) {
        // 先解除自身引用再释放对象，避免析构链中再触本锁。
        xrtc_track_unref(local_track);
        xrtc_track_unref(remote_track);
        xrtc_plat_mutex_deinit(&tx->mu);
        free(tx);
    }
}

XrtcMediaKind xrtc_transceiver_kind(const XrtcRtpTransceiver *tx) {
    return tx != NULL ? tx->kind : XRTC_MEDIA_AUDIO;
}

XrtcTransceiverDirection
xrtc_transceiver_direction(const XrtcRtpTransceiver *tx) {
    if (tx == NULL)
        return XRTC_DIRECTION_INACTIVE;
    XrtcPlatMutex *mu = (XrtcPlatMutex *)&tx->mu;
    xrtc_plat_mutex_lock(mu);
    const XrtcTransceiverDirection d = tx->direction;
    xrtc_plat_mutex_unlock(mu);
    return d;
}

XrtcTransceiverDirection
xrtc_transceiver_current_direction(const XrtcRtpTransceiver *tx) {
    if (tx == NULL)
        return XRTC_DIRECTION_INACTIVE;
    XrtcPlatMutex *mu = (XrtcPlatMutex *)&tx->mu;
    xrtc_plat_mutex_lock(mu);
    const XrtcTransceiverDirection d = tx->current_direction;
    xrtc_plat_mutex_unlock(mu);
    return d;
}

const char *xrtc_transceiver_mid(const XrtcRtpTransceiver *tx) {
    return tx != NULL ? tx->mid : "";
}

XrtcMediaTrack *xrtc_transceiver_local_track(const XrtcRtpTransceiver *tx) {
    return tx != NULL ? tx->local_track : NULL;
}

XrtcMediaTrack *xrtc_transceiver_remote_track(const XrtcRtpTransceiver *tx) {
    return tx != NULL ? tx->remote_track : NULL;
}

XrtcMediaTrack *xrtc_transceiver_remote_track_ref(XrtcRtpTransceiver *tx) {
    if (tx == NULL)
        return NULL;
    xrtc_plat_mutex_lock(&tx->mu);
    XrtcMediaTrack *track = tx->remote_track;
    if (track != NULL)
        xrtc_track_ref(track);
    xrtc_plat_mutex_unlock(&tx->mu);
    return track;
}

void xrtc_transceiver_set_mid(XrtcRtpTransceiver *tx, const char *mid) {
    if (tx == NULL)
        return;
    xrtc_plat_mutex_lock(&tx->mu);
    strncpy(tx->mid, mid != NULL ? mid : "", sizeof(tx->mid) - 1);
    tx->mid[sizeof(tx->mid) - 1] = '\0';
    xrtc_plat_mutex_unlock(&tx->mu);
}

void xrtc_transceiver_set_current_direction(XrtcRtpTransceiver *tx,
                                            XrtcTransceiverDirection dir) {
    if (tx == NULL)
        return;
    xrtc_plat_mutex_lock(&tx->mu);
    tx->current_direction = dir;
    xrtc_plat_mutex_unlock(&tx->mu);
}

void xrtc_transceiver_set_direction(XrtcRtpTransceiver *tx,
                                    XrtcTransceiverDirection dir) {
    if (tx == NULL)
        return;
    xrtc_plat_mutex_lock(&tx->mu);
    tx->direction = dir;
    xrtc_plat_mutex_unlock(&tx->mu);
}

void xrtc_transceiver_assign_local_track(XrtcRtpTransceiver *tx,
                                         XrtcMediaTrack *track) {
    if (tx == NULL)
        return;
    xrtc_plat_mutex_lock(&tx->mu);
    if (tx->local_track != track) {
        XrtcMediaTrack *old = tx->local_track;
        if (track != NULL)
            xrtc_track_ref(track);
        tx->local_track = track;
        xrtc_plat_mutex_unlock(&tx->mu);
        xrtc_track_unref(old);
        return;
    }
    xrtc_plat_mutex_unlock(&tx->mu);
}

void xrtc_transceiver_set_remote_track(XrtcRtpTransceiver *tx,
                                       XrtcMediaTrack *track) {
    if (tx == NULL)
        return;
    xrtc_plat_mutex_lock(&tx->mu);
    if (tx->remote_track != track) {
        XrtcMediaTrack *old = tx->remote_track;
        if (track != NULL)
            xrtc_track_ref(track);
        tx->remote_track = track;
        xrtc_plat_mutex_unlock(&tx->mu);
        xrtc_track_unref(old);
        return;
    }
    xrtc_plat_mutex_unlock(&tx->mu);
}

void xrtc_transceiver_set_sender(XrtcRtpTransceiver *tx,
                                 XrtcRtpSender *sender) {
    if (tx == NULL)
        return;
    xrtc_plat_mutex_lock(&tx->mu);
    tx->sender = sender;
    xrtc_plat_mutex_unlock(&tx->mu);
}

void xrtc_transceiver_set_stream_id(XrtcRtpTransceiver *tx,
                                    const char *stream_id) {
    if (tx == NULL)
        return;
    xrtc_plat_mutex_lock(&tx->mu);
    strncpy(tx->stream_id, stream_id != NULL ? stream_id : "",
            sizeof(tx->stream_id) - 1);
    tx->stream_id[sizeof(tx->stream_id) - 1] = '\0';
    xrtc_plat_mutex_unlock(&tx->mu);
}

XrtcRtpSender *xrtc_transceiver_sender(const XrtcRtpTransceiver *tx) {
    if (tx == NULL)
        return NULL;
    XrtcPlatMutex *mu = (XrtcPlatMutex *)&tx->mu;
    xrtc_plat_mutex_lock(mu);
    XrtcRtpSender *sender = tx->sender;
    xrtc_plat_mutex_unlock(mu);
    return sender;
}

const char *xrtc_transceiver_stream_id(const XrtcRtpTransceiver *tx) {
    return tx != NULL ? tx->stream_id : "";
}
