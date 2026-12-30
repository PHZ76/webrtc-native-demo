// dtls_session.c — DTLS 会话实现。
//
// mbedTLS 配置为数据报传输并通过 BIO 回调与 ICE 对接。握手完成后，导出的
// client/server write key 不直接用于媒体，而是交由 ICE 建立两个方向的
// libsrtp 会话。所有 mbedTLS 调用经互斥锁串行化，状态回调在锁外执行。

#include "crypto/dtls_session.h"

#include <mbedtls/error.h>
#include <mbedtls/ssl.h>

#include <stdlib.h>
#include <string.h>

#include "crypto/certificate.h"
#include "platform/plat_time.h"
#include "util/log.h"

#define XRTC_DTLS_CLOSE_NOTIFY_MAX_ATTEMPTS 8

static const char kKeyingExtractorLabel[] = "EXTRACTOR-dtls_srtp";

// RFC 5764 §4.1.2：本工程仅协商 SHA1_80 与 SHA1_32。
static mbedtls_ssl_srtp_profile g_supported_srtp_profiles[] = {
    MBEDTLS_TLS_SRTP_AES128_CM_HMAC_SHA1_80,
    MBEDTLS_TLS_SRTP_AES128_CM_HMAC_SHA1_32,
    MBEDTLS_TLS_SRTP_UNSET,
};

// 指纹是十六进制文本，SDP 对端可能使用小写 hex；按大小写无关比较。
static bool fingerprint_equals_ignore_case(const char *a, const char *b) {
    while (*a != '\0' && *b != '\0') {
        char ca = *a;
        char cb = *b;
        if (ca >= 'A' && ca <= 'F')
            ca = (char)(ca | 0x20);
        if (cb >= 'A' && cb <= 'F')
            cb = (char)(cb | 0x20);
        if (ca != cb)
            return false;
        ++a;
        ++b;
    }
    return *a == *b;
}

typedef struct DtlsTimerState {
    uint64_t updated_ms;
    uint32_t intermediate_ms;
    uint32_t final_ms;
} DtlsTimerState;

typedef struct DtlsTlsKeys {
    uint8_t master_secret[XRTC_DTLS_MAX_MASTER_KEY_LEN];
    uint8_t rand_bytes[2 * XRTC_DTLS_MAX_RANDOM_BYTES_LEN];
    mbedtls_tls_prf_types tls_profile;
} DtlsTlsKeys;

struct XrtcDtlsSession {
    XrtcPlatMutex ssl_mu;      // 串行化全部 mbedTLS 调用（纪律：锁内不调公开接口）

    XrtcDtlsPacketSendFn packet_send;
    void *packet_send_user;
    XrtcDtlsOnStateChangeFn on_state_change;
    void *on_state_change_user;

    XrtcDtlsTransportState state;
    bool started;
    bool shutdown;

    // mbedTLS 资源。
    mbedtls_ssl_config ssl_cfg;
    mbedtls_ssl_context ssl_ctx;
    mbedtls_x509_crt cert;
    mbedtls_pk_context key;
    // 证书是否由本对象拥有（init 自生成）；借用外部证书时为 false。
    bool owns_certificate;

    char fingerprint[XRTC_DTLS_FINGERPRINT_BUF_LEN];

    // mbedTLS DTLS 重传定时状态。
    DtlsTimerState timer_state;

    // BIO 接收侧缓冲区。
    XrtcIoBuffer read_buffer;

    // 握手完成后保存 master secret + client/server random + tls_prf 类型。
    DtlsTlsKeys tls_keys;

    // 客户端握手定时器（仅 client）。
    XrtcTimerQueue *rtc_queue; // borrowed，由调用方注入
    XrtcTimerId timer_id;
    bool timer_active;
};

// ---- 前向声明 ----

static void change_state(XrtcDtlsSession *s, XrtcDtlsTransportState new_state);
static void cancel_handshake_timer(XrtcDtlsSession *s);
static bool drive_handshake_once(XrtcDtlsSession *s);
static bool shutdown_locked(XrtcDtlsSession *s);

// ---- mbedTLS BIO/定时器/密钥导出回调（C 风格签名） ----

static int on_send_cb(void *ctx, const unsigned char *buf, size_t len) {
    XrtcDtlsSession *s = (XrtcDtlsSession *)ctx;
    if (s == NULL || s->packet_send == NULL)
        return MBEDTLS_ERR_SSL_WANT_WRITE;
    if (!s->packet_send(buf, (uint32_t)len, s->packet_send_user))
        return MBEDTLS_ERR_SSL_WANT_WRITE;
    return (int)len;
}

static int on_recv_cb(void *ctx, unsigned char *buf, size_t len) {
    XrtcDtlsSession *s = (XrtcDtlsSession *)ctx;
    if (s == NULL)
        return MBEDTLS_ERR_SSL_WANT_READ;
    if (xrtc_iobuf_off(&s->read_buffer) >= xrtc_iobuf_len(&s->read_buffer))
        return MBEDTLS_ERR_SSL_WANT_READ;
    uint32_t read_bytes = 0;
    if (!xrtc_iobuf_read(&s->read_buffer, buf, (uint32_t)len, &read_bytes))
        return MBEDTLS_ERR_SSL_WANT_READ;
    if (read_bytes == 0)
        return MBEDTLS_ERR_SSL_WANT_READ;
    return (int)read_bytes;
}

static void on_set_timer_cb(void *ctx, uint32_t intermediate_ms,
                            uint32_t final_ms) {
    DtlsTimerState *state = (DtlsTimerState *)ctx;
    if (state == NULL)
        return;
    state->intermediate_ms = intermediate_ms;
    state->final_ms = final_ms;
    if (final_ms != 0)
        state->updated_ms = xrtc_plat_time_ms();
}

static int on_get_timer_cb(void *ctx) {
    DtlsTimerState *state = (DtlsTimerState *)ctx;
    if (state == NULL)
        return -1;
    if (state->final_ms == 0)
        return -1;
    const uint64_t elapsed = xrtc_plat_time_ms() - state->updated_ms;
    if (elapsed >= state->final_ms)
        return 2;
    if (elapsed >= state->intermediate_ms)
        return 1;
    return 0;
}

static void on_key_export_cb(void *ctx, mbedtls_ssl_key_export_type secret_type,
                             const unsigned char *secret, size_t secret_len,
                             const unsigned char client_random[32],
                             const unsigned char server_random[32],
                             mbedtls_tls_prf_types tls_prf_type) {
    XrtcDtlsSession *s = (XrtcDtlsSession *)ctx;
    if (s == NULL)
        return;
    if (secret_type != MBEDTLS_SSL_KEY_EXPORT_TLS12_MASTER_SECRET) {
        XRTC_LOGE("dtls: SRTP only supports TLS 1.2 master secret, got type=%d",
                  (int)secret_type);
        return;
    }
    if (secret_len != sizeof(s->tls_keys.master_secret)) {
        XRTC_LOGE("dtls: master secret length mismatch %zu != %zu", secret_len,
                  sizeof(s->tls_keys.master_secret));
        memset(s->tls_keys.master_secret, 0, sizeof(s->tls_keys.master_secret));
        return;
    }
    memcpy(s->tls_keys.master_secret, secret, secret_len);
    memcpy(s->tls_keys.rand_bytes, client_random,
           XRTC_DTLS_MAX_RANDOM_BYTES_LEN);
    memcpy(s->tls_keys.rand_bytes + XRTC_DTLS_MAX_RANDOM_BYTES_LEN,
           server_random, XRTC_DTLS_MAX_RANDOM_BYTES_LEN);
    s->tls_keys.tls_profile = tls_prf_type;
}

// ---- 生命周期 ----

XrtcDtlsSession *xrtc_dtls_create(void) {
    XrtcDtlsSession *s = (XrtcDtlsSession *)calloc(1, sizeof(*s));
    if (s == NULL)
        return NULL;
    xrtc_plat_mutex_init(&s->ssl_mu);
    mbedtls_ssl_config_init(&s->ssl_cfg);
    mbedtls_ssl_init(&s->ssl_ctx);
    mbedtls_x509_crt_init(&s->cert);
    mbedtls_pk_init(&s->key);
    xrtc_iobuf_init(&s->read_buffer, XRTC_DTLS_MTU);
    return s;
}

void xrtc_dtls_destroy(XrtcDtlsSession *s) {
    if (s == NULL)
        return;
    cancel_handshake_timer(s);
    mbedtls_ssl_free(&s->ssl_ctx);
    mbedtls_ssl_config_free(&s->ssl_cfg);
    // 仅释放本对象自生成的证书；借用外部证书时底层内存归调用方所有。
    if (s->owns_certificate)
        xrtc_cert_free(&s->cert, &s->key);
    xrtc_iobuf_deinit(&s->read_buffer);
    xrtc_plat_mutex_deinit(&s->ssl_mu);
    free(s);
}

bool xrtc_dtls_init(XrtcDtlsSession *s, XrtcTimerQueue *rtc_queue,
                    bool generate_rsa) {
    if (rtc_queue == NULL)
        return false;
    s->rtc_queue = rtc_queue;

    if (!xrtc_cert_create(generate_rsa, &s->cert, &s->key)) {
        XRTC_LOGE("dtls: create cert+key failed");
        return false;
    }
    s->owns_certificate = true;

    if (!xrtc_cert_fingerprint(&s->cert, s->fingerprint)) {
        XRTC_LOGE("dtls: compute fingerprint failed");
        return false;
    }
    return true;
}

bool xrtc_dtls_init_borrowed_cert(XrtcDtlsSession *s,
                                  XrtcTimerQueue *rtc_queue,
                                  mbedtls_x509_crt *cert,
                                  mbedtls_pk_context *key) {
    if (rtc_queue == NULL || cert == NULL || key == NULL)
        return false;
    s->rtc_queue = rtc_queue;

    // 借用调用方证书：浅引用 mbedTLS 上下文，析构时不释放。
    s->cert = *cert;
    s->key = *key;
    s->owns_certificate = false;

    if (!xrtc_cert_fingerprint(&s->cert, s->fingerprint)) {
        XRTC_LOGE("dtls: compute borrowed fingerprint failed");
        return false;
    }
    return true;
}

void xrtc_dtls_set_packet_send(XrtcDtlsSession *s, XrtcDtlsPacketSendFn fn,
                               void *user) {
    xrtc_plat_mutex_lock(&s->ssl_mu);
    s->packet_send = fn;
    s->packet_send_user = user;
    xrtc_plat_mutex_unlock(&s->ssl_mu);
}

void xrtc_dtls_set_on_state_change(XrtcDtlsSession *s,
                                   XrtcDtlsOnStateChangeFn fn, void *user) {
    xrtc_plat_mutex_lock(&s->ssl_mu);
    s->on_state_change = fn;
    s->on_state_change_user = user;
    xrtc_plat_mutex_unlock(&s->ssl_mu);
}

// ---- 握手驱动 ----

// 客户端握手重传定时器回调（XrtcTimerCb 签名）。
static void handshake_timer_cb(void *user) {
    XrtcDtlsSession *s = (XrtcDtlsSession *)user;
    (void)drive_handshake_once(s);
}

bool xrtc_dtls_start(XrtcDtlsSession *s, bool is_server) {
    xrtc_plat_mutex_lock(&s->ssl_mu);
    if (s->started) {
        xrtc_plat_mutex_unlock(&s->ssl_mu);
        return true;
    }
    s->started = true;

    if (mbedtls_ssl_config_defaults(
            &s->ssl_cfg,
            is_server ? MBEDTLS_SSL_IS_SERVER : MBEDTLS_SSL_IS_CLIENT,
            MBEDTLS_SSL_TRANSPORT_DATAGRAM,
            MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
        XRTC_LOGE("dtls: ssl_config_defaults failed");
        goto fail;
    }
    mbedtls_ssl_conf_authmode(&s->ssl_cfg, MBEDTLS_SSL_VERIFY_OPTIONAL);

    if (mbedtls_ssl_conf_own_cert(&s->ssl_cfg, &s->cert, &s->key) != 0) {
        XRTC_LOGE("dtls: conf_own_cert failed");
        goto fail;
    }

    // 禁用 HelloVerifyRequest 防 DoS（依赖 ICE consent freshness）。
    mbedtls_ssl_conf_dtls_cookies(&s->ssl_cfg, NULL, NULL, NULL);

#if defined(MBEDTLS_SSL_DTLS_SRTP)
    if (mbedtls_ssl_conf_dtls_srtp_protection_profiles(
            &s->ssl_cfg, g_supported_srtp_profiles) != 0) {
        XRTC_LOGE("dtls: conf_dtls_srtp_protection_profiles failed");
        goto fail;
    }
#else
    XRTC_LOGE("dtls: mbedtls built without MBEDTLS_SSL_DTLS_SRTP");
    goto fail;
#endif

    if (mbedtls_ssl_setup(&s->ssl_ctx, &s->ssl_cfg) != 0) {
        XRTC_LOGE("dtls: ssl_setup failed");
        goto fail;
    }
    mbedtls_ssl_set_mtu(&s->ssl_ctx, (uint16_t)XRTC_DTLS_MTU);
    mbedtls_ssl_set_bio(&s->ssl_ctx, s, &on_send_cb, &on_recv_cb, NULL);
    mbedtls_ssl_set_export_keys_cb(&s->ssl_ctx, &on_key_export_cb, s);
    mbedtls_ssl_set_timer_cb(&s->ssl_ctx, &s->timer_state, &on_set_timer_cb,
                             &on_get_timer_cb);

    XRTC_LOGI("dtls: started role=%s mbedtls=%s",
              is_server ? "server" : "client", MBEDTLS_VERSION_STRING);

    if (!is_server) {
        // 客户端：100ms 后启动周期 200ms 重传定时器，直到握手完成。
        s->timer_id = xrtc_tq_add(s->rtc_queue, XRTC_DTLS_TIMER_START_DELAY_MS,
                                  XRTC_DTLS_TRANSMISSION_INTERVAL_MS,
                                  handshake_timer_cb, s);
        s->timer_active = true;
    }

    xrtc_plat_mutex_unlock(&s->ssl_mu);
    change_state(s, XRTC_DTLS_CONNECTING);
    return true;

fail:
    xrtc_plat_mutex_unlock(&s->ssl_mu);
    return false;
}

static bool handshake_complete(XrtcDtlsSession *s) {
    return mbedtls_ssl_is_handshake_over(&s->ssl_ctx) != 0;
}

static void cancel_handshake_timer(XrtcDtlsSession *s) {
    if (s->timer_active && s->rtc_queue != NULL)
        (void)xrtc_tq_cancel(s->rtc_queue, s->timer_id);
    s->timer_active = false;
}

static bool drive_handshake_once(XrtcDtlsSession *s) {
    bool notify_connected = false;
    bool notify_failed = false;
    xrtc_plat_mutex_lock(&s->ssl_mu);
    if (s->shutdown) {
        xrtc_plat_mutex_unlock(&s->ssl_mu);
        return false;
    }
    int ret;
    do {
        ret = mbedtls_ssl_handshake(&s->ssl_ctx);
        if (ret != MBEDTLS_ERR_SSL_WANT_WRITE)
            break;
    } while (true);

    if (ret == 0) {
        notify_connected = true;
        cancel_handshake_timer(s);
    } else if (ret == MBEDTLS_ERR_SSL_WANT_READ ||
               ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
        xrtc_plat_mutex_unlock(&s->ssl_mu);
        return true; // 等数据到来 / 下一次重传周期。
    } else {
        char err_str[256];
        mbedtls_strerror(ret, err_str, sizeof(err_str));
        XRTC_LOGW("dtls: handshake failed ret=-0x%04x %s", -ret, err_str);
        xrtc_iobuf_reset(&s->read_buffer);
        notify_failed = true;
        cancel_handshake_timer(s);
    }
    xrtc_plat_mutex_unlock(&s->ssl_mu);

    // 状态回调在锁外触发（见 change_state 注释）。
    if (notify_connected) {
        change_state(s, XRTC_DTLS_CONNECTED);
        return true;
    }
    if (notify_failed) {
        change_state(s, XRTC_DTLS_FAILED);
        return false;
    }
    return false;
}

bool xrtc_dtls_process_packet(XrtcDtlsSession *s, uint8_t *data, int32_t *len) {
    if (data == NULL || len == NULL)
        return false;
    if (!s->started)
        return false;
    if (s->shutdown) {
        *len = 0;
        return true;
    }

    bool handshake_completed = false;
    bool fail = false;
    xrtc_plat_mutex_lock(&s->ssl_mu);

    xrtc_iobuf_reset(&s->read_buffer);
    if (!xrtc_iobuf_write(&s->read_buffer, data, (uint32_t)*len)) {
        xrtc_plat_mutex_unlock(&s->ssl_mu);
        *len = 0;
        return false;
    }

    uint8_t app_buf[XRTC_DTLS_MTU];
    int32_t read_bytes = 0;
    bool iterate = true;
    while (iterate &&
           xrtc_iobuf_off(&s->read_buffer) < xrtc_iobuf_len(&s->read_buffer)) {
        const int ssl_ret = mbedtls_ssl_read(
            &s->ssl_ctx, app_buf + read_bytes,
            sizeof(app_buf) - (size_t)read_bytes);
        if (ssl_ret > 0) {
            read_bytes += ssl_ret;
        } else if (ssl_ret == 0 ||
                   ssl_ret == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
            XRTC_LOGD("dtls: peer close_notify");
            (void)shutdown_locked(s); // 锁内走无锁变体（见头注释纪律）
            iterate = false;
        } else if (ssl_ret == MBEDTLS_ERR_SSL_WANT_READ ||
                   ssl_ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
            iterate = false;
        } else {
            char err_str[256];
            mbedtls_strerror(ssl_ret, err_str, sizeof(err_str));
            XRTC_LOGW("dtls: ssl_read err=-0x%04x %s", -ssl_ret, err_str);
            mbedtls_ssl_session_reset(&s->ssl_ctx);
            xrtc_iobuf_reset(&s->read_buffer);
            read_bytes = 0;
            fail = true;
            iterate = false;
        }
    }

    if (read_bytes > 0)
        memcpy(data, app_buf, (size_t)read_bytes);

    if (handshake_complete(s)) {
        xrtc_iobuf_reset(&s->read_buffer);
        handshake_completed = true;
        cancel_handshake_timer(s);
    }

    *len = read_bytes;
    xrtc_plat_mutex_unlock(&s->ssl_mu);

    // 状态回调在锁外触发：上层初始化 SRTP/SCTP 时不能再持有 ssl_mu，
    // 否则与 usrsctp 内部线程可能死锁（ABBA：ssl_mu vs usrsctp 全局锁）。
    if (handshake_completed)
        change_state(s, XRTC_DTLS_CONNECTED);
    return !fail;
}

bool xrtc_dtls_put_application_data(XrtcDtlsSession *s, const uint8_t *data,
                                    int32_t len) {
    if (data == NULL || len < 0)
        return false;
    if (s->shutdown)
        return false;
    xrtc_plat_mutex_lock(&s->ssl_mu);

    int32_t written = 0;
    bool ok = true;
    while (written < len) {
        const int max_payload =
            mbedtls_ssl_get_max_out_record_payload(&s->ssl_ctx);
        if (max_payload <= 0) {
            ok = false;
            break;
        }
        const int32_t write_len = (len - written) < max_payload
                                      ? (len - written)
                                      : (int32_t)max_payload;
        const int ssl_ret =
            mbedtls_ssl_write(&s->ssl_ctx, data + written, (size_t)write_len);
        if (ssl_ret > 0) {
            written += ssl_ret;
        } else if (ssl_ret == MBEDTLS_ERR_SSL_WANT_READ ||
                   ssl_ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
            ok = false;
            break;
        } else {
            char err_str[256];
            mbedtls_strerror(ssl_ret, err_str, sizeof(err_str));
            XRTC_LOGW("dtls: ssl_write err=-0x%04x %s", -ssl_ret, err_str);
            ok = false;
            break;
        }
    }
    xrtc_plat_mutex_unlock(&s->ssl_mu);
    return ok && written == len;
}

// 无锁变体：调用方须持 ssl_mu。
static bool shutdown_locked(XrtcDtlsSession *s) {
    bool notify_closed = false;
    if (s->shutdown)
        return true;
    for (int i = 0; i < XRTC_DTLS_CLOSE_NOTIFY_MAX_ATTEMPTS; ++i) {
        const int ret = mbedtls_ssl_close_notify(&s->ssl_ctx);
        if (ret == 0)
            break;
        if (ret == MBEDTLS_ERR_SSL_WANT_READ ||
            ret == MBEDTLS_ERR_SSL_WANT_WRITE)
            continue;
        char err_str[256];
        mbedtls_strerror(ret, err_str, sizeof(err_str));
        XRTC_LOGW("dtls: close_notify failed ret=-0x%04x %s", -ret, err_str);
        break;
    }
    s->shutdown = true;
    cancel_handshake_timer(s);
    notify_closed = true;
    (void)notify_closed;
    return true;
}

bool xrtc_dtls_shutdown(XrtcDtlsSession *s) {
    xrtc_plat_mutex_lock(&s->ssl_mu);
    (void)shutdown_locked(s);
    xrtc_plat_mutex_unlock(&s->ssl_mu);
    change_state(s, XRTC_DTLS_CLOSED);
    return true;
}

bool xrtc_dtls_local_fingerprint(XrtcDtlsSession *s, char *out,
                                 uint32_t out_len) {
    if (out == NULL)
        return false;
    xrtc_plat_mutex_lock(&s->ssl_mu);
    const size_t copy_len = strlen(s->fingerprint) + 1;
    bool ok = out_len >= copy_len;
    if (ok)
        memcpy(out, s->fingerprint, copy_len);
    xrtc_plat_mutex_unlock(&s->ssl_mu);
    return ok;
}

mbedtls_x509_crt *xrtc_dtls_certificate(XrtcDtlsSession *s) {
    return &s->cert;
}

mbedtls_pk_context *xrtc_dtls_private_key(XrtcDtlsSession *s) {
    return &s->key;
}

bool xrtc_dtls_verify_remote_fingerprint(XrtcDtlsSession *s,
                                         const char *expected) {
    if (expected == NULL)
        return false;
    const size_t expected_len = strlen(expected);
    mbedtls_md_type_t hash_type;
    if (expected_len == 95)
        hash_type = MBEDTLS_MD_SHA256;
    else if (expected_len == 143)
        hash_type = MBEDTLS_MD_SHA384;
    else if (expected_len == 191)
        hash_type = MBEDTLS_MD_SHA512;
    else
        return false;

    xrtc_plat_mutex_lock(&s->ssl_mu);
    bool ok = false;
    const mbedtls_x509_crt *peer = mbedtls_ssl_get_peer_cert(&s->ssl_ctx);
    if (peer != NULL) {
        char actual[XRTC_DTLS_FINGERPRINT_BUF_LEN];
        if (xrtc_cert_fingerprint_with_type((mbedtls_x509_crt *)peer, hash_type,
                                            actual)) {
            ok = fingerprint_equals_ignore_case(expected, actual);
        }
    }
    xrtc_plat_mutex_unlock(&s->ssl_mu);
    return ok;
}

bool xrtc_dtls_populate_keying_material(XrtcDtlsSession *s,
                                        XrtcDtlsKeyingMaterial *out) {
    if (out == NULL)
        return false;
    xrtc_plat_mutex_lock(&s->ssl_mu);
    bool ok = false;

    uint8_t buf[XRTC_DTLS_MAX_SRTP_MASTER_KEY_LEN * 2 +
                XRTC_DTLS_MAX_SRTP_SALT_KEY_LEN * 2];
    memset(buf, 0, sizeof(buf));
    if (mbedtls_ssl_tls_prf(s->tls_keys.tls_profile, s->tls_keys.master_secret,
                            sizeof(s->tls_keys.master_secret),
                            kKeyingExtractorLabel, s->tls_keys.rand_bytes,
                            sizeof(s->tls_keys.rand_bytes), buf,
                            sizeof(buf)) == 0) {
        uint32_t offset = 0;
        memcpy(out->client_write_key, buf + offset,
               XRTC_DTLS_MAX_SRTP_MASTER_KEY_LEN);
        offset += XRTC_DTLS_MAX_SRTP_MASTER_KEY_LEN;
        memcpy(out->server_write_key, buf + offset,
               XRTC_DTLS_MAX_SRTP_MASTER_KEY_LEN);
        offset += XRTC_DTLS_MAX_SRTP_MASTER_KEY_LEN;
        memcpy(out->client_write_key + XRTC_DTLS_MAX_SRTP_MASTER_KEY_LEN,
               buf + offset, XRTC_DTLS_MAX_SRTP_SALT_KEY_LEN);
        offset += XRTC_DTLS_MAX_SRTP_SALT_KEY_LEN;
        memcpy(out->server_write_key + XRTC_DTLS_MAX_SRTP_MASTER_KEY_LEN,
               buf + offset, XRTC_DTLS_MAX_SRTP_SALT_KEY_LEN);
        ok = true;
    }
    if (ok) {
        ok = false;
#if defined(MBEDTLS_SSL_DTLS_SRTP)
        mbedtls_dtls_srtp_info negotiated;
        mbedtls_ssl_get_dtls_srtp_negotiation_result(&s->ssl_ctx, &negotiated);
        switch (negotiated.MBEDTLS_PRIVATE(chosen_dtls_srtp_profile)) {
        case MBEDTLS_TLS_SRTP_AES128_CM_HMAC_SHA1_80:
            out->srtp_profile = XRTC_SRTP_AES128_CM_HMAC_SHA1_80;
            ok = true;
            break;
        case MBEDTLS_TLS_SRTP_AES128_CM_HMAC_SHA1_32:
            out->srtp_profile = XRTC_SRTP_AES128_CM_HMAC_SHA1_32;
            ok = true;
            break;
        default:
            break;
        }
#endif
    }
    xrtc_plat_mutex_unlock(&s->ssl_mu);
    return ok;
}

static void change_state(XrtcDtlsSession *s, XrtcDtlsTransportState new_state) {
    XrtcDtlsOnStateChangeFn fn;
    void *fn_user;
    xrtc_plat_mutex_lock(&s->ssl_mu);
    if (s->state == new_state) {
        xrtc_plat_mutex_unlock(&s->ssl_mu);
        return;
    }
    s->state = new_state;
    fn = s->on_state_change;
    fn_user = s->on_state_change_user;
    xrtc_plat_mutex_unlock(&s->ssl_mu);
    // 回调必须在锁外执行：上层（pc）在回调里做 SRTP/SCTP 等重量级初始化，
    // 持锁执行会阻塞 mbedtls 读路径并可能与 usrsctp 内部线程形成死锁。
    if (fn != NULL)
        fn(new_state, fn_user);
}
