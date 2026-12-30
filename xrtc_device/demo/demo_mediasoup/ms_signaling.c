// ms_signaling.c — xrtc_sfu 信令客户端实现（见 ms_signaling.h）。

#include "ms_signaling.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "rtc_ws_http.h"

#include "platform/plat_thread.h"
#include "platform/plat_time.h"
#include "util/log.h"

// 待响应请求槽位上限（并发 Request 数；demo 规模远够）。
#define MS_SIG_MAX_PENDING 16
// URL 各字段容量。
#define MS_SIG_HOST_LEN 64
#define MS_SIG_PATH_LEN 128

typedef struct MsPending {
    bool used;
    int32_t id;
    bool done;
    bool ok;
    char *data; // malloc'd（成功时）
    char error[160];
    XrtcPlatCondVar cv;
} MsPending;

struct MsSignaling {
    char host[MS_SIG_HOST_LEN];
    uint16_t port;
    char path[MS_SIG_PATH_LEN];

    RtcWsClient *ws;              // owned（connect 后非 NULL）
    volatile bool connected;

    XrtcPlatMutex mu;             // 保护 pending 表/通知回调/next_id
    int32_t next_id;
    MsPending pending[MS_SIG_MAX_PENDING];

    MsSignalingNotifyFn notify_fn;
    void *notify_user;
    int notify_inflight;          // 在途通知回调计数（clear 等待归零）
    XrtcPlatCondVar notify_cv;
};

// ---- URL 解析："ws://host:port/path"（host 支持 IPv4 文本与 localhost）----

static bool parse_url(const char *url, char *host, uint32_t host_cap,
                      uint16_t *port, char *path, uint32_t path_cap) {
    const char *p = url;
    if (strncmp(p, "ws://", 5) == 0) {
        p += 5;
    } else if (strncmp(p, "http://", 7) == 0) {
        p += 7;
    } else {
        return false;
    }
    const char *slash = strchr(p, '/');
    const char *hostport_end = slash != NULL ? slash : p + strlen(p);
    const char *colon = memchr(p, ':', (size_t)(hostport_end - p));
    const char *host_end = colon != NULL ? colon : hostport_end;
    const size_t host_len = (size_t)(host_end - p);
    if (host_len == 0 || host_len >= host_cap)
        return false;
    memcpy(host, p, host_len);
    host[host_len] = '\0';
    *port = 80;
    if (colon != NULL) {
        const int v = atoi(colon + 1);
        if (v <= 0 || v > 65535)
            return false;
        *port = (uint16_t)v;
    }
    if (slash != NULL) {
        if (strlen(slash) >= path_cap)
            return false;
        strcpy(path, slash);
    } else {
        strcpy(path, "/ws");
    }
    return true;
}

// ---- 消息分发（ws 读线程） ----

static void dispatch_notification(MsSignaling *s, const char *event,
                                  const char *data_json) {
    // 取回调副本并递增在途计数，确保 clear_notification 可安全等待回调返回。
    MsSignalingNotifyFn fn;
    void *user;
    xrtc_plat_mutex_lock(&s->mu);
    fn = s->notify_fn;
    user = s->notify_user;
    if (fn != NULL)
        ++s->notify_inflight;
    xrtc_plat_mutex_unlock(&s->mu);
    if (fn == NULL)
        return;
    fn(event, data_json, user);
    xrtc_plat_mutex_lock(&s->mu);
    --s->notify_inflight;
    xrtc_plat_mutex_unlock(&s->mu);
    xrtc_plat_cv_broadcast(&s->notify_cv);
}

static void handle_message(MsSignaling *s, const char *text, uint32_t len) {
    cJSON *doc = cJSON_ParseWithLength(text, len);
    if (doc == NULL || !cJSON_IsObject(doc)) {
        cJSON_Delete(doc);
        return;
    }

    // 通知形态：含字符串 event 字段（无 id）。
    const cJSON *event = cJSON_GetObjectItemCaseSensitive(doc, "event");
    if (cJSON_IsString(event)) {
        char *raw = NULL;
        const cJSON *data = cJSON_GetObjectItemCaseSensitive(doc, "data");
        if (data != NULL)
            raw = cJSON_PrintUnformatted(data);
        dispatch_notification(s, event->valuestring, raw);
        free(raw); // cJSON_Print* 用 malloc（默认 hooks）
        cJSON_Delete(doc);
        return;
    }

    // 响应形态：含整数 id。
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(doc, "id");
    if (!cJSON_IsNumber(id)) {
        cJSON_Delete(doc);
        return;
    }
    const int32_t rid = (int32_t)id->valuedouble;

    xrtc_plat_mutex_lock(&s->mu);
    MsPending *pend = NULL;
    for (int i = 0; i < MS_SIG_MAX_PENDING; ++i) {
        if (s->pending[i].used && s->pending[i].id == rid) {
            pend = &s->pending[i];
            break;
        }
    }
    if (pend == NULL) {
        // 未知 id（可能已超时回收）。
        xrtc_plat_mutex_unlock(&s->mu);
        cJSON_Delete(doc);
        return;
    }
    const cJSON *ok = cJSON_GetObjectItemCaseSensitive(doc, "ok");
    pend->ok = cJSON_IsBool(ok) && cJSON_IsTrue(ok);
    if (pend->ok) {
        const cJSON *data = cJSON_GetObjectItemCaseSensitive(doc, "data");
        pend->data = data != NULL ? cJSON_PrintUnformatted(data)
                                  : NULL;
        if (pend->data == NULL && data == NULL) {
            pend->data = (char *)malloc(3);
            if (pend->data != NULL)
                strcpy(pend->data, "{}");
        }
    } else {
        const cJSON *err = cJSON_GetObjectItemCaseSensitive(doc, "error");
        snprintf(pend->error, sizeof(pend->error), "%s",
                 cJSON_IsString(err) ? err->valuestring
                                     : "unknown server error");
    }
    pend->done = true;
    xrtc_plat_cv_signal(&pend->cv);
    xrtc_plat_mutex_unlock(&s->mu);
    cJSON_Delete(doc);
}

static void ws_on_text(const char *text, uint32_t len, void *user) {
    handle_message((MsSignaling *)user, text, len);
}

static void fail_all_pending(MsSignaling *s, const char *reason) {
    xrtc_plat_mutex_lock(&s->mu);
    for (int i = 0; i < MS_SIG_MAX_PENDING; ++i) {
        MsPending *p = &s->pending[i];
        if (p->used && !p->done) {
            p->ok = false;
            snprintf(p->error, sizeof(p->error), "%s", reason);
            p->done = true;
            xrtc_plat_cv_signal(&p->cv);
        }
    }
    xrtc_plat_mutex_unlock(&s->mu);
}

static void ws_on_close(void *user) {
    MsSignaling *s = (MsSignaling *)user;
    s->connected = false;
    fail_all_pending(s, "signaling connection lost");
}

// ---- 公开接口 ----

MsSignaling *ms_signaling_create(const char *url) {
    if (url == NULL)
        return NULL;
    MsSignaling *s = (MsSignaling *)calloc(1, sizeof(*s));
    if (s == NULL)
        return NULL;
    if (!parse_url(url, s->host, sizeof(s->host), &s->port, s->path,
                   sizeof(s->path))) {
        XRTC_LOGE("[sig] bad url: %s（仅支持 ws://ipv4:port/path）", url);
        free(s);
        return NULL;
    }
    // localhost 特例：plat_socket 仅做 IPv4 文本解析。
    if (strcmp(s->host, "localhost") == 0)
        strcpy(s->host, "127.0.0.1");
    s->next_id = 1;
    xrtc_plat_mutex_init(&s->mu);
    xrtc_plat_cv_init(&s->notify_cv);
    for (int i = 0; i < MS_SIG_MAX_PENDING; ++i)
        xrtc_plat_cv_init(&s->pending[i].cv);
    return s;
}

void ms_signaling_destroy(MsSignaling *s) {
    if (s == NULL)
        return;
    ms_signaling_close(s);
    for (int i = 0; i < MS_SIG_MAX_PENDING; ++i)
        xrtc_plat_cv_deinit(&s->pending[i].cv);
    xrtc_plat_cv_deinit(&s->notify_cv);
    xrtc_plat_mutex_deinit(&s->mu);
    free(s);
}

bool ms_signaling_connect(MsSignaling *s, char *err, uint32_t err_cap) {
    if (s == NULL)
        return false;
    if (s->connected)
        return true;
    RtcWsClientCbs cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.on_text = ws_on_text;
    cbs.on_close = ws_on_close;
    s->ws = rtc_ws_client_connect(s->host, s->port, s->path, &cbs, s);
    if (s->ws == NULL) {
        snprintf(err, err_cap, "websocket connect failed: %s:%u%s", s->host,
                 (unsigned)s->port, s->path);
        return false;
    }
    s->connected = true;
    return true;
}

void ms_signaling_close(MsSignaling *s) {
    if (s == NULL || !s->connected)
        return;
    s->connected = false;
    fail_all_pending(s, "signaling closed");
    if (s->ws != NULL) {
        rtc_ws_client_close(s->ws);
        s->ws = NULL;
    }
}

bool ms_signaling_is_open(MsSignaling *s) {
    return s != NULL && s->connected;
}

bool ms_signaling_request(MsSignaling *s, const char *method,
                          const char *data_json, char **out_data, char *err,
                          uint32_t err_cap, int timeout_ms) {
    if (s == NULL || method == NULL || data_json == NULL || !s->connected) {
        snprintf(err, err_cap, "signaling not connected");
        return false;
    }

    // 占槽。
    xrtc_plat_mutex_lock(&s->mu);
    MsPending *pend = NULL;
    for (int i = 0; i < MS_SIG_MAX_PENDING; ++i) {
        if (!s->pending[i].used) {
            pend = &s->pending[i];
            break;
        }
    }
    if (pend == NULL) {
        xrtc_plat_mutex_unlock(&s->mu);
        snprintf(err, err_cap, "too many pending requests");
        return false;
    }
    // 逐字段复位（cv 在 create 时初始化、随对象存活，不可覆盖）。
    pend->id = 0;
    pend->done = false;
    pend->ok = false;
    free(pend->data);
    pend->data = NULL;
    pend->error[0] = '\0';

    // 拼信封：{"id":N,"method":"M","data":<data_json>}。
    const size_t body_len =
        strlen(method) + strlen(data_json) + 40;
    char *envelope = (char *)malloc(body_len);
    if (envelope == NULL) {
        xrtc_plat_mutex_unlock(&s->mu);
        snprintf(err, err_cap, "out of memory");
        return false;
    }

    pend->id = s->next_id++;
    pend->used = true;
    const int32_t id = pend->id;
    xrtc_plat_mutex_unlock(&s->mu);

    snprintf(envelope, body_len, "{\"id\":%d,\"method\":\"%s\",\"data\":%s}",
             (int)id, method, data_json);
    if (!rtc_ws_client_send_text(s->ws, envelope, (uint32_t)strlen(envelope))) {
        free(envelope);
        xrtc_plat_mutex_lock(&s->mu);
        pend->used = false;
        xrtc_plat_mutex_unlock(&s->mu);
        snprintf(err, err_cap, "websocket send failed");
        return false;
    }
    free(envelope);

    // 等响应（带超时；轮询 done 以容忍虚假唤醒）。
    const uint64_t deadline = xrtc_plat_time_ms() + (uint64_t)timeout_ms;
    bool in_time = true;
    xrtc_plat_mutex_lock(&s->mu);
    while (!pend->done) {
        const uint64_t now = xrtc_plat_time_ms();
        if (now >= deadline) {
            in_time = false;
            break;
        }
        xrtc_plat_cv_wait_timeout(&pend->cv, &s->mu,
                                  (uint32_t)(deadline - now));
    }
    const bool ok = pend->ok;
    if (ok && out_data != NULL) {
        *out_data = pend->data;
        pend->data = NULL; // 所有权移交调用方
    }
    if (!ok && pend->error[0] != '\0')
        snprintf(err, err_cap, "%s", pend->error);
    free(pend->data);
    pend->data = NULL;
    pend->used = false;
    xrtc_plat_mutex_unlock(&s->mu);

    if (!in_time) {
        snprintf(err, err_cap, "request timeout: %s", method);
        return false;
    }
    if (!ok)
        return false; // error 已拷贝
    return true;
}

void ms_signaling_on_notification(MsSignaling *s, MsSignalingNotifyFn fn,
                                  void *user) {
    if (s == NULL)
        return;
    xrtc_plat_mutex_lock(&s->mu);
    s->notify_fn = fn;
    s->notify_user = user;
    xrtc_plat_mutex_unlock(&s->mu);
}

void ms_signaling_clear_notification(MsSignaling *s) {
    if (s == NULL)
        return;
    xrtc_plat_mutex_lock(&s->mu);
    s->notify_fn = NULL;
    s->notify_user = NULL;
    while (s->notify_inflight > 0)
        xrtc_plat_cv_wait(&s->notify_cv, &s->mu);
    xrtc_plat_mutex_unlock(&s->mu);
}
