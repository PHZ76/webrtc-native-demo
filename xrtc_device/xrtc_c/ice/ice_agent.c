// ice_agent.c — ICE 传输与 RFC 5764 边界分流实现。
//
// 以候选对为发送单位：STUN 检查选定一个本地 socket 与远端地址后，DTLS、
// SRTP/SRTCP 与 SCTP/DTLS 都复用该对。所有收包路径先在此完成 RFC 5764
// 分流；明文媒体才向上交付，确保上层永不接触 STUN 或密文数据。

#include "ice/ice_agent.h"

#include <stdlib.h>
#include <string.h>

#include "crypto/certificate.h"
#include "ice/ice_utils.h"
#include "net/dns_resolver.h"
#include "platform/plat_netiface.h"
#include "util/io_buffer.h"
#include "util/log.h"
#include "util/random.h"

// ---- 常量与容量上限 ----

// SRTP 原地加密的缓冲尾部预留（覆盖 AES_CM_HMAC_SHA1_80 的 10B auth tag）。
#define SRTP_TAIL_RESERVE 32
// DTLS 启动前到达的入站 DTLS 包缓存上限（防握手乱序丢包）。
#define MAX_PENDING_DTLS_PACKETS 8
// RFC 8445 §7.2.5.1 / §7.3.1.1：角色冲突错误码。
#define STUN_ERROR_ROLE_CONFLICT 487

// 固定容量上限（超出时丢弃并告警）。
#define MAX_LOCAL_SOCKETS 16
#define MAX_LOCAL_CANDIDATES 32
#define MAX_REMOTE_CANDIDATES 32
#define MAX_STUN_SERVERS 8
#define MAX_PAIRS 64
#define MAX_TRIGGERED_CHECKS 64
// ufrag/pwd 缓冲长度，与 SDP 层对齐（128）。
#define UFRAG_BUF_LEN 128
#define PWD_BUF_LEN 128
#define FINGERPRINT_BUF_LEN 256
// STUN 消息序列化与 SRTP 加解密的工作缓冲（MTU 内报文足够）。
#define WORK_BUF_LEN 2048

// RFC 5764 首字节分流谓词。
static bool is_rtp_or_rtcp(uint8_t b0) { return b0 >= 128 && b0 <= 191; }
static bool is_rtcp_payload_type(uint8_t pt) { return pt >= 192 && pt <= 223; }

// ---- 内部类型 ----

typedef struct XrtcLocalHostSocket {
    XrtcIceCandidateInfo candidate;
    XrtcUdpTransport *transport;   // owned
    XrtcIceAgent *agent;           // back-pointer：UDP 回调定位 agent
} XrtcLocalHostSocket;

// DNS 回调的生命周期令牌：Close 在锁内置 false；回调必须持同一把锁检查
// 标志并使用 agent。引用计数保证迟到的 DNS 回调完成前令牌不被释放。
typedef struct XrtcDnsAliveToken {
    XrtcPlatMutex mu;
    bool alive;
    uint32_t refs;
} XrtcDnsAliveToken;

typedef struct XrtcPendingDtlsPacket {
    uint8_t *bytes; // owned
    uint32_t len;
} XrtcPendingDtlsPacket;

struct XrtcIceAgent {
    XrtcEventLoop *loop; // owned
    XrtcLocalHostSocket local_sockets[MAX_LOCAL_SOCKETS];
    uint32_t local_socket_count;

    char local_ufrag[UFRAG_BUF_LEN];
    char local_pwd[PWD_BUF_LEN];
    char remote_ufrag[UFRAG_BUF_LEN];
    char remote_pwd[PWD_BUF_LEN];

    // 递归互斥锁，保护内部状态与候选表。
    XrtcPlatMutex mu;
    XrtcIceCandidateInfo local_candidates[MAX_LOCAL_CANDIDATES];
    uint32_t local_candidate_count;
    XrtcIceCandidateInfo remote_candidates[MAX_REMOTE_CANDIDATES];
    uint32_t remote_candidate_count;
    XrtcSocketAddress stun_servers[MAX_STUN_SERVERS];
    uint32_t stun_server_count;

    // 候选对对象池 + 稳定指针数组（排序只动指针数组，对象地址不变）。
    XrtcIceCandidatePair pair_pool[MAX_PAIRS];
    bool pair_slot_used[MAX_PAIRS];
    XrtcIceCandidatePair *pairs[MAX_PAIRS];
    uint32_t pair_count;
    XrtcIceCandidatePair *triggered_checks[MAX_TRIGGERED_CHECKS];
    uint32_t triggered_check_count;

    XrtcIceCandidatePair *nominated_pair;
    bool application_data_confirmed;
    bool keep_alive_started;
    bool is_controlling;
    // Start 已调用、候选收集已开启；此后 AddStunServer 需补跑 srflx 收集。
    bool gathering_started;
    uint64_t tie_breaker;
    // ICE 代际标记（当前固定为 0）。
    uint32_t generation;
    XrtcTimerQueue *rtc_queue; // borrowed，创建 DTLS 会话时传入

    XrtcIceOnDataFn on_data;
    void *on_data_user;
    XrtcIceOnStateFn on_state;
    void *on_state_user;
    XrtcIceOnCandidateFn on_local_cand;
    void *on_local_cand_user;

    XrtcIceAgentState state;

    // ---- DTLS / SRTP（ICE 边界安全层） ----
    XrtcDtlsSession *dtls; // owned
    XrtcSrtpSession srtp;
    bool srtp_ready;
    // 跨会话复用的长期证书：所有权在 agent，保证 a=fingerprint 稳定不变。
    mbedtls_x509_crt owned_cert;
    mbedtls_pk_context owned_key;
    bool certificate_ready;
    char remote_fingerprint[FINGERPRINT_BUF_LEN];
    bool dtls_local_is_server;
    bool dtls_started;
    bool dtls_ready; // Start 成功，入站 DTLS 可直接处理
    XrtcPendingDtlsPacket pending_dtls[MAX_PENDING_DTLS_PACKETS];
    uint32_t pending_dtls_count;
    XrtcIceOnDtlsStateFn on_dtls_state;
    void *on_dtls_state_user;
    XrtcIceOnSctpDataFn on_sctp_data;
    void *on_sctp_data_user;

    XrtcDnsAliveToken *alive; // owned（引用计数）

    XrtcElTimerId check_timer;      // 0 = 未启动
    XrtcElTimerId keep_alive_timer; // 0 = 未启动

    uint64_t check_start_at_ms;
    uint64_t disconnected_at_ms;
    uint64_t last_data_at_ms;
};

static uint64_t now_ms(void) { return xrtc_plat_time_ms(); }

// ---- 状态迁移表（集中在此，调用侧只请求迁移） ----

const char *xrtc_ice_state_name(XrtcIceAgentState s) {
    switch (s) {
        case XRTC_ICE_NEW:              return "New";
        case XRTC_ICE_CHECK_CONNECTION: return "CheckConnection";
        case XRTC_ICE_CONNECTED:        return "Connected";
        case XRTC_ICE_NOMINATING:       return "Nominating";
        case XRTC_ICE_READY:            return "Ready";
        case XRTC_ICE_DISCONNECTED:     return "Disconnected";
        case XRTC_ICE_FAILED:           return "Failed";
        case XRTC_ICE_CLOSED:           return "Closed";
    }
    return "?";
}

bool xrtc_ice_state_can_transition(XrtcIceAgentState from,
                                   XrtcIceAgentState to) {
    if (to == XRTC_ICE_CLOSED) {
        return true; // 任意状态可关闭。
    }
    if (from == XRTC_ICE_CLOSED) {
        return false;
    }
    if (to == XRTC_ICE_FAILED) {
        return from != XRTC_ICE_FAILED;
    }
    switch (from) {
        case XRTC_ICE_NEW:
            return to == XRTC_ICE_CHECK_CONNECTION;
        case XRTC_ICE_CHECK_CONNECTION:
            return to == XRTC_ICE_CHECK_CONNECTION ||
                   to == XRTC_ICE_CONNECTED;
        case XRTC_ICE_CONNECTED:
            return to == XRTC_ICE_NOMINATING;
        case XRTC_ICE_NOMINATING:
            return to == XRTC_ICE_READY;
        case XRTC_ICE_READY:
            return to == XRTC_ICE_READY || to == XRTC_ICE_DISCONNECTED;
        case XRTC_ICE_DISCONNECTED:
            // 收到入站包自愈回 READY；超过宽限期则走终态 FAILED（由上方
            // to == FAILED 的通用分支放行）。
            return to == XRTC_ICE_READY;
        case XRTC_ICE_FAILED:
        case XRTC_ICE_CLOSED:
            return false;
        default:
            return false;
    }
}

// ---- DNS 令牌 ----

static XrtcDnsAliveToken *token_create(void) {
    XrtcDnsAliveToken *t = (XrtcDnsAliveToken *)calloc(1, sizeof(*t));
    if (t == NULL)
        return NULL;
    xrtc_plat_mutex_init(&t->mu);
    t->alive = true;
    t->refs = 1; // agent 自持一份
    return t;
}

static void token_grab(XrtcDnsAliveToken *t) {
    xrtc_plat_mutex_lock(&t->mu);
    ++t->refs;
    xrtc_plat_mutex_unlock(&t->mu);
}

static void token_release(XrtcDnsAliveToken *t) {
    xrtc_plat_mutex_lock(&t->mu);
    const bool last = (--t->refs == 0);
    xrtc_plat_mutex_unlock(&t->mu);
    if (last) {
        xrtc_plat_mutex_deinit(&t->mu);
        free(t);
    }
}

static void token_kill(XrtcDnsAliveToken *t) {
    xrtc_plat_mutex_lock(&t->mu);
    t->alive = false;
    xrtc_plat_mutex_unlock(&t->mu);
}

// ---- 地址转换 ----

static void sockaddr_to_stun(const XrtcSocketAddress *sa,
                             XrtcStunIpAddress *out) {
    memset(out, 0, sizeof(*out));
    if (xrtc_addr_is_ipv6(sa)) {
        const struct sockaddr_in6 *sa6 =
            (const struct sockaddr_in6 *)&sa->ss;
        out->family = XRTC_STUN_IP_V6;
        out->port = xrtc_addr_port(sa);
        memcpy(out->address, &sa6->sin6_addr, 16);
    } else {
        const struct sockaddr_in *sa4 = (const struct sockaddr_in *)&sa->ss;
        out->family = XRTC_STUN_IP_V4;
        out->port = xrtc_addr_port(sa);
        memcpy(out->address, &sa4->sin_addr, 4);
    }
}

static uint16_t to_be16(uint16_t v) {
    return (uint16_t)((v >> 8) | (v << 8));
}

static void stun_to_sockaddr(const XrtcStunIpAddress *a,
                             XrtcSocketAddress *out) {
    memset(out, 0, sizeof(*out));
    // sin_port 需网络字节序（stun 字段为主机字节序）。
    if (a->family == XRTC_STUN_IP_V6) {
        struct sockaddr_in6 *sa6 = (struct sockaddr_in6 *)&out->ss;
        sa6->sin6_family = AF_INET6;
        sa6->sin6_port = to_be16(a->port);
        memcpy(&sa6->sin6_addr, a->address, 16);
        out->len = sizeof(struct sockaddr_in6);
    } else {
        struct sockaddr_in *sa4 = (struct sockaddr_in *)&out->ss;
        sa4->sin_family = AF_INET;
        sa4->sin_port = to_be16(a->port);
        memcpy(&sa4->sin_addr, a->address, 4);
        out->len = sizeof(struct sockaddr_in);
    }
}

// ---- STUN 序列化辅助：两遍式（先探测长度再写出） ----

static uint32_t serialize_stun(const XrtcStunMessage *msg,
                               const uint8_t *password, uint32_t password_len,
                               bool mi, uint8_t *buf, uint32_t cap) {
    uint32_t need = 0;
    if (!xrtc_stun_serialize(msg, password, password_len, mi, true,
                             NULL, &need)) {
        return 0;
    }
    if (need > cap)
        return 0;
    uint32_t actual = cap;
    if (!xrtc_stun_serialize(msg, password, password_len, mi, true,
                             buf, &actual)) {
        return 0;
    }
    return actual;
}

// ---- 前向声明 ----

static void transition_to(XrtcIceAgent *a, XrtcIceAgentState new_state);
static void nominate_best_pair(XrtcIceAgent *a);
static void start_keep_alive(XrtcIceAgent *a);
static bool send_binding_request(XrtcIceAgent *a, XrtcIceCandidatePair *pair,
                                 bool with_use_candidate);
static bool send_binding_indication(XrtcIceAgent *a,
                                    XrtcIceCandidatePair *pair);
static void try_start_dtls(XrtcIceAgent *a);
static void handle_packet(XrtcIceAgent *a, XrtcUdpTransport *recv_transport,
                          const uint8_t *data, uint32_t len,
                          const XrtcSocketAddress *from);
static void gather_host_candidates(XrtcIceAgent *a);
static void gather_srflx_candidates(XrtcIceAgent *a);
static XrtcIceCandidatePair *select_highest_priority_succeeded(XrtcIceAgent *a);
static void close_reset_flags(void *user);
static XrtcIceCandidatePair *pair_alloc(XrtcIceAgent *a);
static XrtcUdpTransport *find_transport_for_local(
        XrtcIceAgent *a, const XrtcSocketAddress *local_addr);
static bool is_stun_packet(const uint8_t *data, uint32_t len);
static void handle_stun_packet(XrtcIceAgent *a,
                               XrtcUdpTransport *recv_transport,
                               const uint8_t *data, uint32_t len,
                               const XrtcSocketAddress *from);
static void handle_dtls_packet(XrtcIceAgent *a,
                               XrtcUdpTransport *recv_transport,
                               const uint8_t *data, uint32_t len,
                               const XrtcSocketAddress *from);
static void handle_media_packet(XrtcIceAgent *a,
                                XrtcUdpTransport *recv_transport,
                                const uint8_t *data, uint32_t len,
                                const XrtcSocketAddress *from);
static void on_stun_binding_request(XrtcIceAgent *a,
                                    XrtcUdpTransport *recv_transport,
                                    const uint8_t *data, uint32_t len,
                                    const XrtcSocketAddress *from);
static void on_stun_binding_success(XrtcIceAgent *a,
                                    XrtcUdpTransport *recv_transport,
                                    const uint8_t *data, uint32_t len,
                                    const XrtcSocketAddress *from);
static void on_stun_binding_error(XrtcIceAgent *a,
                                  XrtcUdpTransport *recv_transport,
                                  const uint8_t *data, uint32_t len,
                                  const XrtcSocketAddress *from);

// ---- 生命周期 ----

XrtcIceAgent *xrtc_ice_create(void) {
    XrtcIceAgent *a = (XrtcIceAgent *)calloc(1, sizeof(*a));
    if (a == NULL)
        return NULL;
    a->tie_breaker = xrtc_random_u64();
    mbedtls_x509_crt_init(&a->owned_cert);
    mbedtls_pk_init(&a->owned_key);
    xrtc_plat_mutex_init_recursive(&a->mu);
    a->alive = token_create();
    if (a->alive == NULL) {
        free(a);
        return NULL;
    }
    return a;
}

// 首次调用生成 agent 长期持有的 ECDSA P-256 证书；之后幂等。
static bool ensure_certificate(XrtcIceAgent *a) {
    if (a->certificate_ready)
        return true;
    if (!xrtc_cert_create(false, &a->owned_cert, &a->owned_key)) {
        XRTC_LOGE("ice: create long-lived cert+key failed");
        return false;
    }
    a->certificate_ready = true;
    return true;
}

static bool dtls_send_packet(const uint8_t *data, uint32_t len, void *user) {
    return xrtc_ice_send_data((XrtcIceAgent *)user, data, len);
}

static void on_dtls_state_cb(XrtcDtlsTransportState state, void *user);

// 用 agent 长期证书（借用）创建并接线一个新 DTLS 会话。
static bool create_borrowed_dtls_session(XrtcIceAgent *a) {
    if (!ensure_certificate(a) || a->rtc_queue == NULL)
        return false;
    XrtcDtlsSession *session = xrtc_dtls_create();
    if (session == NULL)
        return false;
    if (!xrtc_dtls_init_borrowed_cert(session, a->rtc_queue, &a->owned_cert,
                                      &a->owned_key)) {
        XRTC_LOGE("ice: borrowed-cert DTLS init failed");
        xrtc_dtls_destroy(session);
        return false;
    }
    xrtc_dtls_set_packet_send(session, dtls_send_packet, a);
    xrtc_dtls_set_on_state_change(session, on_dtls_state_cb, a);
    a->dtls = session;
    return true;
}

bool xrtc_ice_init(XrtcIceAgent *a, XrtcTimerQueue *rtc_queue) {
    a->rtc_queue = rtc_queue;
    a->loop = xrtc_el_create();
    if (a->loop == NULL) {
        XRTC_LOGE("ice: event loop create failed");
        return false;
    }
    if (a->local_ufrag[0] == '\0') {
        xrtc_ice_generate_ufrag(a->local_ufrag, sizeof(a->local_ufrag), 8);
        xrtc_ice_generate_pwd(a->local_pwd, sizeof(a->local_pwd), 24);
    }
    // DTLS 会话随 ICE 创建；证书由 agent 长期持有（ECDSA P-256），会话仅
    // 借用——指纹不变。握手延迟到 ICE 连通且远端指纹就绪后触发。
    if (!create_borrowed_dtls_session(a)) {
        XRTC_LOGE("ice: dtls init failed");
        return false;
    }
    return true;
}

void xrtc_ice_destroy(XrtcIceAgent *a) {
    if (a == NULL)
        return;
    xrtc_ice_close(a);
    if (a->dtls != NULL) {
        xrtc_dtls_destroy(a->dtls);
        a->dtls = NULL;
    }
    if (a->srtp_ready) {
        xrtc_srtp_deinit(&a->srtp);
        a->srtp_ready = false;
    }
    // 长期证书在此统一释放；借用它的 DtlsSession 均不持有所有权。
    xrtc_cert_free(&a->owned_cert, &a->owned_key);
    for (uint32_t i = 0; i < a->pending_dtls_count; ++i) {
        free(a->pending_dtls[i].bytes);
    }
    if (a->alive != NULL) {
        token_release(a->alive);
    }
    xrtc_plat_mutex_deinit(&a->mu);
    free(a);
}

// ---- 公开属性与回调注册 ----

const char *xrtc_ice_local_ufrag(XrtcIceAgent *a) { return a->local_ufrag; }
const char *xrtc_ice_local_pwd(XrtcIceAgent *a) { return a->local_pwd; }

bool xrtc_ice_local_dtls_fingerprint(XrtcIceAgent *a, char *out,
                                     uint32_t out_cap) {
    if (out_cap < FINGERPRINT_BUF_LEN)
        return false;
    return a->dtls != NULL &&
           xrtc_dtls_local_fingerprint(a->dtls, out, out_cap);
}

void xrtc_ice_set_remote_dtls_parameters(XrtcIceAgent *a,
                                         const char *fingerprint,
                                         bool remote_is_active) {
    xrtc_plat_mutex_lock(&a->mu);
    // 重协商期间服务端每轮 offer 都会重复下发同一 DTLS 参数；值未变化时
    // 跳过（保持 dtls_started 状态不被重置，也避免无意义的再次尝试）。
    const bool same =
        strcmp(a->remote_fingerprint, fingerprint != NULL ? fingerprint : "") ==
            0 &&
        a->dtls_local_is_server == remote_is_active;
    if (!same) {
        snprintf(a->remote_fingerprint, sizeof(a->remote_fingerprint), "%s",
                 fingerprint != NULL ? fingerprint : "");
        a->dtls_local_is_server = remote_is_active;
    }
    xrtc_plat_mutex_unlock(&a->mu);
    if (same)
        return;
    // 若 ICE 已连通（远端参数晚于连通到达），立即补启动。
    try_start_dtls(a);
}

void xrtc_ice_set_on_dtls_state(XrtcIceAgent *a, XrtcIceOnDtlsStateFn fn,
                                void *user) {
    xrtc_plat_mutex_lock(&a->mu);
    a->on_dtls_state = fn;
    a->on_dtls_state_user = user;
    xrtc_plat_mutex_unlock(&a->mu);
}

void xrtc_ice_set_on_sctp_data(XrtcIceAgent *a, XrtcIceOnSctpDataFn fn,
                               void *user) {
    xrtc_plat_mutex_lock(&a->mu);
    a->on_sctp_data = fn;
    a->on_sctp_data_user = user;
    xrtc_plat_mutex_unlock(&a->mu);
}

bool xrtc_ice_send_application_data(XrtcIceAgent *a, const uint8_t *data,
                                    uint32_t len) {
    xrtc_plat_mutex_lock(&a->mu);
    XrtcDtlsSession *dtls = a->dtls;
    xrtc_plat_mutex_unlock(&a->mu);
    return dtls != NULL &&
           xrtc_dtls_put_application_data(dtls, data, (int32_t)len);
}

void xrtc_ice_set_on_data(XrtcIceAgent *a, XrtcIceOnDataFn fn, void *user) {
    xrtc_plat_mutex_lock(&a->mu);
    a->on_data = fn;
    a->on_data_user = user;
    xrtc_plat_mutex_unlock(&a->mu);
}

void xrtc_ice_set_on_state(XrtcIceAgent *a, XrtcIceOnStateFn fn, void *user) {
    xrtc_plat_mutex_lock(&a->mu);
    a->on_state = fn;
    a->on_state_user = user;
    xrtc_plat_mutex_unlock(&a->mu);
}

void xrtc_ice_set_on_local_candidate(XrtcIceAgent *a,
                                     XrtcIceOnCandidateFn fn, void *user) {
    xrtc_plat_mutex_lock(&a->mu);
    a->on_local_cand = fn;
    a->on_local_cand_user = user;
    xrtc_plat_mutex_unlock(&a->mu);
}

void xrtc_ice_set_remote_ice_credentials(XrtcIceAgent *a, const char *ufrag,
                                         const char *pwd) {
    xrtc_plat_mutex_lock(&a->mu);
    // 重协商期间同一 ICE 会话凭据反复下发；值未变化时跳过写入，避免触及
    // 已在进行中的 ICE 校验状态。
    const char *u = ufrag != NULL ? ufrag : "";
    const char *p = pwd != NULL ? pwd : "";
    if (strcmp(a->remote_ufrag, u) != 0)
        snprintf(a->remote_ufrag, sizeof(a->remote_ufrag), "%s", u);
    if (strcmp(a->remote_pwd, p) != 0)
        snprintf(a->remote_pwd, sizeof(a->remote_pwd), "%s", p);
    xrtc_plat_mutex_unlock(&a->mu);
}

void xrtc_ice_set_controlling(XrtcIceAgent *a, bool controlling) {
    xrtc_plat_mutex_lock(&a->mu);
    a->is_controlling = controlling;
    xrtc_plat_mutex_unlock(&a->mu);
}

bool xrtc_ice_is_controlling(XrtcIceAgent *a) {
    xrtc_plat_mutex_lock(&a->mu);
    const bool r = a->is_controlling;
    xrtc_plat_mutex_unlock(&a->mu);
    return r;
}

XrtcIceAgentState xrtc_ice_state(XrtcIceAgent *a) {
    xrtc_plat_mutex_lock(&a->mu);
    const XrtcIceAgentState s = a->state;
    xrtc_plat_mutex_unlock(&a->mu);
    return s;
}

XrtcEventLoop *xrtc_ice_loop(XrtcIceAgent *a) { return a->loop; }

// ---- DTLS / SRTP 边界 ----

static void try_start_dtls(XrtcIceAgent *a) {
    xrtc_plat_mutex_lock(&a->mu);
    if (a->dtls_started || a->dtls == NULL ||
        a->remote_fingerprint[0] == '\0') {
        xrtc_plat_mutex_unlock(&a->mu);
        return;
    }
    const XrtcIceAgentState st = a->state;
    if (st != XRTC_ICE_CONNECTED && st != XRTC_ICE_NOMINATING &&
        st != XRTC_ICE_READY) {
        xrtc_plat_mutex_unlock(&a->mu);
        return;
    }
    a->dtls_started = true; // 占位防重入
    xrtc_plat_mutex_unlock(&a->mu);

    XRTC_LOGI("ice: starting DTLS as %s",
              a->dtls_local_is_server ? "server(passive)" : "client(active)");
    if (!xrtc_dtls_start(a->dtls, a->dtls_local_is_server)) {
        xrtc_plat_mutex_lock(&a->mu);
        a->dtls_started = false;
        for (uint32_t i = 0; i < a->pending_dtls_count; ++i) {
            free(a->pending_dtls[i].bytes);
        }
        a->pending_dtls_count = 0;
        xrtc_plat_mutex_unlock(&a->mu);
        return;
    }

    // 取走缓存的早到 DTLS 包，锁外处理。
    XrtcPendingDtlsPacket pending[MAX_PENDING_DTLS_PACKETS];
    uint32_t pending_count;
    xrtc_plat_mutex_lock(&a->mu);
    a->dtls_ready = true;
    pending_count = a->pending_dtls_count;
    memcpy(pending, a->pending_dtls,
           pending_count * sizeof(pending[0]));
    a->pending_dtls_count = 0;
    xrtc_plat_mutex_unlock(&a->mu);

    for (uint32_t i = 0; i < pending_count; ++i) {
        int32_t n = (int32_t)pending[i].len;
        if (xrtc_dtls_process_packet(a->dtls, pending[i].bytes, &n) && n > 0) {
            xrtc_plat_mutex_lock(&a->mu);
            XrtcIceOnSctpDataFn cb = a->on_sctp_data;
            void *cb_user = a->on_sctp_data_user;
            xrtc_plat_mutex_unlock(&a->mu);
            if (cb != NULL)
                cb(pending[i].bytes, (uint32_t)n, cb_user);
        }
        free(pending[i].bytes);
    }
}

static void on_dtls_state_cb(XrtcDtlsTransportState state, void *user) {
    XrtcIceAgent *a = (XrtcIceAgent *)user;
    if (state == XRTC_DTLS_CONNECTED) {
        // SRTP 只初始化一次，避免重建会话清零 replay window。
        bool srtp_ready;
        xrtc_plat_mutex_lock(&a->mu);
        srtp_ready = a->srtp_ready;
        xrtc_plat_mutex_unlock(&a->mu);

        if (!srtp_ready) {
            // 校验远端证书指纹（与 SDP a=fingerprint 比对），导出 SRTP 密钥。
            char fingerprint[FINGERPRINT_BUF_LEN];
            bool we_are_server;
            xrtc_plat_mutex_lock(&a->mu);
            memcpy(fingerprint, a->remote_fingerprint, sizeof(fingerprint));
            we_are_server = a->dtls_local_is_server;
            xrtc_plat_mutex_unlock(&a->mu);

            if (fingerprint[0] != '\0' &&
                !xrtc_dtls_verify_remote_fingerprint(a->dtls, fingerprint)) {
                XRTC_LOGE("ice: remote DTLS fingerprint mismatch");
                state = XRTC_DTLS_FAILED;
            } else {
                XrtcDtlsKeyingMaterial km;
                if (!xrtc_dtls_populate_keying_material(a->dtls, &km)) {
                    XRTC_LOGE("ice: dtls key export failed");
                    state = XRTC_DTLS_FAILED;
                } else {
                    // 本端是 DTLS server → 用 server write key 发送、
                    // client write key 收。
                    const uint8_t *tx_key = we_are_server
                        ? km.server_write_key : km.client_write_key;
                    const uint8_t *rx_key = we_are_server
                        ? km.client_write_key : km.server_write_key;
                    xrtc_plat_mutex_lock(&a->mu);
                    const bool initialized = a->srtp_ready ||
                        xrtc_srtp_init(&a->srtp, rx_key, tx_key, km.srtp_profile);
                    a->srtp_ready = initialized;
                    xrtc_plat_mutex_unlock(&a->mu);
                    if (!initialized) {
                        XRTC_LOGE("ice: srtp init failed");
                        state = XRTC_DTLS_FAILED;
                    } else {
                        XRTC_LOGI("ice: DTLS connected, SRTP ready");
                    }
                }
            }
        }
    }
    xrtc_plat_mutex_lock(&a->mu);
    XrtcIceOnDtlsStateFn cb = a->on_dtls_state;
    void *cb_user = a->on_dtls_state_user;
    xrtc_plat_mutex_unlock(&a->mu);
    if (cb != NULL)
        cb(state, cb_user); // 锁外通知上层
}

// ---- Start / Close ----

typedef struct XrtcStartTaskCtx {
    XrtcIceAgent *agent;
} XrtcStartTaskCtx;

static void on_check_timer(void *user);
static void start_state_machine(void *user) {
    XrtcIceAgent *a = (XrtcIceAgent *)user;
    a->check_start_at_ms = now_ms();
    transition_to(a, XRTC_ICE_CHECK_CONNECTION);
    a->check_timer = xrtc_el_add_timer(a->loop,
                                       XRTC_ICE_CHECK_POLLING_INTERVAL_MS,
                                       XRTC_ICE_CHECK_POLLING_INTERVAL_MS,
                                       on_check_timer, a);
}

bool xrtc_ice_start(XrtcIceAgent *a) {
    if (a->loop == NULL)
        return false;

    xrtc_plat_mutex_lock(&a->mu);
    a->gathering_started = true;
    xrtc_plat_mutex_unlock(&a->mu);

    gather_host_candidates(a);
    gather_srflx_candidates(a);

    // 在 IO 线程上启动状态机定时器。
    return xrtc_el_post(a->loop, start_state_machine, a);
}

void xrtc_ice_close(XrtcIceAgent *a) {
    xrtc_plat_mutex_lock(&a->mu);
    const bool already_closed = (a->state == XRTC_ICE_CLOSED);
    xrtc_plat_mutex_unlock(&a->mu);
    if (already_closed)
        return;

    // 先失效 DNS 存活令牌：持令牌锁置位，保证正在使用 agent 的回调完整
    // 执行完毕后才能继续关闭，此后到达的异步解析结果直接丢弃。
    token_kill(a->alive);

    // DTLS 先关（close_notify 需经 nominated pair 发出），再停 socket/loop。
    if (a->dtls != NULL) {
        xrtc_dtls_shutdown(a->dtls);
    }

    if (a->loop != NULL) {
        // 在 I/O 线程上取消定时器并复位标志；不得持 mu_ 等待，正在运行的
        // UDP 回调也可能等待同一把锁，会造成关闭死锁。
        xrtc_el_run_wait(a->loop, close_reset_flags, a);
    }

    // 收集并关闭所有 transport（锁外逐个关闭）。
    XrtcUdpTransport *transports[MAX_LOCAL_SOCKETS];
    uint32_t transport_count;
    xrtc_plat_mutex_lock(&a->mu);
    transport_count = a->local_socket_count;
    for (uint32_t i = 0; i < transport_count; ++i) {
        transports[i] = a->local_sockets[i].transport;
    }
    a->local_socket_count = 0;
    a->local_candidate_count = 0;
    xrtc_plat_mutex_unlock(&a->mu);

    for (uint32_t i = 0; i < transport_count; ++i) {
        xrtc_udp_destroy(transports[i]);
    }

    if (a->loop != NULL) {
        xrtc_el_destroy(a->loop);
        a->loop = NULL;
    }
    transition_to(a, XRTC_ICE_CLOSED);
}

static void close_reset_flags(void *user) {
    XrtcIceAgent *a = (XrtcIceAgent *)user;
    if (a->check_timer != 0) {
        xrtc_el_cancel_timer(a->loop, a->check_timer);
        a->check_timer = 0;
    }
    if (a->keep_alive_timer != 0) {
        xrtc_el_cancel_timer(a->loop, a->keep_alive_timer);
        a->keep_alive_timer = 0;
    }
    a->keep_alive_started = false;
    a->application_data_confirmed = false;
}

// ---- 状态机 ----

static void transition_to(XrtcIceAgent *a, XrtcIceAgentState new_state) {
    xrtc_plat_mutex_lock(&a->mu);
    const XrtcIceAgentState from = a->state;
    xrtc_plat_mutex_unlock(&a->mu);
    if (from == new_state)
        return;
    if (!xrtc_ice_state_can_transition(from, new_state)) {
        XRTC_LOGW("ice: illegal transition %s -> %s",
                  xrtc_ice_state_name(from), xrtc_ice_state_name(new_state));
        return;
    }

    xrtc_plat_mutex_lock(&a->mu);
    a->state = new_state;
    xrtc_plat_mutex_unlock(&a->mu);
    XRTC_LOGI("ice: state %s -> %s",
              xrtc_ice_state_name(from), xrtc_ice_state_name(new_state));

    if (new_state == XRTC_ICE_DISCONNECTED) {
        a->disconnected_at_ms = now_ms();
    } else if (new_state == XRTC_ICE_FAILED) {
        // 终态：停止发送 STUN 心跳，避免对已死亡连接继续发包。
        if (a->keep_alive_timer != 0 && a->loop != NULL) {
            xrtc_el_cancel_timer(a->loop, a->keep_alive_timer);
            a->keep_alive_timer = 0;
        }
        a->keep_alive_started = false;
    }

    XrtcIceOnStateFn cb;
    void *cb_user;
    xrtc_plat_mutex_lock(&a->mu);
    if (new_state == XRTC_ICE_CONNECTED) {
        if (a->is_controlling) {
            nominate_best_pair(a);
        } else if (a->nominated_pair == NULL) {
            a->nominated_pair = select_highest_priority_succeeded(a);
        }
        start_keep_alive(a);
    }
    cb = a->on_state;
    cb_user = a->on_state_user;
    xrtc_plat_mutex_unlock(&a->mu);
    if (cb != NULL)
        cb(new_state, cb_user);
    // ICE 连通后启动 DTLS（远端指纹未就绪时等 SetRemoteDtlsParameters 补触发）。
    if (new_state == XRTC_ICE_CONNECTED ||
        new_state == XRTC_ICE_NOMINATING ||
        new_state == XRTC_ICE_READY) {
        try_start_dtls(a);
    }
}

static void step_state_machine(XrtcIceAgent *a) {
    const uint64_t now = now_ms();
    xrtc_plat_mutex_lock(&a->mu);
    const XrtcIceAgentState cur = a->state;
    xrtc_plat_mutex_unlock(&a->mu);

    switch (cur) {
        case XRTC_ICE_CHECK_CONNECTION: {
            xrtc_plat_mutex_lock(&a->mu);
            for (uint32_t i = 0; i < a->pair_count; ++i) {
                XrtcIceCandidatePair *p = a->pairs[i];
                // srflx 探测成功只代表 STUN 服务器可达，不代表对端连通，
                // 不能据此进入 Connected（否则 NominateBestPair 选不到
                // 真实 pair，静默返回后无人再发起提名，直至提名超时）。
                if (!p->srflx_probe &&
                    p->state == XRTC_ICE_PAIR_SUCCEEDED) {
                    xrtc_plat_mutex_unlock(&a->mu);
                    transition_to(a, XRTC_ICE_CONNECTED);
                    return;
                }
            }
            const bool timeout =
                now - a->check_start_at_ms > XRTC_ICE_CONNECTIVITY_TIMEOUT_MS;
            xrtc_plat_mutex_unlock(&a->mu);
            if (timeout) {
                XRTC_LOGE("ice: connectivity check timeout");
                transition_to(a, XRTC_ICE_FAILED);
            }
            break;
        }
        case XRTC_ICE_CONNECTED:
            transition_to(a, XRTC_ICE_NOMINATING);
            break;
        case XRTC_ICE_NOMINATING: {
            xrtc_plat_mutex_lock(&a->mu);
            if (a->nominated_pair != NULL &&
                a->nominated_pair->nominated &&
                a->nominated_pair->state == XRTC_ICE_PAIR_SUCCEEDED &&
                a->nominated_pair->last_succeeded_at_ms >=
                    a->check_start_at_ms) {
                xrtc_plat_mutex_unlock(&a->mu);
                transition_to(a, XRTC_ICE_READY);
                start_keep_alive(a);
            } else if (now - a->check_start_at_ms >
                       XRTC_ICE_NOMINATION_TIMEOUT_MS) {
                xrtc_plat_mutex_unlock(&a->mu);
                XRTC_LOGE("ice: nomination timeout");
                transition_to(a, XRTC_ICE_FAILED);
            } else if (a->is_controlling) {
                // 提名自愈：进入 Nominating 时可能尚无真实 succeeded pair
                // （NominateBestPair 静默返回），或 USE-CANDIDATE 请求/响应
                // 丢包——两者都无重传路径，只能等超时。这里周期补齐。
                if (a->nominated_pair != NULL &&
                    a->nominated_pair->state == XRTC_ICE_PAIR_FAILED) {
                    a->nominated_pair = NULL;
                }
                if (a->nominated_pair == NULL) {
                    nominate_best_pair(a);
                } else if (!a->nominated_pair->nominated &&
                           a->nominated_pair->state ==
                               XRTC_ICE_PAIR_SUCCEEDED &&
                           now - a->nominated_pair->last_request_at_ms >=
                               XRTC_ICE_NOMINATION_RETRANSMIT_MS) {
                    send_binding_request(a, a->nominated_pair,
                                         /*with_use_candidate=*/true);
                }
                xrtc_plat_mutex_unlock(&a->mu);
            } else {
                xrtc_plat_mutex_unlock(&a->mu);
            }
            break;
        }
        case XRTC_ICE_READY: {
            // 连通后静默 15s（无任何入站包）降级为 DISCONNECTED：仍继续发送
            // STUN 心跳，对端恢复后可自愈。
            if (a->last_data_at_ms != 0 &&
                now - a->last_data_at_ms > XRTC_ICE_DISCONNECT_GRACE_MS) {
                transition_to(a, XRTC_ICE_DISCONNECTED);
            }
            break;
        }
        case XRTC_ICE_DISCONNECTED: {
            // 收到任何入站包（心跳 / DTLS / 媒体）即自愈回 READY。
            if (a->last_data_at_ms > a->disconnected_at_ms) {
                transition_to(a, XRTC_ICE_READY);
            } else if (now - a->disconnected_at_ms >
                       XRTC_ICE_DISCONNECT_FAIL_GRACE_MS) {
                // 再静默 15s（合计 30s）仍无数据，判定彻底死亡，进入终态
                // FAILED；上层监听 FAILED 后重建整个 PeerConnection。
                XRTC_LOGE("ice: disconnected timeout, transition to failed");
                transition_to(a, XRTC_ICE_FAILED);
            }
            break;
        }
        default:
            break;
    }
}

// ---- 候选 / 候选对 ------------------------------------------------------

static void udp_packet_cb(const uint8_t *data, uint32_t len,
                          const XrtcSocketAddress *from, void *user) {
    XrtcLocalHostSocket *ls = (XrtcLocalHostSocket *)user;
    handle_packet(ls->agent, ls->transport, data, len, from);
}

static void gather_host_candidates(XrtcIceAgent *a) {
    XrtcSocketAddress addrs[MAX_LOCAL_SOCKETS];
    uint32_t v4_count = MAX_LOCAL_SOCKETS;
    if (!xrtc_plat_enum_addrs(false, addrs, &v4_count)) {
        v4_count = 0;
    }
    uint32_t v6_base = v4_count;
    uint32_t v6_count = MAX_LOCAL_SOCKETS - v4_count;
    if (!xrtc_plat_enum_addrs(true, addrs + v6_base, &v6_count)) {
        v6_count = 0;
    }
    const uint32_t addr_count = v4_count + v6_count;
    if (addr_count == 0) {
        XRTC_LOGW("ice: no local IPv4/IPv6 addresses found");
        return;
    }

    xrtc_plat_mutex_lock(&a->mu);
    XrtcIceOnCandidateFn cb = a->on_local_cand;
    void *cb_user = a->on_local_cand_user;
    xrtc_plat_mutex_unlock(&a->mu);

    // v4/v6 各自维护共享端口：跨协议族的 socket 无法共用同一端口绑定。
    uint16_t shared_port_v4 = 0;
    uint16_t shared_port_v6 = 0;
    for (uint32_t i = 0; i < addr_count; ++i) {
        const bool ipv6 = xrtc_addr_is_ipv6(&addrs[i]);
        uint16_t *shared_port = ipv6 ? &shared_port_v6 : &shared_port_v4;

        xrtc_plat_mutex_lock(&a->mu);
        if (a->local_socket_count >= MAX_LOCAL_SOCKETS) {
            xrtc_plat_mutex_unlock(&a->mu);
            XRTC_LOGW("ice: local socket capacity reached");
            break;
        }
        XrtcLocalHostSocket *host =
            &a->local_sockets[a->local_socket_count];
        xrtc_plat_mutex_unlock(&a->mu);

        XrtcSocketAddress bind_addr = addrs[i];
        XrtcSocketAddress shared = bind_addr;
        {
            shared = addrs[i];
        }
        host->transport = xrtc_udp_create();
        if (host->transport == NULL) {
            continue;
        }
        // 写入共享端口（0 表示由系统分配）。
        {
            uint16_t port_be = to_be16(*shared_port);
            if (ipv6) {
                ((struct sockaddr_in6 *)&shared.ss)->sin6_port = port_be;
            } else {
                ((struct sockaddr_in *)&shared.ss)->sin_port = port_be;
            }
        }
        const bool reuse = (*shared_port != 0);
        if (!xrtc_udp_bind(host->transport, a->loop, &shared, reuse)) {
            XRTC_LOGW("ice: bind host socket failed");
            xrtc_udp_destroy(host->transport);
            host->transport = NULL;
            continue;
        }
        XrtcSocketAddress local_addr;
        if (!xrtc_udp_local_addr(host->transport, &local_addr)) {
            xrtc_udp_destroy(host->transport);
            host->transport = NULL;
            continue;
        }
        if (*shared_port == 0) {
            *shared_port = xrtc_addr_port(&local_addr);
        }

        memset(&host->candidate, 0, sizeof(host->candidate));
        host->candidate.type = XRTC_ICE_CANDIDATE_HOST;
        host->candidate.address = local_addr;
        host->candidate.component = 1;
        host->candidate.generation = a->generation;
        host->candidate.priority = xrtc_ice_compute_priority(
            XRTC_ICE_CANDIDATE_HOST, XRTC_ICE_LOCAL_PREFERENCE,
            host->candidate.component);
        xrtc_ice_compute_foundation(host->candidate.foundation,
                                    sizeof(host->candidate.foundation),
                                    XRTC_ICE_CANDIDATE_HOST, &local_addr);
        host->agent = a;
        xrtc_udp_set_on_packet(host->transport, udp_packet_cb, host);

        const XrtcIceCandidateInfo cand = host->candidate;
        xrtc_plat_mutex_lock(&a->mu);
        ++a->local_socket_count;
        if (a->local_candidate_count < MAX_LOCAL_CANDIDATES) {
            a->local_candidates[a->local_candidate_count++] = cand;
        }
        xrtc_plat_mutex_unlock(&a->mu);

        char addr_str[64];
        xrtc_addr_to_string(&local_addr, addr_str, sizeof(addr_str));
        XRTC_LOGI("ice: host candidate %s on dedicated socket", addr_str);
        if (cb != NULL)
            cb(&cand, cb_user);
    }
    (void)v6_base;
}

static void gather_srflx_candidates(XrtcIceAgent *a) {
    XrtcIceCandidateInfo locals[MAX_LOCAL_CANDIDATES];
    uint32_t local_count;
    XrtcSocketAddress servers[MAX_STUN_SERVERS];
    uint32_t server_count;
    XrtcIceOnCandidateFn cb;
    void *cb_user;

    xrtc_plat_mutex_lock(&a->mu);
    local_count = a->local_candidate_count;
    memcpy(locals, a->local_candidates,
           local_count * sizeof(locals[0]));
    server_count = a->stun_server_count;
    memcpy(servers, a->stun_servers,
           server_count * sizeof(servers[0]));
    cb = a->on_local_cand;
    cb_user = a->on_local_cand_user;
    xrtc_plat_mutex_unlock(&a->mu);

    if (server_count == 0)
        return;

    for (uint32_t i = 0; i < local_count; ++i) {
        XrtcUdpTransport *local_transport =
            find_transport_for_local(a, &locals[i].address);
        if (local_transport == NULL)
            continue;

        for (uint32_t s = 0; s < server_count; ++s) {
            XrtcStunMessage msg;
            xrtc_stun_init(&msg, XRTC_STUN_BINDING_REQUEST, NULL);
            uint8_t wire[WORK_BUF_LEN];
            const uint32_t wire_len =
                serialize_stun(&msg, NULL, 0, false, wire, sizeof(wire));
            if (wire_len == 0)
                continue;

            XrtcIceCandidatePair *probe = pair_alloc(a);
            if (probe == NULL) {
                XRTC_LOGW("ice: pair pool exhausted");
                return;
            }
            memset(probe, 0, sizeof(*probe));
            probe->local = locals[i];
            probe->local_transport = local_transport;
            probe->generation = locals[i].generation;
            probe->remote.type = XRTC_ICE_CANDIDATE_SRFLX;
            probe->remote.address = servers[s];
            probe->remote.priority = xrtc_ice_compute_priority(
                XRTC_ICE_CANDIDATE_SRFLX, XRTC_ICE_LOCAL_PREFERENCE, 1);
            probe->remote.component = 1;
            probe->priority = xrtc_ice_compute_pair_priority(
                locals[i].priority, probe->remote.priority);
            probe->state = XRTC_ICE_PAIR_IN_PROGRESS;
            memcpy(probe->last_tid, msg.tid, sizeof(msg.tid));
            probe->tid_valid = true;
            probe->srflx_probe = true;
            probe->last_request_at_ms = now_ms();

            xrtc_plat_mutex_lock(&a->mu);
            a->pairs[a->pair_count++] = probe;
            xrtc_plat_mutex_unlock(&a->mu);

            xrtc_udp_send_to(local_transport, wire, wire_len, &servers[s]);
        }
        (void)cb;
        (void)cb_user;
    }
}

// 从对象池分配候选对；池满返回 NULL。
static XrtcIceCandidatePair *pair_alloc(XrtcIceAgent *a) {
    for (uint32_t i = 0; i < MAX_PAIRS; ++i) {
        if (!a->pair_slot_used[i]) {
            a->pair_slot_used[i] = true;
            return &a->pair_pool[i];
        }
    }
    return NULL;
}

static XrtcUdpTransport *find_transport_for_local(
        XrtcIceAgent *a, const XrtcSocketAddress *local_addr) {
    xrtc_plat_mutex_lock(&a->mu);
    for (uint32_t i = 0; i < a->local_socket_count; ++i) {
        XrtcLocalHostSocket *ls = &a->local_sockets[i];
        if (ls->transport == NULL)
            continue;
        XrtcSocketAddress bound;
        if (!xrtc_udp_local_addr(ls->transport, &bound))
            continue;
        if (xrtc_addr_equal(&bound, local_addr) ||
            xrtc_addr_equal(&ls->candidate.address, local_addr)) {
            xrtc_plat_mutex_unlock(&a->mu);
            return ls->transport;
        }
    }
    xrtc_plat_mutex_unlock(&a->mu);
    return NULL;
}

static void attach_local_transport(XrtcIceAgent *a,
                                   XrtcIceCandidatePair *pair) {
    if (pair == NULL)
        return;
    pair->local_transport =
        find_transport_for_local(a, &pair->local.address);
}

static void ensure_pair(XrtcIceAgent *a, const XrtcIceCandidateInfo *remote) {
    // 调用方须持 mu_。
    if (a->local_candidate_count == 0) {
        for (uint32_t i = 0; i < a->local_socket_count; ++i) {
            if (a->local_candidate_count >= MAX_LOCAL_CANDIDATES)
                break;
            a->local_candidates[a->local_candidate_count++] =
                a->local_sockets[i].candidate;
        }
    }
    const uint32_t current_gen = a->generation;
    for (uint32_t i = 0; i < a->local_candidate_count; ++i) {
        const XrtcIceCandidateInfo *l = &a->local_candidates[i];
        bool exists = false;
        for (uint32_t j = 0; j < a->pair_count; ++j) {
            const XrtcIceCandidatePair *existing = a->pairs[j];
            if (existing->generation == current_gen &&
                xrtc_addr_equal(&existing->local.address, &l->address) &&
                xrtc_addr_equal(&existing->remote.address, &remote->address)) {
                exists = true;
                break;
            }
        }
        if (exists)
            continue;
        if (a->pair_count >= MAX_PAIRS) {
            XRTC_LOGW("ice: pair capacity reached");
            return;
        }
        XrtcIceCandidatePair *p = pair_alloc(a);
        if (p == NULL)
            return;
        memset(p, 0, sizeof(*p));
        p->local = *l;
        p->remote = *remote;
        p->generation = current_gen;
        p->priority = xrtc_ice_compute_pair_priority(l->priority,
                                                     remote->priority);
        p->state = XRTC_ICE_PAIR_WAITING;
        attach_local_transport(a, p);
        a->pairs[a->pair_count++] = p;
    }
    // 按优先级降序排序（稳定指针数组，对象地址不变）。
    for (uint32_t i = 1; i < a->pair_count; ++i) {
        XrtcIceCandidatePair *key = a->pairs[i];
        int j = (int)i - 1;
        while (j >= 0 && a->pairs[j]->priority < key->priority) {
            a->pairs[j + 1] = a->pairs[j];
            --j;
        }
        a->pairs[j + 1] = key;
    }
}

static XrtcIceCandidatePair *find_pair_by_transport_and_remote(
        XrtcIceAgent *a, XrtcUdpTransport *local_transport,
        const XrtcSocketAddress *remote) {
    if (local_transport == NULL)
        return NULL;
    for (uint32_t i = 0; i < a->pair_count; ++i) {
        XrtcIceCandidatePair *p = a->pairs[i];
        if (p->srflx_probe)
            continue;
        if (p->local_transport != local_transport)
            continue;
        if (!xrtc_addr_equal(&p->remote.address, remote))
            continue;
        return p;
    }
    return NULL;
}

static XrtcIceCandidatePair *find_pair_by_remote(
        XrtcIceAgent *a, const XrtcSocketAddress *remote) {
    XrtcIceCandidatePair *fallback = NULL;
    XrtcIceCandidatePair *succeeded = NULL;
    for (uint32_t i = 0; i < a->pair_count; ++i) {
        XrtcIceCandidatePair *p = a->pairs[i];
        if (p->srflx_probe)
            continue;
        if (!xrtc_addr_equal(&p->remote.address, remote))
            continue;
        if (p->nominated)
            return p;
        if (succeeded == NULL && p->state == XRTC_ICE_PAIR_SUCCEEDED)
            succeeded = p;
        if (fallback == NULL)
            fallback = p;
    }
    return succeeded != NULL ? succeeded : fallback;
}

static XrtcIceCandidatePair *find_pair_by_transaction_id(
        XrtcIceAgent *a, const uint8_t *tid) {
    for (uint32_t i = 0; i < a->pair_count; ++i) {
        XrtcIceCandidatePair *p = a->pairs[i];
        if (p->tid_valid && memcmp(p->last_tid, tid, 12) == 0)
            return p;
    }
    return NULL;
}

static XrtcIceCandidatePair *select_highest_priority_succeeded(
        XrtcIceAgent *a) {
    XrtcIceCandidatePair *best = NULL;
    for (uint32_t i = 0; i < a->pair_count; ++i) {
        XrtcIceCandidatePair *p = a->pairs[i];
        if (p->srflx_probe)
            continue;
        if (p->state != XRTC_ICE_PAIR_SUCCEEDED)
            continue;
        if (best == NULL || p->priority > best->priority)
            best = p;
    }
    return best;
}

static void nominate_best_pair(XrtcIceAgent *a) {
    // 调用方须持 mu_。
    XrtcIceCandidatePair *best;
    if (a->application_data_confirmed && a->nominated_pair != NULL &&
        !a->nominated_pair->srflx_probe &&
        a->nominated_pair->state == XRTC_ICE_PAIR_SUCCEEDED) {
        best = a->nominated_pair;
    } else {
        best = select_highest_priority_succeeded(a);
    }
    if (best == NULL || best->local_transport == NULL)
        return;
    a->nominated_pair = best;
    for (uint32_t i = 0; i < a->pair_count; ++i) {
        XrtcIceCandidatePair *p = a->pairs[i];
        if (p != best && p->state != XRTC_ICE_PAIR_FAILED) {
            p->nominated = false;
            p->state = XRTC_ICE_PAIR_FROZEN;
        }
    }
    XRTC_LOGI("ice: nominated pair priority=%llu%s",
              (unsigned long long)best->priority,
              a->application_data_confirmed ? " (application-data)" : "");
    send_binding_request(a, best, /*with_use_candidate=*/true);
}

static void on_remote_data_on_sending_pair(XrtcIceAgent *a,
                                           XrtcUdpTransport *recv_transport,
                                           const XrtcSocketAddress *from) {
    // 调用方须持 mu_。
    if (recv_transport == NULL)
        return;

    XrtcIceCandidatePair *p =
        find_pair_by_transport_and_remote(a, recv_transport, from);
    // DTLS/SRTP 不是 ICE connectivity check，不能据此创建、切换或宣布
    // candidate pair 成功。否则一次偶然到达的 DTLS 包会掩盖 STUN/consent
    // 失败，表现为浏览器短暂 connected 后固定超时断开。
    if (p == NULL || p->srflx_probe ||
        p->state != XRTC_ICE_PAIR_SUCCEEDED) {
        return;
    }

    const bool same_pair =
        a->nominated_pair != NULL &&
        a->nominated_pair->local_transport == recv_transport &&
        xrtc_addr_equal(&a->nominated_pair->remote.address, from);
    if (!same_pair)
        return;

    p->last_succeeded_at_ms = now_ms();
    a->application_data_confirmed = true;
    start_keep_alive(a);
}

static void on_keep_alive_timer(void *user);
static void start_keep_alive(XrtcIceAgent *a) {
    // 调用方须持 mu_。
    if (a->keep_alive_started || a->nominated_pair == NULL)
        return;
    if (a->loop == NULL)
        return;
    a->keep_alive_started = true;
    a->keep_alive_timer =
        xrtc_el_add_timer(a->loop, XRTC_ICE_KEEPALIVE_INTERVAL_MS,
                          XRTC_ICE_KEEPALIVE_INTERVAL_MS,
                          on_keep_alive_timer, a);
}

// ---- 入站包 -------------------------------------------------------------

static void handle_packet(XrtcIceAgent *a, XrtcUdpTransport *recv_transport,
                          const uint8_t *data, uint32_t len,
                          const XrtcSocketAddress *from) {
    if (recv_transport == NULL || data == NULL || len == 0)
        return;
    a->last_data_at_ms = now_ms();

    if (is_stun_packet(data, len)) {
        handle_stun_packet(a, recv_transport, data, len, from);
        return;
    }

    // RFC 5764 边界分流：DTLS 内部消化（握手 + SCTP 应用数据）；
    // RTP/RTCP 在边界解密后，明文经 on_data 上抛。
    const uint8_t b0 = data[0];
    if (xrtc_is_dtls_packet(b0)) {
        handle_dtls_packet(a, recv_transport, data, len, from);
        return;
    }
    if (is_rtp_or_rtcp(b0)) {
        handle_media_packet(a, recv_transport, data, len, from);
        return;
    }
}

static void handle_dtls_packet(XrtcIceAgent *a,
                               XrtcUdpTransport *recv_transport,
                               const uint8_t *data, uint32_t len,
                               const XrtcSocketAddress *from) {
    xrtc_plat_mutex_lock(&a->mu);
    on_remote_data_on_sending_pair(a, recv_transport, from);
    if (!a->dtls_ready) {
        // DTLS 尚未启动（远端指纹未到/ICE 未连通）：缓存乱序早到的包。
        if (a->pending_dtls_count < MAX_PENDING_DTLS_PACKETS &&
            len <= WORK_BUF_LEN) {
            uint8_t *copy = (uint8_t *)malloc(len);
            if (copy != NULL) {
                memcpy(copy, data, len);
                a->pending_dtls[a->pending_dtls_count].bytes = copy;
                a->pending_dtls[a->pending_dtls_count].len = len;
                ++a->pending_dtls_count;
            }
        }
        xrtc_plat_mutex_unlock(&a->mu);
        return;
    }
    xrtc_plat_mutex_unlock(&a->mu);

    // 锁外处理（mbedTLS 调用本身有内部串行化）。
    uint8_t buf[WORK_BUF_LEN];
    if (len > sizeof(buf))
        return;
    memcpy(buf, data, len);
    int32_t n = (int32_t)len;
    if (a->dtls != NULL &&
        xrtc_dtls_process_packet(a->dtls, buf, &n) && n > 0) {
        xrtc_plat_mutex_lock(&a->mu);
        XrtcIceOnSctpDataFn cb = a->on_sctp_data;
        void *cb_user = a->on_sctp_data_user;
        xrtc_plat_mutex_unlock(&a->mu);
        if (cb != NULL)
            cb(buf, (uint32_t)n, cb_user);
    }
}

static void handle_media_packet(XrtcIceAgent *a,
                                XrtcUdpTransport *recv_transport,
                                const uint8_t *data, uint32_t len,
                                const XrtcSocketAddress *from) {
    xrtc_plat_mutex_lock(&a->mu);
    on_remote_data_on_sending_pair(a, recv_transport, from);
    XrtcSrtpSession *srtp = a->srtp_ready ? &a->srtp : NULL;
    XrtcIceOnDataFn cb = a->on_data;
    void *cb_user = a->on_data_user;
    xrtc_plat_mutex_unlock(&a->mu);

    if (srtp == NULL || cb == NULL) {
        // DTLS 连通前的明文媒体 / SRTP 未就绪窗口：丢弃并限频告警。
        static uint32_t drop_logs = 0;
        if (drop_logs < 4) {
            ++drop_logs;
            XRTC_LOGW("ice: drop media packet before SRTP ready (%u bytes)",
                      len);
        }
        return;
    }
    // 边界解密：每个包只能交给 libsrtp 解密一次（其内部维护 replay
    // window），因此先按第二字节 PT 区分 SRTCP/SRTP，再解密一次。
    uint8_t plain[WORK_BUF_LEN];
    if (len > sizeof(plain))
        return;
    memcpy(plain, data, len);
    int32_t out_len = (int32_t)len;
    const bool ok = (len >= 2 && is_rtcp_payload_type(data[1]))
        ? xrtc_srtp_decrypt_rtcp(srtp, plain, &out_len)
        : xrtc_srtp_decrypt_rtp(srtp, plain, &out_len);
    if (!ok || out_len <= 0)
        return;
    cb(plain, (uint32_t)out_len, from, cb_user);
}

static bool is_stun_packet(const uint8_t *data, uint32_t len) {
    if (data == NULL || len < 8)
        return false;
    const uint32_t magic = xrtc_read_u32be(data + 4);
    return magic == XRTC_STUN_MAGIC_COOKIE;
}

static void handle_stun_packet(XrtcIceAgent *a,
                               XrtcUdpTransport *recv_transport,
                               const uint8_t *data, uint32_t len,
                               const XrtcSocketAddress *from) {
    if (len < 2)
        return;
    const uint16_t msg_type = xrtc_read_u16be(data);
    switch (msg_type) {
        case XRTC_STUN_BINDING_REQUEST:
            on_stun_binding_request(a, recv_transport, data, len, from);
            break;
        case XRTC_STUN_BINDING_RESPONSE_SUCCESS:
            on_stun_binding_success(a, recv_transport, data, len, from);
            break;
        case XRTC_STUN_BINDING_RESPONSE_ERROR:
            on_stun_binding_error(a, recv_transport, data, len, from);
            break;
        default:
            break;
    }
}

// ---- STUN 请求/响应处理 ---------------------------------------------------

// 反序列化 STUN 请求并校验 MESSAGE-INTEGRITY；本地 pwd 失败时回退远端 pwd
// （兼容对端以自身凭据构造请求的场景）。
static bool deserialize_stun_request(XrtcIceAgent *a, const uint8_t *data,
                                     uint32_t len, XrtcStunMessage *out) {
    if (a->local_pwd[0] == '\0') {
        if (xrtc_stun_deserialize(out, data, len, NULL, 0))
            return true;
    } else if (xrtc_stun_deserialize(out, data, len,
                                     (const uint8_t *)a->local_pwd,
                                     (uint32_t)strlen(a->local_pwd))) {
        return true;
    }
    if (a->remote_pwd[0] != '\0') {
        return xrtc_stun_deserialize(out, data, len,
                                     (const uint8_t *)a->remote_pwd,
                                     (uint32_t)strlen(a->remote_pwd));
    }
    return false;
}

// 反序列化 STUN 响应并用远端 pwd 校验 MESSAGE-INTEGRITY。
static bool deserialize_stun_response(XrtcIceAgent *a, const uint8_t *data,
                                      uint32_t len, XrtcStunMessage *out) {
    if (a->remote_pwd[0] == '\0') {
        return xrtc_stun_deserialize(out, data, len, NULL, 0);
    }
    return xrtc_stun_deserialize(out, data, len,
                                 (const uint8_t *)a->remote_pwd,
                                 (uint32_t)strlen(a->remote_pwd));
}

// RFC 8445 §7.3.1.1 角色冲突裁决后切换角色；调用方须持 mu_。
// 切为 controlling 且已连通时立即发起提名。
static void switch_role(XrtcIceAgent *a, bool controlling) {
    if (a->is_controlling == controlling)
        return;
    a->is_controlling = controlling;
    XRTC_LOGW("ice: role conflict resolved; switch to %s (tie-breaker %llu)",
              controlling ? "controlling" : "controlled",
              (unsigned long long)a->tie_breaker);
    // 切为 controlling 且已连通：按新角色发起提名（controlled 侧等待
    // USE-CANDIDATE，无需动作）。
    if (controlling && a->nominated_pair == NULL &&
        (a->state == XRTC_ICE_CONNECTED || a->state == XRTC_ICE_NOMINATING)) {
        nominate_best_pair(a);
    }
}

// RFC 8445 §7.3.1.1 角色冲突裁决；发生冲突时回 487 并返回 true。
static bool handle_role_conflict(XrtcIceAgent *a, const XrtcStunMessage *msg,
                                 XrtcUdpTransport *recv_transport,
                                 const XrtcSocketAddress *from) {
    uint64_t peer_tie_breaker = 0;
    bool peer_controlling = false;
    bool peer_controlled = false;
    const XrtcStunAttribute *attr;
    attr = xrtc_stun_get_attribute(msg, XRTC_STUN_ATTR_ICE_CONTROLLING);
    if (attr != NULL && attr->kind == XRTC_STUN_ATTR_KIND_ICE_CONTROL) {
        peer_controlling = true;
        peer_tie_breaker = attr->u.tie_breaker;
    }
    attr = xrtc_stun_get_attribute(msg, XRTC_STUN_ATTR_ICE_CONTROLLED);
    if (attr != NULL && attr->kind == XRTC_STUN_ATTR_KIND_ICE_CONTROL) {
        peer_controlled = true;
        peer_tie_breaker = attr->u.tie_breaker;
    }

    bool send_role_conflict = false;
    bool current_controlling = true;
    xrtc_plat_mutex_lock(&a->mu);
    if (a->is_controlling && peer_controlling) {
        if (a->tie_breaker >= peer_tie_breaker) {
            send_role_conflict = true; // 保留 controlling，回 487
        } else {
            switch_role(a, /*controlling=*/false);
        }
    } else if (!a->is_controlling && peer_controlled) {
        if (a->tie_breaker >= peer_tie_breaker) {
            switch_role(a, /*controlling=*/true);
        } else {
            send_role_conflict = true; // 保留 controlled，回 487
        }
    }
    current_controlling = a->is_controlling;
    xrtc_plat_mutex_unlock(&a->mu);
    if (!send_role_conflict)
        return false;

    XrtcStunMessage err;
    xrtc_stun_init(&err, XRTC_STUN_BINDING_RESPONSE_ERROR, msg->tid);
    static const char kReason[] = "Role Conflict";
    xrtc_stun_add_error_code(&err, STUN_ERROR_ROLE_CONFLICT, kReason,
                             (uint16_t)(sizeof(kReason) - 1));
    // 响应 MI 必须用本地 pwd，对端才能校验通过。
    const bool has_pwd = (a->local_pwd[0] != '\0');
    uint8_t wire[WORK_BUF_LEN];
    const uint32_t wire_len = serialize_stun(
        &err, has_pwd ? (const uint8_t *)a->local_pwd : NULL,
        has_pwd ? (uint32_t)strlen(a->local_pwd) : 0,
        has_pwd, wire, sizeof(wire));
    if (wire_len > 0) {
        xrtc_udp_send_to(recv_transport, wire, wire_len, from);
    }
    XRTC_LOGW("ice: 487 role conflict (keep %s, tie-breaker %llu)",
              current_controlling ? "controlling" : "controlled",
              (unsigned long long)a->tie_breaker);
    return true;
}

// 请求来自当前本地 socket 且 pair 不存在时，学习 prflx 候选并建 pair。
static void learn_peer_reflexive_candidate(XrtcIceAgent *a,
                                           XrtcUdpTransport *recv_transport,
                                           const XrtcSocketAddress *from,
                                           uint32_t remote_priority) {
    xrtc_plat_mutex_lock(&a->mu);
    XrtcSocketAddress bound;
    const bool transport_is_current =
        xrtc_udp_local_addr(recv_transport, &bound) &&
        find_transport_for_local(a, &bound) != NULL;
    if (transport_is_current &&
        find_pair_by_transport_and_remote(a, recv_transport, from) == NULL) {
        if (a->remote_candidate_count < MAX_REMOTE_CANDIDATES) {
            XrtcIceCandidateInfo prflx;
            memset(&prflx, 0, sizeof(prflx));
            prflx.type = XRTC_ICE_CANDIDATE_PRFLX;
            prflx.address = *from;
            prflx.component = 1;
            prflx.generation = a->generation;
            prflx.priority = remote_priority;
            xrtc_ice_compute_foundation(prflx.foundation,
                                        sizeof(prflx.foundation),
                                        XRTC_ICE_CANDIDATE_PRFLX, from);
            a->remote_candidates[a->remote_candidate_count++] = prflx;
            ensure_pair(a, &prflx);
        }
    }
    xrtc_plat_mutex_unlock(&a->mu);
}

// controlled 方接受 USE-CANDIDATE：标记 pair 成功并提名。
static void handle_use_candidate_nomination(XrtcIceAgent *a,
                                            XrtcUdpTransport *recv_transport,
                                            const XrtcSocketAddress *from,
                                            bool has_use_candidate) {
    // USE-CANDIDATE 仅 controlled 方才接受；角色冲突裁决后重读角色。
    xrtc_plat_mutex_lock(&a->mu);
    if (!a->is_controlling && has_use_candidate) {
        XrtcIceCandidatePair *p =
            find_pair_by_transport_and_remote(a, recv_transport, from);
        if (p != NULL) {
            p->state = XRTC_ICE_PAIR_SUCCEEDED;
            p->nominated = true;
            p->last_succeeded_at_ms = now_ms();
            a->nominated_pair = p;
        }
    }
    xrtc_plat_mutex_unlock(&a->mu);
}

// 构造并发送 Binding Success（XOR-MAPPED-ADDRESS + MI）；发送成功后把对应
// pair 加入 triggered check 队列。
static void send_stun_binding_success(XrtcIceAgent *a,
                                      XrtcUdpTransport *recv_transport,
                                      const XrtcStunMessage *req,
                                      const XrtcSocketAddress *from) {
    XrtcStunMessage resp;
    xrtc_stun_init(&resp, XRTC_STUN_BINDING_RESPONSE_SUCCESS, req->tid);
    XrtcStunIpAddress xor_addr;
    sockaddr_to_stun(from, &xor_addr);
    xrtc_stun_add_address(&resp, XRTC_STUN_ATTR_XOR_MAPPED_ADDRESS,
                          &xor_addr);

    const bool has_pwd = (a->local_pwd[0] != '\0');
    uint8_t wire[WORK_BUF_LEN];
    const uint32_t wire_len = serialize_stun(
        &resp, has_pwd ? (const uint8_t *)a->local_pwd : NULL,
        has_pwd ? (uint32_t)strlen(a->local_pwd) : 0,
        has_pwd, wire, sizeof(wire));
    if (wire_len == 0) {
        XRTC_LOGW("ice: stun binding response serialize failed");
        return;
    }
    if (!xrtc_udp_send_to(recv_transport, wire, wire_len, from)) {
        XRTC_LOGW("ice: stun binding response send failed");
        return;
    }

    xrtc_plat_mutex_lock(&a->mu);
    XrtcIceCandidatePair *p =
        find_pair_by_transport_and_remote(a, recv_transport, from);
    if (p != NULL && a->triggered_check_count < MAX_TRIGGERED_CHECKS) {
        bool queued = false;
        for (uint32_t i = 0; i < a->triggered_check_count; ++i) {
            if (a->triggered_checks[i] == p) {
                queued = true;
                break;
            }
        }
        if (!queued) {
            a->triggered_checks[a->triggered_check_count++] = p;
        }
    }
    xrtc_plat_mutex_unlock(&a->mu);
}

static void on_stun_binding_request(XrtcIceAgent *a,
                                    XrtcUdpTransport *recv_transport,
                                    const uint8_t *data, uint32_t len,
                                    const XrtcSocketAddress *from) {
    XrtcStunMessage msg;
    if (!deserialize_stun_request(a, data, len, &msg)) {
        XRTC_LOGW("ice: stun binding request deserialize/MI failed");
        return;
    }

    static uint32_t stun_req_logs = 0;
    if (stun_req_logs < 16) {
        ++stun_req_logs;
        XRTC_LOGI("ice: stun binding request (consent/check)");
    }

    // 角色冲突裁决优先：冲突时回 487，不再继续处理。
    if (handle_role_conflict(a, &msg, recv_transport, from)) {
        return;
    }

    uint32_t remote_priority = xrtc_ice_compute_priority(
        XRTC_ICE_CANDIDATE_PRFLX, XRTC_ICE_LOCAL_PREFERENCE, 1);
    const XrtcStunAttribute *priority_attr =
        xrtc_stun_get_attribute(&msg, XRTC_STUN_ATTR_PRIORITY);
    if (priority_attr != NULL &&
        priority_attr->kind == XRTC_STUN_ATTR_KIND_PRIORITY) {
        remote_priority = priority_attr->u.priority;
    }
    learn_peer_reflexive_candidate(a, recv_transport, from, remote_priority);

    const bool has_use_candidate =
        xrtc_stun_get_attribute(&msg, XRTC_STUN_ATTR_USE_CANDIDATE) != NULL;
    handle_use_candidate_nomination(a, recv_transport, from,
                                    has_use_candidate);

    send_stun_binding_success(a, recv_transport, &msg, from);
}

// srflx 探测响应（STUN 服务器所回，无 MI）：学习 server-reflexive 本地候选
// 并对所有远端候选建 pair。返回 true 表示已处理。
static bool handle_srflx_probe_response(XrtcIceAgent *a, const uint8_t *data,
                                        uint32_t len) {
    XrtcStunMessage msg;
    if (!xrtc_stun_deserialize(&msg, data, len, NULL, 0))
        return false;

    xrtc_plat_mutex_lock(&a->mu);
    XrtcIceCandidatePair *p = find_pair_by_transaction_id(a, msg.tid);
    if (p == NULL || !p->srflx_probe) {
        xrtc_plat_mutex_unlock(&a->mu);
        return false;
    }
    const XrtcStunAttribute *attr =
        xrtc_stun_get_attribute(&msg, XRTC_STUN_ATTR_XOR_MAPPED_ADDRESS);
    if (attr == NULL) {
        attr = xrtc_stun_get_attribute(&msg, XRTC_STUN_ATTR_MAPPED_ADDRESS);
    }
    if (attr != NULL && attr->kind == XRTC_STUN_ATTR_KIND_ADDRESS) {
        if (a->local_candidate_count < MAX_LOCAL_CANDIDATES) {
            XrtcIceCandidateInfo srflx = p->local;
            srflx.type = XRTC_ICE_CANDIDATE_SRFLX;
            srflx.priority = xrtc_ice_compute_priority(
                XRTC_ICE_CANDIDATE_SRFLX, XRTC_ICE_LOCAL_PREFERENCE,
                srflx.component);
            stun_to_sockaddr(&attr->u.addr, &srflx.address);
            xrtc_ice_compute_foundation(srflx.foundation,
                                        sizeof(srflx.foundation),
                                        XRTC_ICE_CANDIDATE_SRFLX,
                                        &srflx.address);
            a->local_candidates[a->local_candidate_count++] = srflx;
            for (uint32_t i = 0; i < a->remote_candidate_count; ++i) {
                ensure_pair(a, &a->remote_candidates[i]);
            }
            p->state = XRTC_ICE_PAIR_SUCCEEDED;
            p->tid_valid = false;
            XrtcIceOnCandidateFn cb = a->on_local_cand;
            void *cb_user = a->on_local_cand_user;
            xrtc_plat_mutex_unlock(&a->mu);
            if (cb != NULL)
                cb(&srflx, cb_user);
            return true;
        }
    }
    xrtc_plat_mutex_unlock(&a->mu);
    return true;
}

// 成功响应的 XOR-MAPPED-ADDRESS 与 pair 本地地址不一致时，学习 prflx 本地
// 候选并更新 pair。调用方须持 mu_。
static void learn_local_prflx_from_mapped_address(
        XrtcIceAgent *a, XrtcIceCandidatePair *p,
        XrtcUdpTransport *recv_transport, const XrtcStunMessage *msg) {
    const XrtcStunAttribute *attr =
        xrtc_stun_get_attribute(msg, XRTC_STUN_ATTR_XOR_MAPPED_ADDRESS);
    if (attr == NULL || attr->kind != XRTC_STUN_ATTR_KIND_ADDRESS)
        return;
    XrtcSocketAddress mapped;
    stun_to_sockaddr(&attr->u.addr, &mapped);
    if (xrtc_addr_equal(&mapped, &p->local.address))
        return;
    XrtcIceCandidateInfo prflx = p->local;
    prflx.type = XRTC_ICE_CANDIDATE_PRFLX;
    prflx.address = mapped;
    prflx.priority = xrtc_ice_compute_priority(
        XRTC_ICE_CANDIDATE_PRFLX, XRTC_ICE_LOCAL_PREFERENCE,
        prflx.component);
    xrtc_ice_compute_foundation(prflx.foundation, sizeof(prflx.foundation),
                                XRTC_ICE_CANDIDATE_PRFLX, &mapped);
    p->local = prflx;
    p->local_transport = recv_transport;
    if (a->local_candidate_count < MAX_LOCAL_CANDIDATES) {
        a->local_candidates[a->local_candidate_count++] = prflx;
    }
}

static void on_stun_binding_success(XrtcIceAgent *a,
                                    XrtcUdpTransport *recv_transport,
                                    const uint8_t *data, uint32_t len,
                                    const XrtcSocketAddress *from) {
    // srflx 探测响应对端是 STUN 服务器（无 MI），先尝试该路径。
    if (handle_srflx_probe_response(a, data, len))
        return;
    XrtcStunMessage msg;
    if (!deserialize_stun_response(a, data, len, &msg)) {
        XRTC_LOGW("ice: stun success deserialize/MI failed");
        return;
    }

    xrtc_plat_mutex_lock(&a->mu);
    XrtcIceCandidatePair *p = find_pair_by_transaction_id(a, msg.tid);
    const bool transaction_matches = (p != NULL);
    if (p == NULL) {
        p = find_pair_by_transport_and_remote(a, recv_transport, from);
        if (p == NULL) {
            xrtc_plat_mutex_unlock(&a->mu);
            return;
        }
    }
    learn_local_prflx_from_mapped_address(a, p, recv_transport, &msg);
    const bool nomination_succeeded =
        transaction_matches && a->is_controlling &&
        p->last_request_use_candidate;
    p->state = XRTC_ICE_PAIR_SUCCEEDED;
    if (nomination_succeeded) {
        p->nominated = true;
        a->nominated_pair = p;
    }
    p->last_succeeded_at_ms = now_ms();
    if (transaction_matches) {
        p->tid_valid = false;
        p->last_request_use_candidate = false;
    }
    xrtc_plat_mutex_unlock(&a->mu);
}

static void on_stun_binding_error(XrtcIceAgent *a,
                                  XrtcUdpTransport *recv_transport,
                                  const uint8_t *data, uint32_t len,
                                  const XrtcSocketAddress *from) {
    (void)recv_transport;
    // 错误响应同样带 MESSAGE-INTEGRITY（用远端密码校验）。
    XrtcStunMessage msg;
    if (!deserialize_stun_response(a, data, len, &msg))
        return;
    const XrtcStunAttribute *attr =
        xrtc_stun_get_attribute(&msg, XRTC_STUN_ATTR_ERROR_CODE);
    if (attr == NULL || attr->kind != XRTC_STUN_ATTR_KIND_ERROR_CODE)
        return;

    xrtc_plat_mutex_lock(&a->mu);
    XrtcIceCandidatePair *p = find_pair_by_transaction_id(a, msg.tid);
    if (p == NULL || p->srflx_probe) {
        xrtc_plat_mutex_unlock(&a->mu);
        return;
    }
    const uint16_t code = attr->u.error_code.code;
    if (code != STUN_ERROR_ROLE_CONFLICT) {
        XRTC_LOGW("ice: stun error %u", code);
        p->tid_valid = false;
        p->state = XRTC_ICE_PAIR_FAILED;
        xrtc_plat_mutex_unlock(&a->mu);
        return;
    }
    // RFC 8445 §7.2.5.1：487 要求切到与所发请求相反的角色（以发送时记录的
    // 角色为准——角色可能在请求发出后已因对端请求切换过，不能读现值）。
    XRTC_LOGW("ice: 487 role conflict; sent as %s",
              p->last_request_controlling ? "controlling" : "controlled");
    p->tid_valid = false;
    p->last_request_use_candidate = false;
    switch_role(a, !p->last_request_controlling);
    // 上行已将该 pair 的事务作废；此处恒需以新角色属性重发检查。
    send_binding_request(a, p, /*with_use_candidate=*/false);
    p->state = XRTC_ICE_PAIR_IN_PROGRESS;
    xrtc_plat_mutex_unlock(&a->mu);
}

// ---- 周期回调 -----------------------------------------------------------

static void on_check_timer(void *user) {
    XrtcIceAgent *a = (XrtcIceAgent *)user;
    step_state_machine(a);

    xrtc_plat_mutex_lock(&a->mu);
    if (a->triggered_check_count > 0) {
        XrtcIceCandidatePair *p = a->triggered_checks[0];
        for (uint32_t i = 1; i < a->triggered_check_count; ++i) {
            a->triggered_checks[i - 1] = a->triggered_checks[i];
        }
        --a->triggered_check_count;
        if (p != NULL && p->state != XRTC_ICE_PAIR_FAILED &&
            p->state != XRTC_ICE_PAIR_FROZEN &&
            !(p->tid_valid && p->last_request_use_candidate)) {
            send_binding_request(a, p, /*with_use_candidate=*/false);
            p->state = XRTC_ICE_PAIR_IN_PROGRESS;
        }
        xrtc_plat_mutex_unlock(&a->mu);
        return;
    }
    for (uint32_t i = 0; i < a->pair_count; ++i) {
        XrtcIceCandidatePair *p = a->pairs[i];
        if (p->state == XRTC_ICE_PAIR_WAITING ||
            p->state == XRTC_ICE_PAIR_IN_PROGRESS) {
            send_binding_request(a, p, /*with_use_candidate=*/false);
            p->state = XRTC_ICE_PAIR_IN_PROGRESS;
        }
    }
    xrtc_plat_mutex_unlock(&a->mu);
}

static void on_keep_alive_timer(void *user) {
    XrtcIceAgent *a = (XrtcIceAgent *)user;
    xrtc_plat_mutex_lock(&a->mu);
    if (a->nominated_pair == NULL) {
        xrtc_plat_mutex_unlock(&a->mu);
        return;
    }
    send_binding_indication(a, a->nominated_pair);
    send_binding_request(a, a->nominated_pair,
                         /*with_use_candidate=*/a->is_controlling);
    xrtc_plat_mutex_unlock(&a->mu);
}

// ---- STUN 发送 ----------------------------------------------------------

static bool send_binding_indication(XrtcIceAgent *a,
                                    XrtcIceCandidatePair *pair) {
    (void)a;
    if (pair == NULL || pair->local_transport == NULL)
        return false;
    XrtcStunMessage msg;
    xrtc_stun_init(&msg, XRTC_STUN_BINDING_INDICATION, NULL);
    uint8_t wire[WORK_BUF_LEN];
    const uint32_t wire_len =
        serialize_stun(&msg, NULL, 0, false, wire, sizeof(wire));
    if (wire_len == 0)
        return false;
    return xrtc_udp_send_to(pair->local_transport, wire, wire_len,
                            &pair->remote.address);
}

static bool send_binding_request(XrtcIceAgent *a, XrtcIceCandidatePair *pair,
                                 bool with_use_candidate) {
    if (pair == NULL || pair->local_transport == NULL)
        return false;
    if (a->remote_pwd[0] == '\0')
        return false;

    XrtcStunMessage msg;
    xrtc_stun_init(&msg, XRTC_STUN_BINDING_REQUEST, NULL);
    memcpy(pair->last_tid, msg.tid, sizeof(msg.tid));
    pair->tid_valid = true;
    pair->last_request_use_candidate = with_use_candidate && a->is_controlling;
    pair->last_request_controlling = a->is_controlling;
    pair->last_request_at_ms = now_ms();

    char username[UFRAG_BUF_LEN * 2 + 2];
    xrtc_ice_compute_combined_username(username, sizeof(username),
                                       a->remote_ufrag, a->local_ufrag);
    xrtc_stun_add_username(&msg, username, (uint16_t)strlen(username));
    xrtc_stun_add_priority(&msg, pair->local.priority);
    xrtc_stun_add_ice_control(
        &msg, a->is_controlling ? XRTC_STUN_ATTR_ICE_CONTROLLING
                                : XRTC_STUN_ATTR_ICE_CONTROLLED,
        a->tie_breaker);
    if (with_use_candidate && a->is_controlling) {
        xrtc_stun_add_flag(&msg, XRTC_STUN_ATTR_USE_CANDIDATE);
    }

    uint8_t wire[WORK_BUF_LEN];
    const uint32_t wire_len = serialize_stun(
        &msg, (const uint8_t *)a->remote_pwd, (uint32_t)strlen(a->remote_pwd),
        true, wire, sizeof(wire));
    if (wire_len == 0)
        return false;
    return xrtc_udp_send_to(pair->local_transport, wire, wire_len,
                            &pair->remote.address);
}

// ---- 数据发送 -----------------------------------------------------------

// 锁外经 nominated pair 发送原始字节。
static bool send_raw(XrtcIceAgent *a, const uint8_t *data, uint32_t len) {
    xrtc_plat_mutex_lock(&a->mu);
    XrtcUdpTransport *tx = NULL;
    XrtcSocketAddress to;
    if (a->nominated_pair != NULL &&
        a->nominated_pair->local_transport != NULL) {
        tx = a->nominated_pair->local_transport;
        to = a->nominated_pair->remote.address;
    }
    xrtc_plat_mutex_unlock(&a->mu);
    if (tx == NULL)
        return false;
    return xrtc_udp_send_to(tx, data, len, &to);
}

bool xrtc_ice_send_data(XrtcIceAgent *a, const uint8_t *data, uint32_t len) {
    if (data == NULL || len == 0)
        return false;
    const uint8_t b0 = data[0];
    if (xrtc_is_dtls_packet(b0)) {
        return send_raw(a, data, len); // DTLS 记录原样透传
    }
    if (is_rtp_or_rtcp(b0)) {
        xrtc_plat_mutex_lock(&a->mu);
        XrtcSrtpSession *srtp = a->srtp_ready ? &a->srtp : NULL;
        // 加密前确认存在有效发送 pair。否则 protect 一旦执行就会推进
        // libsrtp 的 replay 窗口，而 RTP 序号因随后 send_raw 失败不递增，
        // 重试同一序号时 protect 报 replay_fail(err=9)，序号永久卡死。
        // 连接未建立/已断开时 nominated_pair 为空，这里直接拒发，
        // 等 pair 就绪后由发送方以原序号干净重试。
        const bool can_send =
            a->nominated_pair != NULL &&
            a->nominated_pair->local_transport != NULL;
        xrtc_plat_mutex_unlock(&a->mu);
        // SRTP 未就绪或暂无发送路径：返回 false，发送方视为失败。
        if (srtp == NULL || !can_send)
            return false;
        if (len > WORK_BUF_LEN - SRTP_TAIL_RESERVE)
            return false;
        // 边界加密：拷入带尾部预留的缓冲后原地加密。
        uint8_t wire[WORK_BUF_LEN];
        memcpy(wire, data, len);
        int32_t out_len = (int32_t)len;
        const bool ok = (len >= 2 && is_rtcp_payload_type(data[1]))
            ? xrtc_srtp_encrypt_rtcp(srtp, wire, &out_len)
            : xrtc_srtp_encrypt_rtp(srtp, wire, &out_len);
        if (!ok)
            return false;
        return send_raw(a, wire, (uint32_t)out_len);
    }
    return false; // 未知流量不发送
}

// ---- STUN 服务器 / 远端候选 ---------------------------------------------

void xrtc_ice_add_stun_server_addr(XrtcIceAgent *a,
                                   const XrtcSocketAddress *server) {
    bool gathering_started;
    bool appended = false;
    xrtc_plat_mutex_lock(&a->mu);
    if (a->stun_server_count < MAX_STUN_SERVERS) {
        a->stun_servers[a->stun_server_count++] = *server;
        appended = true;
    }
    gathering_started = a->gathering_started;
    xrtc_plat_mutex_unlock(&a->mu);
    // STUN 地址可能由异步 DNS 在 Start 后才解析到，补一轮 srflx 收集。
    if (appended && gathering_started) {
        gather_srflx_candidates(a);
    }
}

typedef struct XrtcDnsResolveCtx {
    XrtcIceAgent *agent;
    XrtcDnsAliveToken *alive; // grabbed
} XrtcDnsResolveCtx;

static void dns_resolve_cb(bool ok, const XrtcSocketAddress *addr,
                           void *user) {
    XrtcDnsResolveCtx *ctx = (XrtcDnsResolveCtx *)user;
    if (ok) {
        xrtc_plat_mutex_lock(&ctx->alive->mu);
        if (ctx->alive->alive) {
            xrtc_ice_add_stun_server_addr(ctx->agent, addr);
        }
        xrtc_plat_mutex_unlock(&ctx->alive->mu);
    }
    token_release(ctx->alive);
    free(ctx);
}

void xrtc_ice_add_stun_server_url(XrtcIceAgent *a, const char *url) {
    char host[256];
    uint16_t port = 3478;
    if (!xrtc_ice_parse_stun_url(url, host, sizeof(host), &port)) {
        XRTC_LOGW("ice: ignore invalid stun url: %s", url);
        return;
    }
    // 域名异步解析（不阻塞调用方）；回调在 DNS worker 线程触发，可能晚于
    // 本对象 Close/destroy 才到达——持令牌锁检查存活标志，保证使用 agent
    // 期间对象不会被析构。
    XrtcDnsResolveCtx *ctx =
        (XrtcDnsResolveCtx *)calloc(1, sizeof(*ctx));
    if (ctx == NULL)
        return;
    ctx->agent = a;
    ctx->alive = a->alive;
    token_grab(ctx->alive);
    xrtc_dns_resolve(host, port, dns_resolve_cb, ctx);
}

bool xrtc_ice_add_remote_candidate(XrtcIceAgent *a,
                                   const XrtcIceCandidateInfo *candidate) {
    xrtc_plat_mutex_lock(&a->mu);
    // 去重：重协商仍用同一服务端 ICE 传输时，每轮 offer 都会带回完整候选
    // 列表。按 type + component + 地址端口判重，重复候选视为成功且不重复
    // 占表，避免 32 条固定容量被耗尽。
    for (uint32_t i = 0; i < a->remote_candidate_count; ++i) {
        const XrtcIceCandidateInfo *old = &a->remote_candidates[i];
        if (old->type == candidate->type &&
            old->component == candidate->component &&
            xrtc_addr_equal(&old->address, &candidate->address)) {
            xrtc_plat_mutex_unlock(&a->mu);
            return true;
        }
    }
    if (a->remote_candidate_count >= MAX_REMOTE_CANDIDATES) {
        xrtc_plat_mutex_unlock(&a->mu);
        return false;
    }
    // 候选打上当前代际标记。
    XrtcIceCandidateInfo gen_candidate = *candidate;
    gen_candidate.generation = a->generation;
    a->remote_candidates[a->remote_candidate_count++] = gen_candidate;
    ensure_pair(a, &gen_candidate);
    xrtc_plat_mutex_unlock(&a->mu);
    return true;
}
