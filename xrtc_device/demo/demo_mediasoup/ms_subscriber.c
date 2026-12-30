// ms_subscriber.c — mediasoup SFU 订阅管理器实现（见 ms_subscriber.h）。
// 所有已订阅 producer 共享一条接收 PC，任务携带 receive_epoch 快照，
// resetReceive/恢复后旧 epoch 任务自动丢弃；高优先级控制任务优先于普通订阅。

#include "ms_subscriber.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"

#include "platform/plat_thread.h"
#include "platform/plat_time.h"
#include "xrtc.h"

// 目录/会话容量与核心 XRTC_SDP_MAX_MEDIA=16 对齐；信令任务使用低频堆
// 分配链表，媒体热路径仍不分配。
#define MS_SUB_MAX_PRODUCERS 16
#define MS_SUB_MAX_SESSIONS 16
#define MS_SUB_MAX_WATCH 8
#define MS_SUB_RETRY_DELAY_MS 250u
#define MS_SUB_RECOVER_DELAY_MS 1000u

#define MS_ID_LEN 64 // producer/peer/consumer id（uuid 36 字符 + 余量）
#define MS_NAME_LEN 64
#define MS_MID_LEN 32
#define MS_SDP_CAP 65536u // 共享接收 PC 多 m-line answer 缓冲

// 便携字符串复制（C11 无 strdup；_strdup 是 MSVC 专有）。
static char *ms_strdup(const char *src) {
    if (src == NULL)
        src = "";
    const size_t n = strlen(src) + 1;
    char *out = (char *)malloc(n);
    if (out != NULL)
        memcpy(out, src, n);
    return out;
}

static void copy_str(char *dst, size_t cap, const char *src) {
    if (cap == 0)
        return;
    if (src == NULL)
        src = "";
    snprintf(dst, cap, "%s", src);
}

static void set_err(char *err, uint32_t err_cap, const char *msg) {
    if (err != NULL && err_cap > 0)
        snprintf(err, err_cap, "%s", msg);
}

// 目录条目（producer 元数据 + 订阅在途标记）。
typedef struct MsRemoteProducer {
    char producer_id[MS_ID_LEN];
    char kind[8]; // "audio" / "video"
    char peer_id[MS_ID_LEN];
    char name[MS_NAME_LEN];
} MsRemoteProducer;

typedef struct MsProducerEntry {
    bool used;
    bool inflight; // 已入队或订阅中，避免重复投递
    MsRemoteProducer info;
} MsProducerEntry;

// 已建立的订阅会话（按 producer_id / mid 查找）。
typedef struct MsProducerSession {
    bool used;
    char producer_id[MS_ID_LEN];
    char peer_id[MS_ID_LEN];
    char kind[8];
    char mid[MS_MID_LEN];
    char consumer_id[MS_ID_LEN];
    uint64_t frames;
    uint64_t bytes;
} MsProducerSession;

// 帧回调上下文：按 producer_id 稳定复用，避免会话槽复用后帧计错对象。
typedef struct MsFrameSink {
    MsSubscriber *sub; // borrowed，create 时写入
    bool used;
    bool retiring; // 等旧 track 解绑后回收，禁止提前复用
    char producer_id[MS_ID_LEN];
} MsFrameSink;

typedef enum MsReceiveTaskType {
    MS_TASK_SUBSCRIBE = 0, // 订阅目录内 producer
    MS_TASK_RENEGOTIATE,   // 服务端主动 offer 重协商
    MS_TASK_RESET_RECEIVE, // 服务端回收空接收槽（resetReceive:true）
    MS_TASK_RECOVER_RECEIVE, // 共享 PC 失败后的整体恢复
} MsReceiveTaskType;

typedef struct MsReceiveTask {
    MsReceiveTaskType type;
    uint64_t epoch; // 所有任务入队时的 receive_epoch
    uint64_t not_before_ms; // 失败退避；0 表示立即可执行
    char producer_id[MS_ID_LEN];
    char session_id[MS_ID_LEN];
    char *sdp_offer; // heap owned（subscriber 释放）
    struct MsReceiveTask *next;
} MsReceiveTask;

struct MsSubscriber {
    MsSignaling *sig; // borrowed（调用方持有）
    char self_peer_id[MS_ID_LEN];
    char self_name[MS_NAME_LEN];

    XrtcPlatMutex mu; // 保护目录/会话表/watch/帧计数/连接态快照
    MsProducerEntry directory[MS_SUB_MAX_PRODUCERS];
    MsProducerSession sessions[MS_SUB_MAX_SESSIONS];
    MsFrameSink frame_sinks[MS_SUB_MAX_PRODUCERS];
    char watch[MS_SUB_MAX_WATCH][MS_NAME_LEN];
    uint32_t watch_count;
    uint64_t closed_sessions_frames;

    // 共享接收 PC：仅 worker 线程创建/销毁。
    XrtcPeerConnection *receive_pc; // owned
    int receive_conn_state;         // mu 保护
    uint32_t receive_tx_count;      // mu 保护（仅统计展示）
    uint64_t receive_epoch;         // mu 保护（enqueue 读、worker 递增）

    // 优先级任务队列：恢复 > reset > 服务端重协商 > 普通订阅。
    // 信令低频路径使用堆节点，队列满不再丢弃控制事件。
    XrtcPlatMutex queue_mu;
    XrtcPlatCondVar queue_cv;
    MsReceiveTask *task_head;
    volatile bool worker_stop;
    XrtcPlatThread *worker;
};

// ---- 目录/会话辅助（须持 mu） ----

static MsProducerEntry *directory_find_locked(MsSubscriber *s,
                                              const char *producer_id) {
    for (uint32_t i = 0; i < MS_SUB_MAX_PRODUCERS; ++i) {
        if (s->directory[i].used &&
            strcmp(s->directory[i].info.producer_id, producer_id) == 0)
            return &s->directory[i];
    }
    return NULL;
}

static MsProducerEntry *directory_upsert_locked(MsSubscriber *s,
                                                const MsRemoteProducer *rp) {
    MsProducerEntry *free_slot = NULL;
    for (uint32_t i = 0; i < MS_SUB_MAX_PRODUCERS; ++i) {
        MsProducerEntry *e = &s->directory[i];
        if (e->used) {
            if (strcmp(e->info.producer_id, rp->producer_id) == 0)
                return e;
        } else if (free_slot == NULL) {
            free_slot = e;
        }
    }
    if (free_slot != NULL) {
        memset(free_slot, 0, sizeof(*free_slot));
        free_slot->used = true;
        free_slot->info = *rp;
    }
    return free_slot;
}

static bool watched_locked(const MsSubscriber *s, const char *name) {
    if (s->watch_count == 0)
        return true; // 空 watch = 订阅全部
    for (uint32_t i = 0; i < s->watch_count; ++i) {
        if (strcmp(s->watch[i], name) == 0)
            return true;
    }
    return false;
}

static MsProducerSession *session_find_by_pid_locked(MsSubscriber *s,
                                                     const char *producer_id) {
    for (uint32_t i = 0; i < MS_SUB_MAX_SESSIONS; ++i) {
        MsProducerSession *sess = &s->sessions[i];
        if (sess->used && strcmp(sess->producer_id, producer_id) == 0)
            return sess;
    }
    return NULL;
}

static MsProducerSession *session_find_by_mid_locked(MsSubscriber *s,
                                                     const char *mid) {
    for (uint32_t i = 0; i < MS_SUB_MAX_SESSIONS; ++i) {
        MsProducerSession *sess = &s->sessions[i];
        if (sess->used && strcmp(sess->mid, mid) == 0)
            return sess;
    }
    return NULL;
}

static MsProducerSession *session_alloc_locked(MsSubscriber *s) {
    for (uint32_t i = 0; i < MS_SUB_MAX_SESSIONS; ++i) {
        if (!s->sessions[i].used)
            return &s->sessions[i];
    }
    return NULL;
}

static uint32_t session_count_locked(const MsSubscriber *s) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < MS_SUB_MAX_SESSIONS; ++i) {
        if (s->sessions[i].used)
            ++n;
    }
    return n;
}

static MsFrameSink *sink_find_or_alloc_locked(MsSubscriber *s,
                                              const char *producer_id) {
    MsFrameSink *free_slot = NULL;
    for (uint32_t i = 0; i < MS_SUB_MAX_PRODUCERS; ++i) {
        MsFrameSink *sink = &s->frame_sinks[i];
        if (sink->used) {
            if (!sink->retiring &&
                strcmp(sink->producer_id, producer_id) == 0) {
                return sink;
            }
        } else if (free_slot == NULL) {
            free_slot = sink;
        }
    }
    if (free_slot != NULL) {
        free_slot->used = true;
        free_slot->retiring = false;
        free_slot->sub = s;
        copy_str(free_slot->producer_id, sizeof(free_slot->producer_id),
                 producer_id);
    }
    return free_slot;
}

static void sink_retire_locked(MsSubscriber *s, const char *producer_id) {
    for (uint32_t i = 0; i < MS_SUB_MAX_PRODUCERS; ++i) {
        MsFrameSink *sink = &s->frame_sinks[i];
        if (sink->used && strcmp(sink->producer_id, producer_id) == 0) {
            sink->retiring = true;
            return;
        }
    }
}

// 旧 track 已在重协商或 PC 销毁时解绑后调用。retiring 期间即使旧帧
// 仍在用户队列中，也不能把 sink 复用给新 producer。
static void reclaim_retired_sinks(MsSubscriber *s) {
    xrtc_plat_mutex_lock(&s->mu);
    for (uint32_t i = 0; i < MS_SUB_MAX_PRODUCERS; ++i) {
        MsFrameSink *sink = &s->frame_sinks[i];
        if (sink->used && sink->retiring &&
            session_find_by_pid_locked(s, sink->producer_id) == NULL) {
            sink->used = false;
            sink->retiring = false;
            sink->producer_id[0] = '\0';
        }
    }
    xrtc_plat_mutex_unlock(&s->mu);
}

static void clear_frame_sinks_locked(MsSubscriber *s) {
    for (uint32_t i = 0; i < MS_SUB_MAX_PRODUCERS; ++i) {
        s->frame_sinks[i].used = false;
        s->frame_sinks[i].retiring = false;
        s->frame_sinks[i].producer_id[0] = '\0';
    }
}

static bool is_self(const MsSubscriber *s, const MsRemoteProducer *rp) {
    if (s->self_peer_id[0] != '\0' &&
        strcmp(rp->peer_id, s->self_peer_id) == 0)
        return true;
    if (s->self_name[0] != '\0' && strcmp(rp->name, s->self_name) == 0)
        return true;
    return false;
}

static void clear_inflight(MsSubscriber *s, const char *producer_id) {
    xrtc_plat_mutex_lock(&s->mu);
    MsProducerEntry *e = directory_find_locked(s, producer_id);
    if (e != NULL)
        e->inflight = false;
    xrtc_plat_mutex_unlock(&s->mu);
}

static void erase_directory_entry(MsSubscriber *s, const char *producer_id) {
    xrtc_plat_mutex_lock(&s->mu);
    MsProducerEntry *e = directory_find_locked(s, producer_id);
    if (e != NULL) {
        memset(e, 0, sizeof(*e));
    }
    xrtc_plat_mutex_unlock(&s->mu);
}

// ---- 任务队列 ----

static int task_priority(MsReceiveTaskType type) {
    switch (type) {
    case MS_TASK_RECOVER_RECEIVE:
        return 0;
    case MS_TASK_RESET_RECEIVE:
        return 1;
    case MS_TASK_RENEGOTIATE:
        return 2;
    case MS_TASK_SUBSCRIBE:
    default:
        return 3;
    }
}

static void task_free(MsReceiveTask *task) {
    if (task == NULL)
        return;
    free(task->sdp_offer);
    task->sdp_offer = NULL;
    free(task);
}

// 成功返回 true 并接管 task->sdp_offer；失败时释放 sdp_offer 并返回 false。
// 同优先级保持 FIFO，高优先级插入普通订阅之前。
static bool task_push(MsSubscriber *s, const MsReceiveTask *task) {
    MsReceiveTask *node = (MsReceiveTask *)malloc(sizeof(*node));
    if (node == NULL) {
        free(task->sdp_offer);
        return false;
    }
    *node = *task;
    node->next = NULL;
    xrtc_plat_mutex_lock(&s->queue_mu);
    if (s->worker_stop) {
        xrtc_plat_mutex_unlock(&s->queue_mu);
        task_free(node);
        return false;
    }
    MsReceiveTask **link = &s->task_head;
    while (*link != NULL &&
           task_priority((*link)->type) <= task_priority(task->type)) {
        link = &(*link)->next;
    }
    node->next = *link;
    *link = node;
    xrtc_plat_cv_signal(&s->queue_cv);
    xrtc_plat_mutex_unlock(&s->queue_mu);
    return true;
}

static bool task_requeue_delayed(MsSubscriber *s, MsReceiveTask *task,
                                 uint32_t delay_ms) {
    MsReceiveTask copy = *task;
    copy.not_before_ms = xrtc_plat_time_ms() + delay_ms;
    copy.next = NULL;
    // 无论入队成功或失败，SDP 所有权都转交新节点/由 task_push 回收。
    task->sdp_offer = NULL;
    return task_push(s, &copy);
}

static bool task_is_stale(MsSubscriber *s, const MsReceiveTask *task) {
    xrtc_plat_mutex_lock(&s->mu);
    const bool stale = task->epoch != s->receive_epoch;
    xrtc_plat_mutex_unlock(&s->mu);
    return stale;
}

static void enqueue_subscribe(MsSubscriber *s, const MsRemoteProducer *rp) {
    MsReceiveTask task;
    memset(&task, 0, sizeof(task));
    task.type = MS_TASK_SUBSCRIBE;
    copy_str(task.producer_id, sizeof(task.producer_id), rp->producer_id);

    xrtc_plat_mutex_lock(&s->mu);
    MsProducerEntry *e = directory_find_locked(s, rp->producer_id);
    if (e == NULL) {
        xrtc_plat_mutex_unlock(&s->mu);
        return;
    }
    if (e->inflight ||
        session_find_by_pid_locked(s, rp->producer_id) != NULL) {
        xrtc_plat_mutex_unlock(&s->mu);
        return; // 已入队或已订阅
    }
    e->inflight = true;
    task.epoch = s->receive_epoch;
    xrtc_plat_mutex_unlock(&s->mu);

    if (!task_push(s, &task)) {
        clear_inflight(s, rp->producer_id);
        fprintf(stderr, "[sub] cannot enqueue subscribe %s\n", rp->producer_id);
    }
}

// 解析服务端重协商载荷（renegotiate 通知、closeConsumer 响应等）并入队。
// 仅解析 JSON 与入队，不发起信令请求，可在 ws 读线程调用。
static void enqueue_renegotiation(MsSubscriber *s, const char *data_json) {
    if (data_json == NULL)
        return;
    cJSON *d = cJSON_Parse(data_json);
    if (d == NULL || !cJSON_IsObject(d)) {
        cJSON_Delete(d);
        return;
    }
    MsReceiveTask task;
    memset(&task, 0, sizeof(task));
    xrtc_plat_mutex_lock(&s->mu);
    task.epoch = s->receive_epoch;
    xrtc_plat_mutex_unlock(&s->mu);

    const cJSON *reset = cJSON_GetObjectItemCaseSensitive(d, "resetReceive");
    if (cJSON_IsTrue(reset)) {
        task.type = MS_TASK_RESET_RECEIVE;
    } else {
        const cJSON *sid = cJSON_GetObjectItemCaseSensitive(d, "sessionId");
        const cJSON *offer = cJSON_GetObjectItemCaseSensitive(d, "sdpOffer");
        if (!cJSON_IsString(sid) || !cJSON_IsString(offer)) {
            cJSON_Delete(d);
            return;
        }
        task.type = MS_TASK_RENEGOTIATE;
        copy_str(task.session_id, sizeof(task.session_id), sid->valuestring);
        task.sdp_offer = ms_strdup(offer->valuestring);
        if (task.sdp_offer == NULL) {
            cJSON_Delete(d);
            return;
        }
    }
    cJSON_Delete(d);
    if (!task_push(s, &task))
        fprintf(stderr, "[sub] cannot enqueue renegotiate\n");
}

static void enqueue_recovery(MsSubscriber *s) {
    MsReceiveTask task;
    memset(&task, 0, sizeof(task));
    task.type = MS_TASK_RECOVER_RECEIVE;
    xrtc_plat_mutex_lock(&s->mu);
    task.epoch = s->receive_epoch;
    xrtc_plat_mutex_unlock(&s->mu);
    if (!task_push(s, &task))
        fprintf(stderr, "[sub] cannot enqueue recovery\n");
}

// ---- 共享接收 PC 操作（仅 worker 线程） ----

static void destroy_receive_pc(MsSubscriber *s) {
    XrtcPeerConnection *pc = s->receive_pc;
    s->receive_pc = NULL;
    xrtc_plat_mutex_lock(&s->mu);
    s->receive_conn_state = (int)XRTC_PC_CLOSED;
    s->receive_tx_count = 0;
    xrtc_plat_mutex_unlock(&s->mu);
    if (pc != NULL) {
        xrtc_pc_destroy(pc);
        fprintf(stderr, "[sub] shared receive pc destroyed\n");
    }
    // pc_destroy 已停止 ICE 并排空用户队列，旧 track 不会再回调。
    xrtc_plat_mutex_lock(&s->mu);
    clear_frame_sinks_locked(s);
    xrtc_plat_mutex_unlock(&s->mu);
}

static void refresh_tx_count(MsSubscriber *s) {
    XrtcPeerConnection *pc = s->receive_pc;
    if (pc == NULL)
        return;
    const uint32_t n = xrtc_pc_get_transceivers(pc, NULL, 0);
    xrtc_plat_mutex_lock(&s->mu);
    s->receive_tx_count = n;
    xrtc_plat_mutex_unlock(&s->mu);
}

// ---- 共享接收 PC 回调 ----

static void sub_on_frame(const XrtcFrame *frame, void *user) {
    MsFrameSink *sink = (MsFrameSink *)user;
    if (sink == NULL || sink->sub == NULL || frame == NULL)
        return;
    MsSubscriber *s = sink->sub;
    // 帧回调在 ICE I/O 线程触发（可能持核心 rx_mu），此处只做计数。
    // 锁序：核心 rx_mu -> s->mu；业务侧持 s->mu 时不调用核心 PC 接口。
    xrtc_plat_mutex_lock(&s->mu);
    MsProducerSession *sess = session_find_by_pid_locked(s, sink->producer_id);
    if (sess != NULL) {
        sess->frames++;
        sess->bytes += frame->size;
    }
    xrtc_plat_mutex_unlock(&s->mu);
}

static void sub_on_track(XrtcRtpTransceiver *tx, void *user) {
    MsSubscriber *s = (MsSubscriber *)user;
    if (s == NULL || tx == NULL)
        return;
    const char *mid = xrtc_transceiver_mid(tx);
    if (mid == NULL)
        mid = "";

    char producer_id[MS_ID_LEN] = {0};
    bool found = false;
    MsFrameSink *sink = NULL;
    xrtc_plat_mutex_lock(&s->mu);
    MsProducerSession *sess = session_find_by_mid_locked(s, mid);
    if (sess != NULL) {
        copy_str(producer_id, sizeof(producer_id), sess->producer_id);
        sink = sink_find_or_alloc_locked(s, producer_id);
        found = true;
    }
    xrtc_plat_mutex_unlock(&s->mu);
    if (!found || sink == NULL) {
        fprintf(stderr, "[sub] on_track mid=%s has no matching session\n", mid);
        return;
    }
    XrtcMediaTrack *remote = xrtc_transceiver_remote_track_ref(tx);
    if (remote == NULL) {
        fprintf(stderr, "[sub] on_track mid=%s producer=%s remote track null\n",
                mid, producer_id);
        return;
    }
    xrtc_track_on_frame(remote, sub_on_frame, sink);
    xrtc_track_unref(remote);
    fprintf(stderr, "[sub] remote track mid=%s producer=%s\n", mid,
            producer_id);
}

static void sub_on_conn_state(XrtcPeerConnectionState state, void *user) {
    MsSubscriber *s = (MsSubscriber *)user;
    if (s == NULL)
        return;
    xrtc_plat_mutex_lock(&s->mu);
    s->receive_conn_state = (int)state;
    xrtc_plat_mutex_unlock(&s->mu);
    fprintf(stderr, "[sub] shared receive pc state=%d\n", (int)state);
    if (state == XRTC_PC_FAILED) {
        enqueue_recovery(s);
    }
}

// ---- 业务操作（worker 线程） ----

static void drop_session(MsSubscriber *s, const char *producer_id,
                         bool notify_server);

typedef enum MsSubscribeResult {
    MS_SUBSCRIBE_OK = 0,
    MS_SUBSCRIBE_GONE,
    MS_SUBSCRIBE_RETRY,
    MS_SUBSCRIBE_NEED_RECOVERY,
} MsSubscribeResult;

// 完成 subscribe → setRemote(offer) → createAnswer → setLocal(answer) →
// subscribeAnswer。pending 冲突交给队列延迟重试，不能在 worker 内自旋，
// 否则排在后面的重协商 Answer 永远无法解除服务端 pending。
static bool start_session(MsSubscriber *s, const MsRemoteProducer *rp,
                          MsSubscribeResult *result) {
    *result = MS_SUBSCRIBE_NEED_RECOVERY;
    char err[256];
    err[0] = '\0';

    char *sub_raw = NULL;
    {
        cJSON *body = cJSON_CreateObject();
        if (body == NULL) {
            fprintf(stderr, "[sub] subscribe oom for %s\n", rp->producer_id);
            *result = MS_SUBSCRIBE_RETRY;
            return false;
        }
        cJSON_AddStringToObject(body, "producerId", rp->producer_id);
        sub_raw = cJSON_PrintUnformatted(body);
        cJSON_Delete(body);
        if (sub_raw == NULL) {
            fprintf(stderr, "[sub] subscribe json failed for %s\n",
                    rp->producer_id);
            *result = MS_SUBSCRIBE_RETRY;
            return false;
        }
    }

    char *sub_resp = NULL;
    const bool subscribed =
        ms_signaling_request(s->sig, "subscribe", sub_raw, &sub_resp, err,
                             sizeof(err), 30000);
    free(sub_raw);
    if (!subscribed) {
        fprintf(stderr, "[sub] subscribe failed for %s: %s\n",
                rp->producer_id, err);
        free(sub_resp);
        if (strstr(err, "unknown producerId") != NULL) {
            *result = MS_SUBSCRIBE_GONE;
        } else if (strstr(err, "producer already subscribed") != NULL) {
            *result = MS_SUBSCRIBE_NEED_RECOVERY;
        } else if (strstr(err, "another subscription is being negotiated") !=
                       NULL ||
                   strstr(err, "request timeout") != NULL ||
                   strstr(err, "signaling") != NULL ||
                   strstr(err, "websocket") != NULL ||
                   strstr(err, "too many pending requests") != NULL) {
            // pending 409 和临时信令错误保留订阅意愿；队列中的服务端
            // Offer 会先于本任务的下次执行完成。
            *result = MS_SUBSCRIBE_RETRY;
        } else {
            // 能力不匹配、参数错误等永久性失败不能触发无限重建。
            *result = MS_SUBSCRIBE_GONE;
        }
        return false;
    }

    char session_id[MS_ID_LEN] = {0};
    char mid[MS_MID_LEN] = {0};
    char *sdp_offer = NULL;
    {
        cJSON *doc = cJSON_Parse(sub_resp);
        if (doc != NULL && cJSON_IsObject(doc)) {
            const cJSON *sid = cJSON_GetObjectItemCaseSensitive(doc, "sessionId");
            const cJSON *offer =
                cJSON_GetObjectItemCaseSensitive(doc, "sdpOffer");
            const cJSON *mid_item = cJSON_GetObjectItemCaseSensitive(doc, "mid");
            if (cJSON_IsString(sid))
                copy_str(session_id, sizeof(session_id), sid->valuestring);
            if (cJSON_IsString(offer))
                sdp_offer = ms_strdup(offer->valuestring);
            if (cJSON_IsString(mid_item))
                copy_str(mid, sizeof(mid), mid_item->valuestring);
        }
        cJSON_Delete(doc);
    }
    free(sub_resp);
    if (session_id[0] == '\0' || sdp_offer == NULL || sdp_offer[0] == '\0' ||
        mid[0] == '\0') {
        fprintf(stderr, "[sub] subscribe response missing fields\n");
        free(sdp_offer);
        return false;
    }

    // 先登记 session（mid → producer），后续 on_track 才能按 mid 找到它。
    xrtc_plat_mutex_lock(&s->mu);
    MsProducerSession *sess = session_alloc_locked(s);
    if (sess != NULL) {
        memset(sess, 0, sizeof(*sess));
        sess->used = true;
        copy_str(sess->producer_id, sizeof(sess->producer_id),
                 rp->producer_id);
        copy_str(sess->peer_id, sizeof(sess->peer_id), rp->peer_id);
        copy_str(sess->kind, sizeof(sess->kind), rp->kind);
        copy_str(sess->mid, sizeof(sess->mid), mid);
    }
    xrtc_plat_mutex_unlock(&s->mu);
    if (sess == NULL) {
        fprintf(stderr, "[sub] session table full, drop %s\n",
                rp->producer_id);
        free(sdp_offer);
        return false;
    }

    if (s->receive_pc == NULL) {
        XrtcPeerConnection *pc = xrtc_pc_create(NULL);
        if (pc == NULL) {
            fprintf(stderr, "[sub] create shared receive pc failed\n");
            free(sdp_offer);
            xrtc_plat_mutex_lock(&s->mu);
            MsProducerSession *old =
                session_find_by_pid_locked(s, rp->producer_id);
            if (old != NULL)
                memset(old, 0, sizeof(*old));
            xrtc_plat_mutex_unlock(&s->mu);
            return false;
        }
        s->receive_pc = pc;
        xrtc_pc_on_connection_state(pc, sub_on_conn_state, s);
        xrtc_pc_on_track(pc, sub_on_track, s);
        xrtc_plat_mutex_lock(&s->mu);
        s->receive_conn_state = (int)XRTC_PC_NEW;
        s->receive_tx_count = 0;
        xrtc_plat_mutex_unlock(&s->mu);
        fprintf(stderr, "[sub] created shared receive pc\n");
    }
    XrtcPeerConnection *pc = s->receive_pc;

    const bool remote_ok =
        xrtc_pc_set_remote_description(pc, XRTC_SDP_OFFER, sdp_offer);
    free(sdp_offer);
    if (!remote_ok) {
        fprintf(stderr, "[sub] setRemoteDescription(offer) failed\n");
        drop_session(s, rp->producer_id, false);
        return false;
    }

    char *answer = (char *)malloc(MS_SDP_CAP);
    if (answer == NULL) {
        fprintf(stderr, "[sub] answer buffer oom\n");
        drop_session(s, rp->producer_id, false);
        return false;
    }
    if (!xrtc_pc_create_answer(pc, answer, MS_SDP_CAP)) {
        fprintf(stderr, "[sub] createAnswer failed\n");
        free(answer);
        drop_session(s, rp->producer_id, false);
        return false;
    }
    if (!xrtc_pc_set_local_description(pc, XRTC_SDP_ANSWER, answer)) {
        fprintf(stderr, "[sub] setLocalDescription(answer) failed\n");
        free(answer);
        drop_session(s, rp->producer_id, false);
        return false;
    }

    // subscribeAnswer：携带 sessionId + sdpAnswer，返回 consumerId。
    char *ans_resp = NULL;
    {
        cJSON *body = cJSON_CreateObject();
        bool ok = false;
        if (body != NULL) {
            cJSON_AddStringToObject(body, "sessionId", session_id);
            cJSON_AddStringToObject(body, "sdpAnswer", answer);
            char *raw = cJSON_PrintUnformatted(body);
            cJSON_Delete(body);
            if (raw != NULL) {
                err[0] = '\0';
                ok = ms_signaling_request(s->sig, "subscribeAnswer", raw,
                                          &ans_resp, err, sizeof(err), 30000);
                free(raw);
            }
        }
        free(answer);
        if (!ok) {
            fprintf(stderr, "[sub] subscribeAnswer failed: %s\n", err);
            free(ans_resp);
            drop_session(s, rp->producer_id, false);
            return false;
        }
    }

    char consumer_id[MS_ID_LEN] = {0};
    {
        cJSON *doc = cJSON_Parse(ans_resp);
        const cJSON *cid =
            doc != NULL ? cJSON_GetObjectItemCaseSensitive(doc, "consumerId")
                        : NULL;
        if (cJSON_IsString(cid)) {
            copy_str(consumer_id, sizeof(consumer_id), cid->valuestring);
        }
        cJSON_Delete(doc);
    }
    free(ans_resp);
    if (consumer_id[0] == '\0') {
        fprintf(stderr, "[sub] subscribeAnswer missing consumerId\n");
        drop_session(s, rp->producer_id, false);
        return false;
    }
    xrtc_plat_mutex_lock(&s->mu);
    MsProducerSession *cur = session_find_by_pid_locked(s, rp->producer_id);
    if (cur != NULL) {
        copy_str(cur->consumer_id, sizeof(cur->consumer_id), consumer_id);
    }
    xrtc_plat_mutex_unlock(&s->mu);

    refresh_tx_count(s);
    fprintf(stderr, "[sub] subscribed %s producer=%s name=%s mid=%s\n",
            rp->kind, rp->producer_id, rp->name, mid);
    *result = MS_SUBSCRIBE_OK;
    return true;
}

static void reset_local_receive(MsSubscriber *s);

// 服务端重协商/resetReceive；epoch 过期丢弃。失败返回 false 由 worker 触发
// 整体恢复。
static bool complete_renegotiation(MsSubscriber *s, const MsReceiveTask *task) {
    uint64_t epoch;
    xrtc_plat_mutex_lock(&s->mu);
    epoch = s->receive_epoch;
    xrtc_plat_mutex_unlock(&s->mu);
    if (task->epoch != epoch) {
        fprintf(stderr, "[sub] discard stale receive task\n");
        return true;
    }
    if (task->type == MS_TASK_RESET_RECEIVE) {
        reset_local_receive(s);
        fprintf(stderr, "[sub] receive reset by server\n");
        return true;
    }

    XrtcPeerConnection *pc = s->receive_pc;
    if (pc == NULL || task->sdp_offer == NULL) {
        return false;
    }
    if (!xrtc_pc_set_remote_description(pc, XRTC_SDP_OFFER,
                                        task->sdp_offer)) {
        fprintf(stderr, "[sub] renegotiation setRemote(offer) failed\n");
        return false;
    }
    // inactive Offer 已解绑旧 track，此时才允许回收其帧回调上下文。
    reclaim_retired_sinks(s);
    char *answer = (char *)malloc(MS_SDP_CAP);
    if (answer == NULL) {
        fprintf(stderr, "[sub] renegotiation answer oom\n");
        return false;
    }
    if (!xrtc_pc_create_answer(pc, answer, MS_SDP_CAP)) {
        fprintf(stderr, "[sub] renegotiation createAnswer failed\n");
        free(answer);
        return false;
    }
    if (!xrtc_pc_set_local_description(pc, XRTC_SDP_ANSWER, answer)) {
        fprintf(stderr, "[sub] renegotiation setLocal(answer) failed\n");
        free(answer);
        return false;
    }

    char err[256];
    err[0] = '\0';
    bool ok = false;
    {
        cJSON *body = cJSON_CreateObject();
        if (body != NULL) {
            cJSON_AddStringToObject(body, "sessionId", task->session_id);
            cJSON_AddStringToObject(body, "sdpAnswer", answer);
            char *raw = cJSON_PrintUnformatted(body);
            cJSON_Delete(body);
            if (raw != NULL) {
                ok = ms_signaling_request(s->sig, "subscribeAnswer", raw, NULL,
                                          err, sizeof(err), 30000);
                free(raw);
            }
        }
    }
    free(answer);
    if (!ok) {
        fprintf(stderr, "[sub] renegotiation subscribeAnswer failed: %s\n",
                err);
        return false;
    }
    refresh_tx_count(s);
    return true;
}

// 服务端接收状态已经清空后，同步清理本地 PC/session，并按当前目录重建
// 期望订阅。epoch 递增使恢复前排队的所有任务统一失效。
static void reset_local_receive(MsSubscriber *s) {
    xrtc_plat_mutex_lock(&s->mu);
    s->receive_epoch++;
    xrtc_plat_mutex_unlock(&s->mu);
    destroy_receive_pc(s);

    MsRemoteProducer to_sub[MS_SUB_MAX_PRODUCERS];
    uint32_t to_sub_count = 0;
    xrtc_plat_mutex_lock(&s->mu);
    for (uint32_t i = 0; i < MS_SUB_MAX_SESSIONS; ++i) {
        MsProducerSession *sess = &s->sessions[i];
        if (!sess->used)
            continue;
        s->closed_sessions_frames += sess->frames;
        memset(sess, 0, sizeof(*sess));
    }
    for (uint32_t i = 0; i < MS_SUB_MAX_PRODUCERS; ++i) {
        MsProducerEntry *e = &s->directory[i];
        if (!e->used)
            continue;
        e->inflight = false;
        if (watched_locked(s, e->info.name) &&
            to_sub_count < MS_SUB_MAX_PRODUCERS) {
            to_sub[to_sub_count++] = e->info;
        }
    }
    xrtc_plat_mutex_unlock(&s->mu);

    for (uint32_t i = 0; i < to_sub_count; ++i)
        enqueue_subscribe(s, &to_sub[i]);
    // 无效 SDP 等永久性本地错误也可能触发恢复；重订统一退避，避免
    // reset → 立即失败 → 再次 reset 的紧密循环。
    const uint64_t retry_at = xrtc_plat_time_ms() + MS_SUB_RECOVER_DELAY_MS;
    xrtc_plat_mutex_lock(&s->queue_mu);
    for (MsReceiveTask *task = s->task_head; task != NULL; task = task->next) {
        if (task->type == MS_TASK_SUBSCRIBE && task->not_before_ms == 0)
            task->not_before_ms = retry_at;
    }
    xrtc_plat_mutex_unlock(&s->queue_mu);
    fprintf(stderr, "[sub] receive reset restarted %u subscriptions\n",
            to_sub_count);
}

static bool recover_receive(MsSubscriber *s) {
    char err[256];
    err[0] = '\0';
    if (!ms_signaling_request(s->sig, "resetReceive", "{}", NULL, err,
                              sizeof(err), 10000)) {
        fprintf(stderr, "[sub] resetReceive failed: %s\n", err);
        return false;
    }
    reset_local_receive(s);
    return true;
}

static void drop_session(MsSubscriber *s, const char *producer_id,
                         bool notify_server) {
    char consumer_id[MS_ID_LEN] = {0};
    xrtc_plat_mutex_lock(&s->mu);
    MsProducerEntry *e = directory_find_locked(s, producer_id);
    if (e != NULL)
        e->inflight = false;
    MsProducerSession *sess = session_find_by_pid_locked(s, producer_id);
    if (sess != NULL) {
        s->closed_sessions_frames += sess->frames;
        copy_str(consumer_id, sizeof(consumer_id), sess->consumer_id);
        sink_retire_locked(s, producer_id);
        memset(sess, 0, sizeof(*sess));
    }
    xrtc_plat_mutex_unlock(&s->mu);

    if (notify_server && consumer_id[0] != '\0') {
        cJSON *body = cJSON_CreateObject();
        if (body == NULL)
            return;
        cJSON_AddStringToObject(body, "consumerId", consumer_id);
        char *raw = cJSON_PrintUnformatted(body);
        cJSON_Delete(body);
        if (raw == NULL)
            return;
        char *resp = NULL;
        char err[256];
        err[0] = '\0';
        const bool ok = ms_signaling_request(s->sig, "closeConsumer", raw,
                                             &resp, err, sizeof(err), 10000);
        free(raw);
        if (!ok) {
            fprintf(stderr, "[sub] closeConsumer failed: %s\n", err);
        }
        if (resp != NULL && resp[0] != '\0') {
            enqueue_renegotiation(s, resp);
        }
        free(resp);
    }
}

// ---- 工作线程 ----

static void schedule_recovery_retry(MsSubscriber *s) {
    MsReceiveTask task;
    memset(&task, 0, sizeof(task));
    task.type = MS_TASK_RECOVER_RECEIVE;
    xrtc_plat_mutex_lock(&s->mu);
    task.epoch = s->receive_epoch;
    xrtc_plat_mutex_unlock(&s->mu);
    if (!task_requeue_delayed(s, &task, MS_SUB_RECOVER_DELAY_MS))
        fprintf(stderr, "[sub] cannot schedule recovery retry\n");
}

static void worker_loop(void *user) {
    MsSubscriber *s = (MsSubscriber *)user;
    for (;;) {
        xrtc_plat_mutex_lock(&s->queue_mu);
        while (!s->worker_stop && s->task_head == NULL)
            xrtc_plat_cv_wait(&s->queue_cv, &s->queue_mu);
        if (s->worker_stop) {
            xrtc_plat_mutex_unlock(&s->queue_mu);
            break;
        }
        const uint64_t now = xrtc_plat_time_ms();
        if (s->task_head->not_before_ms > now) {
            xrtc_plat_cv_wait_timeout(&s->queue_cv, &s->queue_mu,
                                      (uint32_t)(s->task_head->not_before_ms - now));
            xrtc_plat_mutex_unlock(&s->queue_mu);
            continue;
        }
        MsReceiveTask *task = s->task_head;
        s->task_head = task->next;
        task->next = NULL;
        xrtc_plat_mutex_unlock(&s->queue_mu);

        if (task_is_stale(s, task)) {
            task_free(task);
            continue;
        }

        if (task->type == MS_TASK_RECOVER_RECEIVE) {
            if (!recover_receive(s) &&
                !task_requeue_delayed(s, task, MS_SUB_RECOVER_DELAY_MS)) {
                fprintf(stderr, "[sub] cannot retry receive recovery\n");
            }
            task_free(task);
            continue;
        }
        if (task->type != MS_TASK_SUBSCRIBE) {
            if (!complete_renegotiation(s, task) && !recover_receive(s))
                schedule_recovery_retry(s);
            task_free(task);
            continue;
        }

        // 从目录取最新信息；目录消失或已有 session 的旧任务直接跳过。
        MsRemoteProducer rp;
        memset(&rp, 0, sizeof(rp));
        bool found = false;
        bool already_subscribed = false;
        xrtc_plat_mutex_lock(&s->mu);
        MsProducerEntry *e = directory_find_locked(s, task->producer_id);
        if (e != NULL) {
            rp = e->info;
            found = true;
            already_subscribed =
                session_find_by_pid_locked(s, task->producer_id) != NULL;
        }
        xrtc_plat_mutex_unlock(&s->mu);
        if (!found) {
            clear_inflight(s, task->producer_id);
            task_free(task);
            continue;
        }
        if (already_subscribed) {
            task_free(task);
            continue;
        }

        MsSubscribeResult result = MS_SUBSCRIBE_NEED_RECOVERY;
        if (start_session(s, &rp, &result)) {
            task_free(task);
            continue;
        }
        if (result == MS_SUBSCRIBE_GONE) {
            erase_directory_entry(s, rp.producer_id);
            clear_inflight(s, rp.producer_id);
        } else if (result == MS_SUBSCRIBE_RETRY) {
            if (!task_requeue_delayed(s, task, MS_SUB_RETRY_DELAY_MS)) {
                clear_inflight(s, rp.producer_id);
                fprintf(stderr, "[sub] cannot retry subscribe %s\n",
                        rp.producer_id);
            }
        } else if (!recover_receive(s)) {
            schedule_recovery_retry(s);
        }
        task_free(task);
    }
}

// ---- 通知回调（ws 读线程；仅解析入队，禁止发请求） ----

static void parse_producer_json(const cJSON *d, const char *producer_id,
                                MsRemoteProducer *rp) {
    memset(rp, 0, sizeof(*rp));
    copy_str(rp->producer_id, sizeof(rp->producer_id), producer_id);
    const cJSON *kind = cJSON_GetObjectItemCaseSensitive(d, "kind");
    copy_str(rp->kind, sizeof(rp->kind),
             cJSON_IsString(kind) ? kind->valuestring : "video");
    const cJSON *peer = cJSON_GetObjectItemCaseSensitive(d, "peerId");
    if (cJSON_IsString(peer))
        copy_str(rp->peer_id, sizeof(rp->peer_id), peer->valuestring);
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(d, "name");
    if (cJSON_IsString(name))
        copy_str(rp->name, sizeof(rp->name), name->valuestring);
}

static void sub_on_notification(const char *event, const char *data_json,
                                void *user) {
    MsSubscriber *s = (MsSubscriber *)user;
    if (s == NULL || event == NULL)
        return;
    fprintf(stderr, "[sub] notify event=%s raw=%s\n", event,
            data_json != NULL ? data_json : "");

    if (strcmp(event, "renegotiate") == 0) {
        enqueue_renegotiation(s, data_json);
        return;
    }

    cJSON *d = (data_json != NULL) ? cJSON_Parse(data_json) : NULL;
    if (d == NULL || !cJSON_IsObject(d)) {
        cJSON_Delete(d);
        return;
    }
    const cJSON *pid_item = cJSON_GetObjectItemCaseSensitive(d, "producerId");
    if (!cJSON_IsString(pid_item) || pid_item->valuestring == NULL) {
        cJSON_Delete(d);
        return;
    }
    const char *producer_id = pid_item->valuestring;

    if (strcmp(event, "newProducer") == 0) {
        MsRemoteProducer rp;
        parse_producer_json(d, producer_id, &rp);
        if (is_self(s, &rp)) {
            cJSON_Delete(d);
            return;
        }
        bool watched = false;
        bool stored = false;
        xrtc_plat_mutex_lock(&s->mu);
        MsProducerEntry *e = directory_upsert_locked(s, &rp);
        if (e != NULL) {
            e->info = rp;
            stored = true;
            watched = watched_locked(s, rp.name);
        }
        xrtc_plat_mutex_unlock(&s->mu);
        cJSON_Delete(d);
        if (!stored)
            return;
        if (!watched) {
            fprintf(stderr, "[sub] newProducer %s (%s) filtered by watch\n",
                    rp.producer_id, rp.name);
            return;
        }
        fprintf(stderr, "[sub] newProducer %s kind=%s name=%s, subscribing\n",
                rp.producer_id, rp.kind, rp.name);
        enqueue_subscribe(s, &rp);
        return;
    }

    if (strcmp(event, "producerClosed") == 0) {
        uint32_t remaining = 0;
        xrtc_plat_mutex_lock(&s->mu);
        MsProducerEntry *e = directory_find_locked(s, producer_id);
        if (e != NULL)
            memset(e, 0, sizeof(*e));
        MsProducerSession *sess = session_find_by_pid_locked(s, producer_id);
        if (sess == NULL) {
            fprintf(stderr,
                    "[sub] producerClosed %s (no session yet), dropped from "
                    "directory\n",
                    producer_id);
        } else {
            s->closed_sessions_frames += sess->frames;
            fprintf(stderr,
                    "[sub] producer closed, releasing session producer=%s "
                    "frames=%llu\n",
                    producer_id, (unsigned long long)sess->frames);
            sink_retire_locked(s, producer_id);
            memset(sess, 0, sizeof(*sess));
        }
        for (uint32_t i = 0; i < MS_SUB_MAX_PRODUCERS; ++i) {
            if (s->directory[i].used)
                ++remaining;
        }
        xrtc_plat_mutex_unlock(&s->mu);
        fprintf(stderr, "[sub] directory now has %u producer(s)\n", remaining);

        if (cJSON_GetObjectItemCaseSensitive(d, "resetReceive") != NULL ||
            cJSON_GetObjectItemCaseSensitive(d, "sessionId") != NULL) {
            enqueue_renegotiation(s, data_json);
        }
        cJSON_Delete(d);
        return;
    }

    // 其他事件（如 layersChange）headless 版无需处理。
    cJSON_Delete(d);
}

// ---- 公开接口 ----

MsSubscriber *ms_subscriber_create(MsSignaling *sig,
                                   const MsSubscriberOpts *opts) {
    if (sig == NULL)
        return NULL;
    MsSubscriber *s = (MsSubscriber *)calloc(1, sizeof(MsSubscriber));
    if (s == NULL)
        return NULL;
    s->sig = sig;
    if (opts != NULL) {
        if (opts->self_peer_id != NULL)
            copy_str(s->self_peer_id, sizeof(s->self_peer_id),
                     opts->self_peer_id);
        if (opts->self_name != NULL)
            copy_str(s->self_name, sizeof(s->self_name), opts->self_name);
    }
    s->receive_conn_state = (int)XRTC_PC_CLOSED;
    for (uint32_t i = 0; i < MS_SUB_MAX_PRODUCERS; ++i) {
        s->frame_sinks[i].sub = s;
    }
    xrtc_plat_mutex_init(&s->mu);
    xrtc_plat_mutex_init(&s->queue_mu);
    xrtc_plat_cv_init(&s->queue_cv);
    return s;
}

bool ms_subscriber_start(MsSubscriber *s, char *err, uint32_t err_cap) {
    if (s == NULL)
        return false;
    if (err != NULL && err_cap > 0)
        err[0] = '\0';

    // 先挂通知回调，再拉存量目录：期间新到达的 producer 走通知入队。
    ms_signaling_on_notification(s->sig, sub_on_notification, s);

    char *resp = NULL;
    if (!ms_signaling_request(s->sig, "getProducers", "{}", &resp, err,
                              err_cap, 15000)) {
        ms_signaling_clear_notification(s->sig);
        free(resp);
        return false;
    }
    cJSON *root = cJSON_Parse(resp);
    free(resp);
    const cJSON *producers =
        (root != NULL) ? cJSON_GetObjectItemCaseSensitive(root, "producers")
                       : NULL;
    if (root == NULL || !cJSON_IsObject(root) || !cJSON_IsArray(producers)) {
        fprintf(stderr, "[sub] getProducers response malformed\n");
        set_err(err, err_cap, "getProducers response malformed");
        cJSON_Delete(root);
        ms_signaling_clear_notification(s->sig);
        return false;
    }

    const cJSON *p = NULL;
    cJSON_ArrayForEach(p, producers) {
        if (!cJSON_IsObject(p))
            continue;
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(p, "producerId");
        const cJSON *kind = cJSON_GetObjectItemCaseSensitive(p, "kind");
        if (!cJSON_IsString(id) || !cJSON_IsString(kind))
            continue;
        MsRemoteProducer rp;
        parse_producer_json(p, id->valuestring, &rp);
        copy_str(rp.kind, sizeof(rp.kind), kind->valuestring);
        if (is_self(s, &rp))
            continue;
        bool watched = false;
        bool stored = false;
        xrtc_plat_mutex_lock(&s->mu);
        MsProducerEntry *e = directory_upsert_locked(s, &rp);
        if (e != NULL) {
            stored = true;
            watched = watched_locked(s, rp.name);
        }
        xrtc_plat_mutex_unlock(&s->mu);
        if (stored && watched)
            enqueue_subscribe(s, &rp);
    }
    cJSON_Delete(root);

    s->worker = xrtc_plat_thread_create(worker_loop, s);
    if (s->worker == NULL) {
        ms_signaling_clear_notification(s->sig);
        set_err(err, err_cap, "create subscriber worker failed");
        return false;
    }
    return true;
}

bool ms_subscriber_watch(MsSubscriber *s, const char *name) {
    if (s == NULL || name == NULL || name[0] == '\0')
        return false;
    if (s->worker != NULL)
        return false; // 仅 start 前设置有效
    xrtc_plat_mutex_lock(&s->mu);
    bool ok = false;
    if (s->watch_count < MS_SUB_MAX_WATCH) {
        bool dup = false;
        for (uint32_t i = 0; i < s->watch_count; ++i) {
            if (strcmp(s->watch[i], name) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            copy_str(s->watch[s->watch_count], sizeof(s->watch[0]), name);
            s->watch_count++;
        }
        ok = true;
    }
    xrtc_plat_mutex_unlock(&s->mu);
    return ok;
}

uint64_t ms_subscriber_total_frames(MsSubscriber *s) {
    if (s == NULL)
        return 0;
    xrtc_plat_mutex_lock(&s->mu);
    uint64_t total = s->closed_sessions_frames;
    for (uint32_t i = 0; i < MS_SUB_MAX_SESSIONS; ++i) {
        if (s->sessions[i].used)
            total += s->sessions[i].frames;
    }
    xrtc_plat_mutex_unlock(&s->mu);
    return total;
}

void ms_subscriber_print_stats(MsSubscriber *s) {
    if (s == NULL)
        return;
    xrtc_plat_mutex_lock(&s->mu);
    fprintf(stderr, "[sub] shared receive transceivers=%u active=%u\n",
            s->receive_tx_count, session_count_locked(s));
    uint32_t idx = 0;
    for (uint32_t i = 0; i < MS_SUB_MAX_SESSIONS; ++i) {
        const MsProducerSession *sess = &s->sessions[i];
        if (!sess->used)
            continue;
        const char *name = "?";
        for (uint32_t k = 0; k < MS_SUB_MAX_PRODUCERS; ++k) {
            const MsProducerEntry *e = &s->directory[k];
            if (e->used && strcmp(e->info.producer_id, sess->producer_id) == 0) {
                name = e->info.name;
                break;
            }
        }
        fprintf(stderr,
                "[sub] #%u producer=%s name=%s state=%d frames=%llu "
                "bytes=%llu\n",
                idx++, sess->producer_id, name, s->receive_conn_state,
                (unsigned long long)sess->frames,
                (unsigned long long)sess->bytes);
    }
    xrtc_plat_mutex_unlock(&s->mu);
    fflush(stdout);
}

void ms_subscriber_destroy(MsSubscriber *s) {
    if (s == NULL)
        return;

    // 先注销信令通知回调并等待在途回调返回，防 ws 读线程回调访问已释放对象。
    if (s->sig != NULL)
        ms_signaling_clear_notification(s->sig);

    // 停 worker：设置停止标记并唤醒等待，join 后再清理资源。
    xrtc_plat_mutex_lock(&s->queue_mu);
    s->worker_stop = true;
    xrtc_plat_cv_broadcast(&s->queue_cv);
    xrtc_plat_mutex_unlock(&s->queue_mu);
    if (s->worker != NULL) {
        xrtc_plat_thread_destroy(s->worker);
        s->worker = NULL;
    }

    // 销毁共享接收 PC（可能触发 CLOSED 回调，mu/queue 仍有效）。
    if (s->receive_pc != NULL) {
        xrtc_pc_destroy(s->receive_pc);
        s->receive_pc = NULL;
    }

    // 释放队列中残留任务及其 SDP。
    while (s->task_head != NULL) {
        MsReceiveTask *next = s->task_head->next;
        task_free(s->task_head);
        s->task_head = next;
    }

    xrtc_plat_mutex_lock(&s->mu);
    for (uint32_t i = 0; i < MS_SUB_MAX_SESSIONS; ++i) {
        if (s->sessions[i].used) {
            s->closed_sessions_frames += s->sessions[i].frames;
            memset(&s->sessions[i], 0, sizeof(s->sessions[i]));
        }
    }
    xrtc_plat_mutex_unlock(&s->mu);

    xrtc_plat_cv_deinit(&s->queue_cv);
    xrtc_plat_mutex_deinit(&s->queue_mu);
    xrtc_plat_mutex_deinit(&s->mu);
    free(s);
}
