// data_channel.c — DataChannel 对象实现。
//
// 维护 API 可见状态、统计与回调，SCTP/DCEP 协议细节由 manager/session 负责；
// 状态与消息事件由 manager 经事件池投递到用户队列线程执行。

#include "data/data_channel.h"

#include <stdlib.h>
#include <string.h>

// ============================================================================
// 创建 / 释放 / 引用计数（公开 API：xrtc_dc_ref / xrtc_dc_unref）
// ============================================================================

XrtcDataChannel *xrtc_dc_create(const char *label, uint16_t id, bool ordered) {
    XrtcDataChannel *dc = (XrtcDataChannel *)calloc(1, sizeof(*dc));
    if (dc == NULL)
        return NULL;
    xrtc_plat_mutex_init(&dc->mu);
    dc->refs = 1;
    if (label != NULL)
        strncpy(dc->label, label, sizeof(dc->label) - 1);
    dc->id = id;
    dc->ordered = ordered;
    dc->state = XRTC_DC_CONNECTING;
    return dc;
}

static void dc_destroy(XrtcDataChannel *dc) {
    xrtc_plat_mutex_deinit(&dc->mu);
    free(dc);
}

void xrtc_dc_ref(XrtcDataChannel *dc) {
    if (dc == NULL)
        return;
    xrtc_plat_mutex_lock(&dc->mu);
    ++dc->refs;
    xrtc_plat_mutex_unlock(&dc->mu);
}

void xrtc_dc_unref(XrtcDataChannel *dc) {
    if (dc == NULL)
        return;
    xrtc_plat_mutex_lock(&dc->mu);
    const uint32_t refs = --dc->refs;
    xrtc_plat_mutex_unlock(&dc->mu);
    if (refs == 0)
        dc_destroy(dc);
}

// ============================================================================
// 只读访问（公开 API）
// ============================================================================

const char *xrtc_dc_label(const XrtcDataChannel *dc) {
    return dc != NULL ? dc->label : "";
}

uint16_t xrtc_dc_id(const XrtcDataChannel *dc) {
    if (dc == NULL)
        return 0;
    XrtcPlatMutex *mu = (XrtcPlatMutex *)&dc->mu;
    xrtc_plat_mutex_lock(mu);
    const uint16_t id = dc->id;
    xrtc_plat_mutex_unlock(mu);
    return id;
}

XrtcDataChannelState xrtc_dc_state(const XrtcDataChannel *dc) {
    if (dc == NULL)
        return XRTC_DC_CLOSED;
    XrtcPlatMutex *mu = (XrtcPlatMutex *)&dc->mu;
    xrtc_plat_mutex_lock(mu);
    const XrtcDataChannelState s = dc->state;
    xrtc_plat_mutex_unlock(mu);
    return s;
}

static uint64_t dc_get_counter(const XrtcDataChannel *dc, int which) {
    if (dc == NULL)
        return 0;
    XrtcPlatMutex *mu = (XrtcPlatMutex *)&dc->mu;
    xrtc_plat_mutex_lock(mu);
    uint64_t v = 0;
    switch (which) {
    case 0: v = dc->messages_sent; break;
    case 1: v = dc->bytes_sent; break;
    case 2: v = dc->messages_received; break;
    default: v = dc->bytes_received; break;
    }
    xrtc_plat_mutex_unlock(mu);
    return v;
}

uint64_t xrtc_dc_messages_sent(const XrtcDataChannel *dc) {
    return dc_get_counter(dc, 0);
}
uint64_t xrtc_dc_bytes_sent(const XrtcDataChannel *dc) {
    return dc_get_counter(dc, 1);
}
uint64_t xrtc_dc_messages_received(const XrtcDataChannel *dc) {
    return dc_get_counter(dc, 2);
}
uint64_t xrtc_dc_bytes_received(const XrtcDataChannel *dc) {
    return dc_get_counter(dc, 3);
}

// ============================================================================
// 回调注册（公开 API）
// ============================================================================

void xrtc_dc_on_open(XrtcDataChannel *dc, XrtcDcOnOpenFn fn, void *user) {
    if (dc == NULL)
        return;
    xrtc_plat_mutex_lock(&dc->mu);
    dc->on_open = fn;
    dc->on_open_user = user;
    xrtc_plat_mutex_unlock(&dc->mu);
}

void xrtc_dc_on_message(XrtcDataChannel *dc, XrtcDcOnMessageFn fn,
                        void *user) {
    if (dc == NULL)
        return;
    xrtc_plat_mutex_lock(&dc->mu);
    dc->on_message = fn;
    dc->on_message_user = user;
    xrtc_plat_mutex_unlock(&dc->mu);
}

void xrtc_dc_on_close(XrtcDataChannel *dc, XrtcDcOnCloseFn fn, void *user) {
    if (dc == NULL)
        return;
    xrtc_plat_mutex_lock(&dc->mu);
    dc->on_close = fn;
    dc->on_close_user = user;
    xrtc_plat_mutex_unlock(&dc->mu);
}

// ============================================================================
// 发送（公开 API）
// ============================================================================

static bool dc_send(XrtcDataChannel *dc, bool binary, const uint8_t *data,
                    uint32_t size) {
    if (size > 0 && data == NULL)
        return false;
    XrtcDcPacketSendFn send;
    void *send_user;
    uint16_t id;
    xrtc_plat_mutex_lock(&dc->mu);
    if (dc->state != XRTC_DC_OPEN || dc->packet_send == NULL) {
        xrtc_plat_mutex_unlock(&dc->mu);
        return false;
    }
    send = dc->packet_send;
    send_user = dc->packet_send_user;
    id = dc->id;
    xrtc_plat_mutex_unlock(&dc->mu);
    // 锁外发送：发送路径可能经 SCTP 出站回调重入 ICE/DTLS。
    if (!send(id, binary, data, size, send_user))
        return false;
    xrtc_plat_mutex_lock(&dc->mu);
    ++dc->messages_sent;
    dc->bytes_sent += size;
    xrtc_plat_mutex_unlock(&dc->mu);
    return true;
}

bool xrtc_dc_send_text(XrtcDataChannel *dc, const char *text) {
    if (dc == NULL || text == NULL)
        return false;
    // 允许发送空文本（size=0 且 data 非 NULL）。
    return dc_send(dc, false, (const uint8_t *)text,
                   (uint32_t)strlen(text));
}

bool xrtc_dc_send_binary(XrtcDataChannel *dc, const uint8_t *data,
                         uint32_t size) {
    // 接口约定：data 为 NULL 或 size 为 0 时返回 false。
    if (dc == NULL || data == NULL || size == 0)
        return false;
    return dc_send(dc, true, data, size);
}

// ============================================================================
// 库内接口
// ============================================================================

void xrtc_dc_set_packet_send(XrtcDataChannel *dc, XrtcDcPacketSendFn fn,
                             void *user) {
    xrtc_plat_mutex_lock(&dc->mu);
    dc->packet_send = fn;
    dc->packet_send_user = user;
    xrtc_plat_mutex_unlock(&dc->mu);
}

void xrtc_dc_set_id_for_transport(XrtcDataChannel *dc, uint16_t id) {
    xrtc_plat_mutex_lock(&dc->mu);
    if (dc->state == XRTC_DC_CONNECTING)
        dc->id = id;
    xrtc_plat_mutex_unlock(&dc->mu);
}

void xrtc_dc_mark_open(XrtcDataChannel *dc) {
    XrtcDcOnOpenFn cb = NULL;
    void *cb_user = NULL;
    xrtc_plat_mutex_lock(&dc->mu);
    // 状态单向迁移：仅 CONNECTING → OPEN，防止迟到的 DCEP ACK 复活已关闭通道。
    if (dc->state != XRTC_DC_CONNECTING) {
        xrtc_plat_mutex_unlock(&dc->mu);
        return;
    }
    dc->state = XRTC_DC_OPEN;
    cb = dc->on_open;
    cb_user = dc->on_open_user;
    xrtc_plat_mutex_unlock(&dc->mu);
    if (cb != NULL)
        cb(cb_user);
}

void xrtc_dc_force_closed(XrtcDataChannel *dc) {
    xrtc_plat_mutex_lock(&dc->mu);
    dc->state = XRTC_DC_CLOSED;
    xrtc_plat_mutex_unlock(&dc->mu);
}

void xrtc_dc_notify_closed(XrtcDataChannel *dc) {
    XrtcDcOnCloseFn cb;
    void *cb_user;
    xrtc_plat_mutex_lock(&dc->mu);
    cb = dc->on_close;
    cb_user = dc->on_close_user;
    xrtc_plat_mutex_unlock(&dc->mu);
    if (cb != NULL)
        cb(cb_user);
}

void xrtc_dc_deliver_message(XrtcDataChannel *dc, const uint8_t *data,
                             uint32_t size, bool binary) {
    XrtcDcOnMessageFn cb;
    void *cb_user;
    xrtc_plat_mutex_lock(&dc->mu);
    ++dc->messages_received;
    dc->bytes_received += size;
    cb = dc->on_message;
    cb_user = dc->on_message_user;
    xrtc_plat_mutex_unlock(&dc->mu);
    if (cb == NULL)
        return;
    const XrtcDataChannelMessage msg = {data, size, binary};
    cb(&msg, cb_user);
}
