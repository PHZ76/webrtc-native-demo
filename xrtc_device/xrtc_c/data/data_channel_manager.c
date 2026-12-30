// data_channel_manager.c — DataChannelManager 实现。

#include "data/data_channel_manager.h"

#include <stdlib.h>
#include <string.h>

#include "util/log.h"

// ============================================================================
// 结构
// ============================================================================

struct XrtcDcManager {
    XrtcTimerQueue *rtc_queue;       // borrowed（PC 持有）
    XrtcDcPostEventFn post_event;    // borrowed fn（PC 事件池入口）
    void *post_event_ctx;            // = pc

    // 普通互斥锁：保护下列字段与无锁 registry。
    XrtcPlatMutex mu;
    XrtcSctpSession *sctp;           // owned
    XrtcDcRegistry registry;         // 内嵌
    bool want;
    bool ready;
    bool association_up;
    // 缺省按本端为 DTLS client（与 SDP 远端 actpass 缺省一致）；
    // set_local_is_dtls_client 在协商后修正。
    bool local_is_dtls_client;
    bool closed;
    XrtcSctpOutboundFn outbound;     // start_async 时注入
    void *outbound_user;

    // pending SCTP 入站包环形队列（OnSctpPacket 深拷贝；drain 任务消费）。
    struct {
        uint8_t *bytes; // owned
        uint32_t len;
    } pending[XRTC_DCM_MAX_PENDING];
    uint32_t pending_head;  // 取包位置
    uint32_t pending_count;
};

// ============================================================================
// 投递小工具
// ============================================================================

/// @brief 投递用户事件；dc 引用随事件转移。
static void mgr_post_event(XrtcDcManager *mgr, XrtcDcEventKind kind,
                           XrtcDataChannel *dc, const uint8_t *data,
                           uint32_t len, bool binary) {
    if (mgr->post_event != NULL)
        mgr->post_event(kind, dc, data, len, binary, mgr->post_event_ctx);
}

// ============================================================================
// SCTP 出站/会话回调（trampoline）
// ============================================================================

/// @brief dc 的 packet_send 注入：经 manager 转发到 SCTP。
static bool mgr_packet_send(uint16_t stream_id, bool binary,
                            const uint8_t *data, uint32_t len, void *user) {
    XrtcDcManager *mgr = (XrtcDcManager *)user;
    return xrtc_sctp_send_data(mgr->sctp, stream_id, binary, data, len);
}

// ---- sctp 会话回调（在 rtc_queue 线程触发） ----

static void mgr_on_sctp_open(uint16_t sid, const char *label, void *user);
static void mgr_on_sctp_ack(uint16_t sid, void *user);
static void mgr_on_sctp_assoc_up(void *user);
static void mgr_on_sctp_assoc_down(void *user);
static void mgr_on_sctp_message(uint16_t sid, bool binary,
                                const uint8_t *data, uint32_t len, void *user);

// ============================================================================
// 生命周期
// ============================================================================

XrtcDcManager *xrtc_dc_manager_create(XrtcTimerQueue *rtc_queue,
                                      XrtcDcPostEventFn post_event,
                                      void *post_event_ctx) {
    XrtcDcManager *mgr = (XrtcDcManager *)calloc(1, sizeof(*mgr));
    if (mgr == NULL)
        return NULL;
    mgr->rtc_queue = rtc_queue;
    mgr->post_event = post_event;
    mgr->post_event_ctx = post_event_ctx;
    mgr->local_is_dtls_client = true; // 缺省按远端 actpass 处理
    xrtc_plat_mutex_init(&mgr->mu);
    xrtc_dc_registry_init(&mgr->registry);
    mgr->sctp = xrtc_sctp_create();
    if (mgr->sctp == NULL) {
        xrtc_plat_mutex_deinit(&mgr->mu);
        free(mgr);
        return NULL;
    }
    xrtc_sctp_set_on_open(mgr->sctp, mgr_on_sctp_open, mgr);
    xrtc_sctp_set_on_ack(mgr->sctp, mgr_on_sctp_ack, mgr);
    xrtc_sctp_set_on_assoc_up(mgr->sctp, mgr_on_sctp_assoc_up, mgr);
    xrtc_sctp_set_on_assoc_down(mgr->sctp, mgr_on_sctp_assoc_down, mgr);
    xrtc_sctp_set_on_message(mgr->sctp, mgr_on_sctp_message, mgr);
    return mgr;
}

void xrtc_dc_manager_destroy(XrtcDcManager *mgr) {
    if (mgr == NULL)
        return;
    xrtc_dc_manager_close(mgr);
    xrtc_dc_registry_deinit(&mgr->registry);
    xrtc_sctp_destroy(mgr->sctp);
    xrtc_plat_mutex_deinit(&mgr->mu);
    free(mgr);
}

// ============================================================================
// 通道创建 / 意愿 / DTLS 角色
// ============================================================================

XrtcDataChannel *xrtc_dc_manager_create_channel(
    XrtcDcManager *mgr, const char *label, const XrtcDataChannelInit *init) {
    if (mgr == NULL || label == NULL)
        return NULL;
    const bool ordered = init != NULL ? init->ordered : true;
    const bool negotiated = init != NULL ? init->negotiated : false;
    const uint16_t id = init != NULL ? init->id : 0;
    bool ready = false;
    XrtcDataChannel *channel = NULL;
    xrtc_plat_mutex_lock(&mgr->mu);
    xrtc_dc_registry_ensure_id_base(&mgr->registry,
                                    mgr->local_is_dtls_client);
    channel = xrtc_dc_registry_create_local(&mgr->registry, label, ordered,
                                            negotiated, id);
    if (channel == NULL) {
        xrtc_plat_mutex_unlock(&mgr->mu);
        return NULL; // negotiated SID 已被占用或通道数满
    }
    mgr->want = true;
    ready = mgr->ready;
    xrtc_plat_mutex_unlock(&mgr->mu);
    // registry 持有一份引用；给调用方一份独立引用。
    xrtc_dc_ref(channel);
    xrtc_dc_set_packet_send(channel, mgr_packet_send, mgr);
    if (ready)
        xrtc_dc_manager_open_pending(mgr);
    return channel;
}

void xrtc_dc_manager_set_want(XrtcDcManager *mgr) {
    if (mgr == NULL)
        return;
    xrtc_plat_mutex_lock(&mgr->mu);
    mgr->want = true;
    xrtc_plat_mutex_unlock(&mgr->mu);
}

bool xrtc_dc_manager_want(XrtcDcManager *mgr) {
    if (mgr == NULL)
        return false;
    xrtc_plat_mutex_lock(&mgr->mu);
    const bool want = mgr->want;
    xrtc_plat_mutex_unlock(&mgr->mu);
    return want;
}

void xrtc_dc_manager_set_local_is_dtls_client(XrtcDcManager *mgr,
                                              bool is_client) {
    if (mgr == NULL)
        return;
    xrtc_plat_mutex_lock(&mgr->mu);
    mgr->local_is_dtls_client = is_client;
    // SCTP 已启动后不再重排（奇偶已随首条流固定）。
    if (mgr->ready || xrtc_dc_registry_empty(&mgr->registry)) {
        xrtc_plat_mutex_unlock(&mgr->mu);
        return;
    }
    xrtc_dc_registry_reassign_auto_ids(&mgr->registry, is_client);
    xrtc_plat_mutex_unlock(&mgr->mu);
}

// ============================================================================
// SCTP 启动（start_async → rtc_queue 一次性任务 → ensure_started）
// ============================================================================

static void mgr_start_task(void *user);

void xrtc_dc_manager_start_async(XrtcDcManager *mgr,
                                 XrtcSctpOutboundFn outbound, void *user) {
    if (mgr == NULL || mgr->rtc_queue == NULL || outbound == NULL)
        return;
    xrtc_plat_mutex_lock(&mgr->mu);
    mgr->outbound = outbound;
    mgr->outbound_user = user;
    xrtc_plat_mutex_unlock(&mgr->mu);
    // usrsctp_init/connect 可能同步触发内部回调，不能在 ICE IO 的 UDP 读
    // 回调线程执行，投递到 rtc_queue 异步启动。
    xrtc_tq_add(mgr->rtc_queue, 0, 0, mgr_start_task, mgr);
}

static void mgr_start_task(void *user) {
    XrtcDcManager *mgr = (XrtcDcManager *)user;
    XrtcSctpOutboundFn outbound = NULL;
    void *outbound_user = NULL;
    xrtc_plat_mutex_lock(&mgr->mu);
    if (!mgr->want || mgr->ready || mgr->closed || mgr->sctp == NULL ||
        mgr->outbound == NULL) {
        xrtc_plat_mutex_unlock(&mgr->mu);
        return;
    }
    xrtc_dc_registry_ensure_id_base(&mgr->registry,
                                    mgr->local_is_dtls_client);
    outbound = mgr->outbound;
    outbound_user = mgr->outbound_user;
    xrtc_plat_mutex_unlock(&mgr->mu);
    if (!xrtc_sctp_init(mgr->sctp, outbound, outbound_user)) {
        XRTC_LOGW("data: sctp init failed");
        return;
    }
    xrtc_plat_mutex_lock(&mgr->mu);
    mgr->ready = true;
    xrtc_plat_mutex_unlock(&mgr->mu);
    xrtc_dc_manager_open_pending(mgr);
}

// ============================================================================
// SCTP 入站（ICE I/O 线程 → pending 队列 → rtc_queue drain 任务）
// ============================================================================

static void mgr_drain_task(void *user);

void xrtc_dc_manager_on_sctp_packet(XrtcDcManager *mgr, const uint8_t *data,
                                    uint32_t len) {
    if (mgr == NULL || mgr->rtc_queue == NULL || data == NULL || len == 0)
        return;
    xrtc_plat_mutex_lock(&mgr->mu);
    const bool closed = mgr->closed;
    if (closed || mgr->pending_count >= XRTC_DCM_MAX_PENDING) {
        xrtc_plat_mutex_unlock(&mgr->mu);
        if (!closed)
            XRTC_LOGW("dcm: sctp pending queue full, packet dropped");
        return;
    }
    uint8_t *copy = (uint8_t *)malloc(len);
    if (copy == NULL) {
        xrtc_plat_mutex_unlock(&mgr->mu);
        return;
    }
    memcpy(copy, data, len);
    const uint32_t tail =
        (mgr->pending_head + mgr->pending_count) % XRTC_DCM_MAX_PENDING;
    mgr->pending[tail].bytes = copy;
    mgr->pending[tail].len = len;
    ++mgr->pending_count;
    xrtc_plat_mutex_unlock(&mgr->mu);
    // conninput 会同步触发出站回调 → DTLS 写回，投递到 rtc_queue 线程执行；
    // add 失败时包留 pending，close 时清理。
    xrtc_tq_add(mgr->rtc_queue, 0, 0, mgr_drain_task, mgr);
}

static void mgr_drain_task(void *user) {
    XrtcDcManager *mgr = (XrtcDcManager *)user;
    for (;;) {
        xrtc_plat_mutex_lock(&mgr->mu);
        if (mgr->closed || mgr->pending_count == 0) {
            xrtc_plat_mutex_unlock(&mgr->mu);
            return;
        }
        uint8_t *bytes = mgr->pending[mgr->pending_head].bytes;
        const uint32_t len = mgr->pending[mgr->pending_head].len;
        mgr->pending[mgr->pending_head].bytes = NULL;
        mgr->pending_head =
            (mgr->pending_head + 1) % XRTC_DCM_MAX_PENDING;
        --mgr->pending_count;
        XrtcSctpSession *sctp = mgr->sctp;
        xrtc_plat_mutex_unlock(&mgr->mu);
        // 锁外喂包：conninput 会同步触发 association/DCEP/message 回调，
        // 这些回调需要再次获取 mu，持锁调用会死锁。
        if (sctp != NULL)
            xrtc_sctp_process_packet(sctp, bytes, len);
        free(bytes);
    }
}

// ============================================================================
// 通道开通（association up / ready 后扫描）
// ============================================================================

typedef struct PendingOpen {
    uint16_t sid;
    XrtcDataChannel *channel; // ref'd（registry 持有，借用至发送完成）
    bool ordered;
} PendingOpen;

void xrtc_dc_manager_open_pending(XrtcDcManager *mgr) {
    if (mgr == NULL)
        return;
    // 收集待办（锁内标记/快照，锁外执行）。
    PendingOpen opens[XRTC_DC_MAX_CHANNELS];
    uint32_t opens_count = 0;
    XrtcDataChannel *negotiated[XRTC_DC_MAX_CHANNELS];
    uint32_t negotiated_count = 0;
    xrtc_plat_mutex_lock(&mgr->mu);
    if (!mgr->ready || !mgr->association_up) {
        xrtc_plat_mutex_unlock(&mgr->mu);
        return;
    }
    for (uint32_t i = 0; i < XRTC_DC_MAX_CHANNELS; ++i) {
        XrtcDcRegistryEntry *entry = &mgr->registry.entries[i];
        if (!entry->used || entry->channel == NULL)
            continue;
        if (entry->options.negotiated) {
            negotiated[negotiated_count++] = entry->channel;
        } else if (!entry->options.dcep_open_sent) {
            entry->options.dcep_open_sent = true;
            opens[opens_count].sid = entry->sid;
            opens[opens_count].channel = entry->channel;
            opens[opens_count].ordered = entry->options.ordered;
            ++opens_count;
        }
    }
    xrtc_plat_mutex_unlock(&mgr->mu);
    // negotiated 通道无需 DCEP：直接投递 OPEN（dispatch 里 mark_open）。
    for (uint32_t i = 0; i < negotiated_count; ++i)
        mgr_post_event(mgr, XRTC_DC_EV_OPEN, negotiated[i], NULL, 0, false);
    // 锁外发送 DCEP OPEN；失败复位标记等待下一轮重试。
    for (uint32_t i = 0; i < opens_count; ++i) {
        if (mgr->sctp == NULL ||
            !xrtc_sctp_send_dcep(mgr->sctp, opens[i].sid,
                                 xrtc_dc_label(opens[i].channel),
                                 opens[i].ordered)) {
            xrtc_plat_mutex_lock(&mgr->mu);
            xrtc_dc_registry_clear_dcep_open_sent(&mgr->registry,
                                                  opens[i].sid);
            xrtc_plat_mutex_unlock(&mgr->mu);
        }
    }
}

// ============================================================================
// SCTP 会话回调（rtc_queue 线程）
// ============================================================================

static void mgr_on_sctp_assoc_up(void *user) {
    XrtcDcManager *mgr = (XrtcDcManager *)user;
    xrtc_plat_mutex_lock(&mgr->mu);
    mgr->association_up = true;
    xrtc_plat_mutex_unlock(&mgr->mu);
    xrtc_dc_manager_open_pending(mgr);
}

static void mgr_on_sctp_assoc_down(void *user) {
    XrtcDcManager *mgr = (XrtcDcManager *)user;
    XrtcDataChannel *channels[XRTC_DC_MAX_CHANNELS];
    uint32_t count = 0;
    xrtc_plat_mutex_lock(&mgr->mu);
    mgr->association_up = false;
    // 关联已丢失：重置各通道 DCEP OPEN 发送标记并收集通道，使未来关联
    // 重建后 open_pending 能重新开通，同时本轮先上抛 Closed。
    for (uint32_t i = 0; i < XRTC_DC_MAX_CHANNELS; ++i) {
        XrtcDcRegistryEntry *entry = &mgr->registry.entries[i];
        if (!entry->used || entry->channel == NULL)
            continue;
        entry->options.dcep_open_sent = false;
        channels[count++] = entry->channel;
    }
    xrtc_plat_mutex_unlock(&mgr->mu);
    XRTC_LOGW("dcm: SCTP association down, closing %u data channel(s)",
              (unsigned)count);
    // 状态迁移同步完成（不依赖事件执行），通知经用户队列投递。
    for (uint32_t i = 0; i < count; ++i) {
        xrtc_dc_force_closed(channels[i]);
        mgr_post_event(mgr, XRTC_DC_EV_CLOSE, channels[i], NULL, 0, false);
    }
}

static void mgr_on_sctp_open(uint16_t sid, const char *label, void *user) {
    XrtcDcManager *mgr = (XrtcDcManager *)user;
    XrtcDataChannel *channel = NULL;
    bool created = false;
    xrtc_plat_mutex_lock(&mgr->mu);
    if (!xrtc_dc_registry_get_or_create_remote(&mgr->registry, sid, label,
                                               &channel, &created)) {
        xrtc_plat_mutex_unlock(&mgr->mu);
        XRTC_LOGW("dcm: remote channel rejected (sid=%u)", (unsigned)sid);
        return;
    }
    if (created)
        xrtc_dc_set_packet_send(channel, mgr_packet_send, mgr);
    xrtc_plat_mutex_unlock(&mgr->mu);
    if (channel != NULL) {
        // REMOTE 事件：dispatch 中先 mark_open，再触发 on_data_channel 通知。
        mgr_post_event(mgr, XRTC_DC_EV_REMOTE, channel, NULL, 0, false);
    }
}

static void mgr_on_sctp_ack(uint16_t sid, void *user) {
    XrtcDcManager *mgr = (XrtcDcManager *)user;
    XrtcDataChannel *channel = NULL;
    xrtc_plat_mutex_lock(&mgr->mu);
    channel = xrtc_dc_registry_find(&mgr->registry, sid);
    xrtc_plat_mutex_unlock(&mgr->mu);
    if (channel != NULL)
        mgr_post_event(mgr, XRTC_DC_EV_OPEN, channel, NULL, 0, false);
}

static void mgr_on_sctp_message(uint16_t sid, bool binary,
                                const uint8_t *data, uint32_t len,
                                void *user) {
    XrtcDcManager *mgr = (XrtcDcManager *)user;
    XrtcDataChannel *channel = NULL;
    xrtc_plat_mutex_lock(&mgr->mu);
    channel = xrtc_dc_registry_find(&mgr->registry, sid);
    xrtc_plat_mutex_unlock(&mgr->mu);
    if (channel == NULL)
        return;
    // 消息拷贝由投递方（PC 事件池）完成；dc 引用随事件转移。
    mgr_post_event(mgr, XRTC_DC_EV_MESSAGE, channel, data, len, binary);
}

// ============================================================================
// 统计
// ============================================================================

uint32_t xrtc_dc_manager_snapshot_stats(XrtcDcManager *mgr,
                                        XrtcDcStatsItem *out, uint32_t cap) {
    if (mgr == NULL)
        return 0;
    uint32_t count = 0;
    xrtc_plat_mutex_lock(&mgr->mu);
    for (uint32_t i = 0; i < XRTC_DC_MAX_CHANNELS; ++i) {
        const XrtcDcRegistryEntry *entry = &mgr->registry.entries[i];
        if (!entry->used || entry->channel == NULL)
            continue;
        if (out != NULL && count < cap) {
            XrtcDcStatsItem *item = &out[count];
            item->sid = entry->sid;
            item->state = xrtc_dc_state(entry->channel);
            item->messages_sent = xrtc_dc_messages_sent(entry->channel);
            item->bytes_sent = xrtc_dc_bytes_sent(entry->channel);
            item->messages_received =
                xrtc_dc_messages_received(entry->channel);
            item->bytes_received = xrtc_dc_bytes_received(entry->channel);
        }
        ++count;
    }
    xrtc_plat_mutex_unlock(&mgr->mu);
    return count;
}

// ============================================================================
// 关闭
// ============================================================================

void xrtc_dc_manager_close(XrtcDcManager *mgr) {
    if (mgr == NULL)
        return;
    XrtcSctpSession *sctp = NULL;
    XrtcDataChannel *channels[XRTC_DC_MAX_CHANNELS];
    uint32_t count = 0;
    xrtc_plat_mutex_lock(&mgr->mu);
    if (mgr->closed) {
        xrtc_plat_mutex_unlock(&mgr->mu);
        return;
    }
    mgr->closed = true;
    sctp = mgr->sctp;
    for (uint32_t i = 0; i < XRTC_DCM_MAX_PENDING; ++i) {
        free(mgr->pending[i].bytes);
        mgr->pending[i].bytes = NULL;
    }
    mgr->pending_head = 0;
    mgr->pending_count = 0;
    for (uint32_t i = 0; i < XRTC_DC_MAX_CHANNELS; ++i) {
        XrtcDcRegistryEntry *entry = &mgr->registry.entries[i];
        if (entry->used && entry->channel != NULL)
            channels[count++] = entry->channel;
    }
    xrtc_plat_mutex_unlock(&mgr->mu);
    // 锁外关闭：usrsctp_close 可能同步触发通知回调，避免持 mu 重入。
    if (sctp != NULL)
        xrtc_sctp_close(sctp);
    // 状态迁移同步完成（即使通知事件被事件池跳过，通道也已收口）；通知
    // 经用户队列投递，排空后执行。
    for (uint32_t i = 0; i < count; ++i) {
        xrtc_dc_force_closed(channels[i]);
        mgr_post_event(mgr, XRTC_DC_EV_CLOSE, channels[i], NULL, 0, false);
    }
}
