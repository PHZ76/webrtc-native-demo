// rtc_manager.c — viewer 注册表、广播与异步回收实现。

#include "rtc_manager.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "platform/plat_thread.h"
#include "util/log.h"

// 异步移除队列容量
#define RTC_MANAGER_REMOVE_QUEUE_CAP 32

typedef struct RtcViewerSlot {
    bool used;
    char vid[16];
    RtcSession *session;       // owned
    RtcManagerSendFn send_fn;
    void *send_user;
    void *state_ctx;            // owned：on_state trampoline 的堆 ctx
} RtcViewerSlot;

struct RtcManager {
    XrtcPlatMutex mu;            // 保护 slots
    RtcViewerSlot slots[RTC_MANAGER_MAX_VIEWERS];
    uint64_t viewer_seq;         // 递增分配 id
    // 异步移除线程与队列
    XrtcPlatMutex rm_mu;
    XrtcPlatCondVar rm_cv;
    char rm_queue[RTC_MANAGER_REMOVE_QUEUE_CAP][16];
    uint32_t rm_head;
    uint32_t rm_count;
    bool rm_running;
    XrtcPlatThread *rm_thread;
};

// ---- 会话回调 ----

static void viewer_on_ice(const char *json, void *user) {
    RtcViewerSlot *slot = (RtcViewerSlot *)user;
    if (slot->send_fn != NULL)
        slot->send_fn(json, slot->send_user);
}

static void manager_queue_remove(RtcManager *m, const char *vid) {
    xrtc_plat_mutex_lock(&m->rm_mu);
    if (m->rm_count < RTC_MANAGER_REMOVE_QUEUE_CAP) {
        const uint32_t tail = (m->rm_head + m->rm_count) %
                              RTC_MANAGER_REMOVE_QUEUE_CAP;
        snprintf(m->rm_queue[tail], sizeof(m->rm_queue[tail]), "%s", vid);
        ++m->rm_count;
    } else {
        XRTC_LOGW("[manager] remove queue full, drop %s", vid);
    }
    xrtc_plat_cv_signal(&m->rm_cv);
    xrtc_plat_mutex_unlock(&m->rm_mu);
}

// 仅在终态（FAILED/CLOSED）触发移除，DISCONNECTED 属于可自愈瞬态
static void viewer_on_state(RtcManager *m, const char *vid,
                            XrtcPeerConnectionState state) {
    if (state == XRTC_PC_FAILED || state == XRTC_PC_CLOSED)
        manager_queue_remove(m, vid);
}

typedef struct ViewerStateCtx {
    RtcManager *m;
    char vid[16];
} ViewerStateCtx;

static void viewer_state_trampoline(XrtcPeerConnectionState state,
                                    void *user) {
    ViewerStateCtx *ctx = (ViewerStateCtx *)user;
    viewer_on_state(ctx->m, ctx->vid, state);
}

// ---- 移除线程 ----

static void viewer_slot_clear(RtcManager *m, RtcViewerSlot *slot) {
    RtcSession *session = slot->session;
    void *ctx = slot->state_ctx;
    slot->used = false;
    slot->session = NULL;
    slot->send_fn = NULL;
    slot->send_user = NULL;
    slot->state_ctx = NULL;
    // 锁外销毁会话，避免与内部线程汇合产生死锁
    xrtc_plat_mutex_unlock(&m->mu);
    rtc_session_destroy(session);
    free(ctx);
    xrtc_plat_mutex_lock(&m->mu);
}

static void manager_remove_thread(void *user) {
    RtcManager *m = (RtcManager *)user;
    for (;;) {
        xrtc_plat_mutex_lock(&m->rm_mu);
        while (m->rm_count == 0 && m->rm_running)
            xrtc_plat_cv_wait(&m->rm_cv, &m->rm_mu);
        if (!m->rm_running && m->rm_count == 0) {
            xrtc_plat_mutex_unlock(&m->rm_mu);
            return;
        }
        char vid[16];
        snprintf(vid, sizeof(vid), "%s", m->rm_queue[m->rm_head]);
        m->rm_head = (m->rm_head + 1) % RTC_MANAGER_REMOVE_QUEUE_CAP;
        --m->rm_count;
        xrtc_plat_mutex_unlock(&m->rm_mu);
        rtc_manager_remove_viewer(m, vid);
    }
}

// ---- 公开接口 ----

RtcManager *rtc_manager_create(void) {
    RtcManager *m = (RtcManager *)calloc(1, sizeof(*m));
    if (m == NULL)
        return NULL;
    m->viewer_seq = 1;
    m->rm_running = true;
    xrtc_plat_mutex_init(&m->mu);
    xrtc_plat_mutex_init(&m->rm_mu);
    xrtc_plat_cv_init(&m->rm_cv);
    m->rm_thread = xrtc_plat_thread_create(manager_remove_thread, m);
    if (m->rm_thread == NULL) {
        xrtc_plat_cv_deinit(&m->rm_cv);
        xrtc_plat_mutex_deinit(&m->rm_mu);
        xrtc_plat_mutex_deinit(&m->mu);
        free(m);
        return NULL;
    }
    return m;
}

void rtc_manager_destroy(RtcManager *m) {
    if (m == NULL)
        return;
    // 先销毁所有活跃会话（此时不应再有回调触发）。
    xrtc_plat_mutex_lock(&m->mu);
    for (int i = 0; i < RTC_MANAGER_MAX_VIEWERS; ++i) {
        if (m->slots[i].used)
            viewer_slot_clear(m, &m->slots[i]);
    }
    xrtc_plat_mutex_unlock(&m->mu);
    // 停移除线程：置位 + 唤醒，排空退出。
    xrtc_plat_mutex_lock(&m->rm_mu);
    m->rm_running = false;
    xrtc_plat_cv_signal(&m->rm_cv);
    xrtc_plat_mutex_unlock(&m->rm_mu);
    xrtc_plat_thread_destroy(m->rm_thread);
    xrtc_plat_cv_deinit(&m->rm_cv);
    xrtc_plat_mutex_deinit(&m->rm_mu);
    xrtc_plat_mutex_deinit(&m->mu);
    free(m);
}

bool rtc_manager_add_viewer(RtcManager *m, RtcManagerSendFn send_fn,
                             void *send_user, const RtcSessionOpts *opts,
                             RtcManagerKeyframeFn kf_fn, void *kf_user,
                             char *vid_out, uint32_t vid_cap, char *offer_out,
                             uint32_t offer_cap) {
    if (!opts->send_video && !opts->send_audio) {
        XRTC_LOGE("[manager] no media; reject viewer");
        return false;
    }
    RtcViewerSlot *slot = NULL;
    char vid[16];
    xrtc_plat_mutex_lock(&m->mu);
    for (int i = 0; i < RTC_MANAGER_MAX_VIEWERS; ++i) {
        if (!m->slots[i].used) {
            slot = &m->slots[i];
            snprintf(vid, sizeof(vid), "%llu",
                     (unsigned long long)m->viewer_seq++);
            snprintf(slot->vid, sizeof(slot->vid), "%s", vid);
            break;
        }
    }
    xrtc_plat_mutex_unlock(&m->mu);
    if (slot == NULL) {
        XRTC_LOGE("[manager] viewer table full");
        return false;
    }

    RtcSession *session = rtc_session_create(opts);
    if (session == NULL) {
        XRTC_LOGE("[manager] session create failed");
        return false;
    }
    slot->session = session;
    slot->send_fn = send_fn;
    slot->send_user = send_user;
    rtc_session_set_on_ice(session, viewer_on_ice, slot);
    ViewerStateCtx *ctx = (ViewerStateCtx *)malloc(sizeof(*ctx));
    if (ctx == NULL) {
        rtc_session_destroy(session);
        slot->session = NULL;
        return false;
    }
    ctx->m = m;
    snprintf(ctx->vid, sizeof(ctx->vid), "%s", vid);
    rtc_session_set_on_state(session, viewer_state_trampoline, ctx);
    slot->send_fn = send_fn;
    slot->send_user = send_user;
    rtc_session_set_on_keyframe(session, kf_fn, kf_user);
    if (!rtc_rtc_session_create_offer(session, offer_out, offer_cap)) {
        XRTC_LOGE("[manager] offer failed for viewer %s", vid);
        rtc_session_destroy(session);
        free(ctx);
        slot->session = NULL;
        return false;
    }
    xrtc_plat_mutex_lock(&m->mu);
    slot->used = true;
    xrtc_plat_mutex_unlock(&m->mu);
    snprintf(vid_out, vid_cap, "%s", vid);
    XRTC_LOGI("[manager] viewer %s added", vid);
    return true;
}

bool rtc_manager_set_answer(RtcManager *m, const char *vid,
                             const char *sdp) {
    RtcViewerSlot *slot = NULL;
    xrtc_plat_mutex_lock(&m->mu);
    for (int i = 0; i < RTC_MANAGER_MAX_VIEWERS; ++i) {
        if (m->slots[i].used && strcmp(m->slots[i].vid, vid) == 0) {
            slot = &m->slots[i];
            break;
        }
    }
    xrtc_plat_mutex_unlock(&m->mu);
    if (slot == NULL) {
        XRTC_LOGW("[manager] set_answer: unknown viewer %s", vid);
        return false;
    }
    return rtc_session_apply_answer(slot->session, sdp);
}

void rtc_manager_add_ice(RtcManager *m, const char *vid,
                          const char *candidate_line) {
    RtcViewerSlot *slot = NULL;
    xrtc_plat_mutex_lock(&m->mu);
    for (int i = 0; i < RTC_MANAGER_MAX_VIEWERS; ++i) {
        if (m->slots[i].used && strcmp(m->slots[i].vid, vid) == 0) {
            slot = &m->slots[i];
            break;
        }
    }
    xrtc_plat_mutex_unlock(&m->mu);
    if (slot != NULL)
        rtc_session_add_ice(slot->session, candidate_line);
}

void rtc_manager_remove_viewer(RtcManager *m, const char *vid) {
    if (vid == NULL)
        return;
    xrtc_plat_mutex_lock(&m->mu);
    for (int i = 0; i < RTC_MANAGER_MAX_VIEWERS; ++i) {
        if (m->slots[i].used && strcmp(m->slots[i].vid, vid) == 0) {
            XRTC_LOGI("[manager] viewer %s removed", vid);
            viewer_slot_clear(m, &m->slots[i]);
            break;
        }
    }
    xrtc_plat_mutex_unlock(&m->mu);
}

void rtc_manager_push_video(RtcManager *m, const uint8_t *data,
                             uint32_t size, bool keyframe) {
    if (data == NULL || size == 0)
        return;
    XrtcFrame f;
    memset(&f, 0, sizeof(f));
    f.data = data;
    f.size = size;
    f.is_keyframe = keyframe;
    f.kind = XRTC_MEDIA_VIDEO;
    xrtc_plat_mutex_lock(&m->mu);
    for (int i = 0; i < RTC_MANAGER_MAX_VIEWERS; ++i) {
        if (m->slots[i].used) {
            XrtcMediaTrack *t = rtc_session_video_track(m->slots[i].session);
            if (t != NULL)
                (void)xrtc_track_write_frame(t, &f);
        }
    }
    xrtc_plat_mutex_unlock(&m->mu);
}

void rtc_manager_push_audio(RtcManager *m, const uint8_t *data,
                             uint32_t size, uint64_t duration_ms) {
    if (data == NULL || size == 0)
        return;
    XrtcFrame f;
    memset(&f, 0, sizeof(f));
    f.data = data;
    f.size = size;
    f.duration = duration_ms;
    f.kind = XRTC_MEDIA_AUDIO;
    xrtc_plat_mutex_lock(&m->mu);
    for (int i = 0; i < RTC_MANAGER_MAX_VIEWERS; ++i) {
        if (m->slots[i].used) {
            XrtcMediaTrack *t = rtc_session_audio_track(m->slots[i].session);
            if (t != NULL)
                (void)xrtc_track_write_frame(t, &f);
        }
    }
    xrtc_plat_mutex_unlock(&m->mu);
}

uint32_t rtc_manager_viewer_count(RtcManager *m) {
    uint32_t n = 0;
    xrtc_plat_mutex_lock(&m->mu);
    for (int i = 0; i < RTC_MANAGER_MAX_VIEWERS; ++i) {
        if (m->slots[i].used)
            ++n;
    }
    xrtc_plat_mutex_unlock(&m->mu);
    return n;
}

void rtc_manager_stats_snapshot(RtcManager *m, RtcSessionStats *out) {
    memset(out, 0, sizeof(*out));
    xrtc_plat_mutex_lock(&m->mu);
    for (int i = 0; i < RTC_MANAGER_MAX_VIEWERS; ++i) {
        if (m->slots[i].used) {
            RtcSessionStats st;
            rtc_session_stats_snapshot(m->slots[i].session, &st);
            out->inbound_video_frames += st.inbound_video_frames;
            out->inbound_video_bytes += st.inbound_video_bytes;
            out->inbound_audio_frames += st.inbound_audio_frames;
            out->inbound_audio_bytes += st.inbound_audio_bytes;
        }
    }
    xrtc_plat_mutex_unlock(&m->mu);
}
