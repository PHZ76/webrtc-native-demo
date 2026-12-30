// sctp_session.c — usrsctp association 与 DCEP 编解码实现。
//
// SCTP 报文由 DTLS application data 承载。usrsctp 允许 conninput 同步触发
// 上行回调，因而本模块以递归锁覆盖输入、输出和通知路径，调用线程固定为
// rtc_queue 工作线程。

#include "data/sctp_session.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <usrsctp.h>

#include "data/data_channel.h" // XRTC_DC_LABEL_LEN（入站 label 拷贝缓冲）
#include "platform/plat_thread.h"
#include "platform/plat_time.h" // xrtc_plat_sleep_ms
#include "util/log.h"

// ============================================================================
// 常量
// ============================================================================

#define XRTC_SCTP_PORT 5000
#define XRTC_SCTP_MTU 1000
#define XRTC_SCTP_MAX_DCEP_PACKET 1024
// SCTP 心跳间隔（毫秒）：usrsctp 默认 30s 太慢，网络切换场景下探测路径
// 恢复太迟；5s 周期使 association 在弱中断后更快自愈或更快判定不可恢复。
#define XRTC_SCTP_HEARTBEAT_MS 5000

#define XRTC_SCTP_PPID_DCEP 50
#define XRTC_SCTP_PPID_STRING 51
#define XRTC_SCTP_PPID_BINARY 53

#define XRTC_DCEP_ACK 0x02
#define XRTC_DCEP_OPEN 0x03
#define XRTC_DCEP_RELIABLE_ORDERED 0x00
#define XRTC_DCEP_RELIABLE_UNORDERED 0x80

// ============================================================================
// 生命周期网关
// ============================================================================

typedef struct XrtcSctpGate {
    XrtcPlatMutex mu;
    XrtcPlatCondVar cv;
    bool closed;
    int inflight;
    XrtcSctpSession *owner;
    XrtcSctpOutboundFn outbound;
    void *outbound_user;
} XrtcSctpGate;

struct XrtcSctpSession {
    XrtcSctpOutboundFn outbound;
    void *outbound_user;
    XrtcSctpGate *gate;   // owned（Close 排空后释放）
    struct socket *socket;
    bool closed;
    // usrsctp_conninput 会同步触发入站回调，后者可能发送 DCEP ACK（重入）。
    XrtcPlatMutex mu; // 递归互斥锁
    XrtcSctpOnOpenFn on_open;
    void *on_open_user;
    XrtcSctpOnAckFn on_ack;
    void *on_ack_user;
    XrtcSctpOnAssocFn on_assoc_up;
    void *on_assoc_up_user;
    XrtcSctpOnAssocFn on_assoc_down;
    void *on_assoc_down_user;
    XrtcSctpOnMessageFn on_message;
    void *on_message_user;
};

// ---- 全局：gate 注册表 + usrsctp 一次性初始化 ----

/// 活跃 gate 注册表容量（并存 SCTP 会话上限）。
#define XRTC_SCTP_MAX_GATES 8

static XrtcPlatMutex g_gates_mu;
static XrtcSctpGate *g_gates[XRTC_SCTP_MAX_GATES];
static uint32_t g_gates_count;

// usrsctp 进程级一次性初始化状态：0=未做 1=进行中 2=完成。
static volatile long g_usrsctp_state = 0;

static bool xrtc_cas_long(volatile long *ptr, long expected, long desired) {
#if defined(_WIN32)
    return InterlockedCompareExchange(ptr, desired, expected) == expected;
#else
    return __sync_bool_compare_and_swap(ptr, expected, desired);
#endif
}

static int sctp_outbound_packet_cb(void *addr, void *data, size_t length,
                                   uint8_t tos, uint8_t set_df);
static int sctp_inbound_packet_cb(struct socket *sock,
                                  union sctp_sockstore addr, void *data,
                                  size_t length, struct sctp_rcvinfo rcv,
                                  int flags, void *ulp_info);

// 进程生命周期内只初始化一次，永不 usrsctp_finish()：
// 1. usrsctp_finish 后无法安全地重新 usrsctp_init（库内全局状态不可重入，
//    二次 init 会导致关闭时崩溃）；
// 2. finish 与正在执行的内部定时器回调存在竞态。
static void ensure_usrsctp_init(void) {
    if (g_usrsctp_state == 2)
        return;
    if (xrtc_cas_long(&g_usrsctp_state, 0, 1)) {
        xrtc_plat_mutex_init(&g_gates_mu);
        usrsctp_init(0, sctp_outbound_packet_cb, NULL);
        usrsctp_sysctl_set_sctp_ecn_enable(0);
#if defined(_WIN32)
        InterlockedExchange(&g_usrsctp_state, 2);
#else
        __sync_lock_release(&g_usrsctp_state);
        g_usrsctp_state = 2;
#endif
    } else {
        // 另一个线程正在初始化：自旋等待完成（仅多 PC 并发首建时触发）。
        while (g_usrsctp_state != 2)
            xrtc_plat_sleep_ms(1);
    }
}

// ---- gate 注册表 ----

static bool gate_register(XrtcSctpGate *gate) {
    xrtc_plat_mutex_lock(&g_gates_mu);
    if (g_gates_count >= XRTC_SCTP_MAX_GATES) {
        xrtc_plat_mutex_unlock(&g_gates_mu);
        return false;
    }
    g_gates[g_gates_count++] = gate;
    xrtc_plat_mutex_unlock(&g_gates_mu);
    return true;
}

static void gate_unregister(XrtcSctpGate *gate) {
    xrtc_plat_mutex_lock(&g_gates_mu);
    for (uint32_t i = 0; i < g_gates_count; ++i) {
        if (g_gates[i] == gate) {
            g_gates[i] = g_gates[g_gates_count - 1];
            --g_gates_count;
            break;
        }
    }
    xrtc_plat_mutex_unlock(&g_gates_mu);
}

// 查找并占位一个在飞回调：成功时 inflight 已 +1，并取出 owner/outbound
// 快照；gate 已关闭或未注册时返回 NULL。
static XrtcSctpGate *gate_acquire(void *key, XrtcSctpSession **owner_out,
                                  XrtcSctpOutboundFn *outbound_out,
                                  void **outbound_user_out) {
    if (key == NULL)
        return NULL;
    XrtcSctpGate *gate = NULL;
    xrtc_plat_mutex_lock(&g_gates_mu);
    for (uint32_t i = 0; i < g_gates_count; ++i) {
        if ((void *)g_gates[i] == key) {
            gate = g_gates[i];
            break;
        }
    }
    xrtc_plat_mutex_unlock(&g_gates_mu);
    if (gate == NULL)
        return NULL;
    xrtc_plat_mutex_lock(&gate->mu);
    if (gate->closed) {
        xrtc_plat_mutex_unlock(&gate->mu);
        return NULL;
    }
    ++gate->inflight;
    if (owner_out != NULL)
        *owner_out = gate->owner;
    if (outbound_out != NULL)
        *outbound_out = gate->outbound;
    if (outbound_user_out != NULL)
        *outbound_user_out = gate->outbound_user;
    xrtc_plat_mutex_unlock(&gate->mu);
    return gate;
}

static void gate_release(XrtcSctpGate *gate) {
    if (gate == NULL)
        return;
    xrtc_plat_mutex_lock(&gate->mu);
    const bool drained = --gate->inflight == 0 && gate->closed;
    if (drained)
        xrtc_plat_cv_broadcast(&gate->cv);
    xrtc_plat_mutex_unlock(&gate->mu);
}

// ---- 字节序小工具 ----

static uint16_t read_u16_be(const uint8_t *p) {
    return (uint16_t)((uint16_t)(p[0] << 8) | p[1]);
}

static void write_u16_be(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void write_u32_be(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void init_addr(void *ptr, struct sockaddr_conn *out) {
    memset(out, 0, sizeof(*out));
#if defined(HAVE_SCONN_LEN)
    out->sconn_len = sizeof(*out);
#endif
    out->sconn_family = AF_CONN;
    out->sconn_port = htons(XRTC_SCTP_PORT);
    out->sconn_addr = ptr;
}

// ============================================================================
// 会话实现
// ============================================================================

XrtcSctpSession *xrtc_sctp_create(void) {
    XrtcSctpSession *s = (XrtcSctpSession *)calloc(1, sizeof(*s));
    if (s == NULL)
        return NULL;
    xrtc_plat_mutex_init_recursive(&s->mu);
    return s;
}

void xrtc_sctp_destroy(XrtcSctpSession *s) {
    if (s == NULL)
        return;
    xrtc_sctp_close(s);
    xrtc_plat_mutex_deinit(&s->mu);
    free(s);
}

static bool configure_socket(struct socket *sock, void *gate_key) {
    struct sctp_event event;
    memset(&event, 0, sizeof(event));
    event.se_assoc_id = SCTP_ALL_ASSOC;
    event.se_on = 1;
    const uint16_t events[] = {
        SCTP_ASSOC_CHANGE,
        SCTP_SHUTDOWN_EVENT,
        SCTP_SEND_FAILED_EVENT,
    };
    for (uint32_t i = 0; i < sizeof(events) / sizeof(events[0]); ++i) {
        event.se_type = events[i];
        usrsctp_setsockopt(sock, IPPROTO_SCTP, SCTP_EVENT, &event,
                           sizeof(event));
    }

    struct sctp_initmsg initmsg;
    memset(&initmsg, 0, sizeof(initmsg));
    initmsg.sinit_num_ostreams = 300;
    initmsg.sinit_max_instreams = 300;
    if (usrsctp_setsockopt(sock, IPPROTO_SCTP, SCTP_INITMSG, &initmsg,
                           sizeof(initmsg)) != 0) {
        return false;
    }

    struct sockaddr_conn remote;
    init_addr(gate_key, &remote);
    struct sctp_paddrparams params;
    memset(&params, 0, sizeof(params));
    memcpy(&params.spp_address, &remote, sizeof(remote));
    params.spp_flags = SPP_PMTUD_DISABLE | SPP_HB_ENABLE;
    params.spp_pathmtu = XRTC_SCTP_MTU;
    // 心跳加急：默认 30s 较慢，缩短到 5s 以便网络切换后更快探测路径。
    params.spp_hbinterval = XRTC_SCTP_HEARTBEAT_MS;
    usrsctp_setsockopt(sock, IPPROTO_SCTP, SCTP_PEER_ADDR_PARAMS, &params,
                       sizeof(params));
    return true;
}

bool xrtc_sctp_init(XrtcSctpSession *s, XrtcSctpOutboundFn outbound,
                    void *user) {
    if (s == NULL || outbound == NULL)
        return false;
    xrtc_plat_mutex_lock(&s->mu);
    if (s->socket != NULL) {
        xrtc_plat_mutex_unlock(&s->mu);
        return true;
    }

    s->outbound = outbound;
    s->outbound_user = user;
    s->closed = false;
    ensure_usrsctp_init();

    // 回调网关：usrsctp 侧仅持有 gate 裸指针，生命周期由注册表与 inflight 仲裁。
    XrtcSctpGate *gate = (XrtcSctpGate *)calloc(1, sizeof(*gate));
    if (gate == NULL) {
        xrtc_plat_mutex_unlock(&s->mu);
        return false;
    }
    xrtc_plat_mutex_init(&gate->mu);
    xrtc_plat_cv_init(&gate->cv);
    gate->owner = s;
    gate->outbound = outbound;
    gate->outbound_user = user;
    s->gate = gate;
    void *key = (void *)gate;
    if (!gate_register(gate)) {
        XRTC_LOGE("sctp: gate registry full");
        free(gate);
        s->gate = NULL;
        xrtc_plat_mutex_unlock(&s->mu);
        return false;
    }
    usrsctp_register_address(key);

    s->socket = usrsctp_socket(AF_CONN, SOCK_STREAM, IPPROTO_SCTP,
                               sctp_inbound_packet_cb, NULL, 0, key);
    if (s->socket == NULL) {
        XRTC_LOGE("sctp: usrsctp_socket failed");
        usrsctp_deregister_address(key);
        gate_unregister(gate);
        free(gate);
        s->gate = NULL;
        xrtc_plat_mutex_unlock(&s->mu);
        return false;
    }
    if (!configure_socket(s->socket, key)) {
        xrtc_sctp_close(s);
        xrtc_plat_mutex_unlock(&s->mu);
        return false;
    }
    if (usrsctp_set_non_blocking(s->socket, 1) != 0) {
        XRTC_LOGE("sctp: failed to make socket non-blocking");
        xrtc_sctp_close(s);
        xrtc_plat_mutex_unlock(&s->mu);
        return false;
    }

    struct sockaddr_conn local;
    struct sockaddr_conn remote;
    init_addr(key, &local);
    init_addr(key, &remote);
    if (usrsctp_bind(s->socket, (struct sockaddr *)&local,
                     sizeof(local)) != 0) {
        XRTC_LOGE("sctp: bind failed");
        xrtc_sctp_close(s);
        xrtc_plat_mutex_unlock(&s->mu);
        return false;
    }
    const int connect_ret =
        usrsctp_connect(s->socket, (struct sockaddr *)&remote,
                        sizeof(remote));
    if (connect_ret < 0 && errno != EINPROGRESS) {
        XRTC_LOGE("sctp: connect failed errno=%d", errno);
        xrtc_sctp_close(s);
        xrtc_plat_mutex_unlock(&s->mu);
        return false;
    }
    xrtc_plat_mutex_unlock(&s->mu);
    return true;
}

void xrtc_sctp_close(XrtcSctpSession *s) {
    if (s == NULL)
        return;
    XrtcSctpGate *gate = NULL;
    xrtc_plat_mutex_lock(&s->mu);
    if (s->closed) {
        xrtc_plat_mutex_unlock(&s->mu);
        return;
    }
    s->closed = true;
    gate = s->gate;
    if (s->socket != NULL) {
        usrsctp_set_ulpinfo(s->socket, NULL);
        usrsctp_shutdown(s->socket, SHUT_RDWR);
        usrsctp_close(s->socket);
        s->socket = NULL;
        // socket 存在时 gate 必然已建（init 先建 gate 再建 socket）。
        usrsctp_deregister_address((void *)gate);
    }
    s->outbound = NULL;
    s->outbound_user = NULL;
    xrtc_plat_mutex_unlock(&s->mu);

    // 锁外摘除并排空在飞回调：回调此时可能正沿 outbound → ICE/DTLS 路径
    // 执行（usrsctp 内部线程），其依赖对象随本会话析构，必须等其返回。
    // 注意不能在 mu 内等待：在飞的入站回调可能正在取 mu。
    if (gate != NULL) {
        xrtc_plat_mutex_lock(&gate->mu);
        gate->closed = true;
        gate->owner = NULL;
        gate->outbound = NULL;
        gate->outbound_user = NULL;
        while (gate->inflight > 0)
            xrtc_plat_cv_wait(&gate->cv, &gate->mu);
        xrtc_plat_mutex_unlock(&gate->mu);
        gate_unregister(gate);
        xrtc_plat_cv_deinit(&gate->cv);
        xrtc_plat_mutex_deinit(&gate->mu);
        free(gate);
        s->gate = NULL;
    }
}

bool xrtc_sctp_process_packet(XrtcSctpSession *s, const uint8_t *data,
                              uint32_t len) {
    if (s == NULL || data == NULL || len == 0)
        return false;
    xrtc_plat_mutex_lock(&s->mu);
    if (s->socket == NULL || s->closed || s->gate == NULL) {
        xrtc_plat_mutex_unlock(&s->mu);
        return false;
    }
    usrsctp_conninput((void *)s->gate, (uint8_t *)(uintptr_t)data, len, 0);
    xrtc_plat_mutex_unlock(&s->mu);
    return true;
}

static bool send_dcep_ack_locked(XrtcSctpSession *s, uint16_t stream_id) {
    // 仅在已持 s->mu 的路径调用（入站回调重入安全；递归锁）。
    uint8_t packet[1] = {XRTC_DCEP_ACK};
    struct sctp_sendv_spa spa;
    memset(&spa, 0, sizeof(spa));
    spa.sendv_flags |= SCTP_SEND_SNDINFO_VALID;
    spa.sendv_sndinfo.snd_sid = stream_id;
    spa.sendv_sndinfo.snd_ppid = htonl(XRTC_SCTP_PPID_DCEP);
    if (s->socket == NULL || s->closed)
        return false;
    const int ret = (int)usrsctp_sendv(s->socket, packet, sizeof(packet),
                                       NULL, 0, &spa, sizeof(spa),
                                       SCTP_SENDV_SPA, 0);
    return ret > 0;
}

bool xrtc_sctp_send_dcep(XrtcSctpSession *s, uint16_t stream_id,
                         const char *label, bool ordered) {
    if (s == NULL || label == NULL)
        return false;
    const size_t label_len = strlen(label);
    if (label_len + 12 > XRTC_SCTP_MAX_DCEP_PACKET)
        return false;
    uint8_t packet[XRTC_SCTP_MAX_DCEP_PACKET];
    memset(packet, 0, sizeof(packet));
    packet[0] = XRTC_DCEP_OPEN;
    packet[1] = ordered ? XRTC_DCEP_RELIABLE_ORDERED
                        : XRTC_DCEP_RELIABLE_UNORDERED;
    write_u32_be(packet + 4, 0);
    write_u16_be(packet + 8, (uint16_t)label_len);
    write_u16_be(packet + 10, 0);
    memcpy(packet + 12, label, label_len);

    struct sctp_sendv_spa spa;
    memset(&spa, 0, sizeof(spa));
    spa.sendv_flags |= SCTP_SEND_SNDINFO_VALID;
    spa.sendv_sndinfo.snd_sid = stream_id;
    spa.sendv_sndinfo.snd_ppid = htonl(XRTC_SCTP_PPID_DCEP);

    xrtc_plat_mutex_lock(&s->mu);
    if (s->socket == NULL || s->closed) {
        xrtc_plat_mutex_unlock(&s->mu);
        return false;
    }
    const int ret = (int)usrsctp_sendv(s->socket, packet, 12 + label_len,
                                       NULL, 0, &spa, sizeof(spa),
                                       SCTP_SENDV_SPA, 0);
    xrtc_plat_mutex_unlock(&s->mu);
    return ret > 0;
}

bool xrtc_sctp_send_data(XrtcSctpSession *s, uint16_t stream_id, bool binary,
                         const uint8_t *data, uint32_t len) {
    if (s == NULL || (len > 0 && data == NULL))
        return false;
    struct sctp_sendv_spa spa;
    memset(&spa, 0, sizeof(spa));
    spa.sendv_flags |= SCTP_SEND_SNDINFO_VALID;
    spa.sendv_sndinfo.snd_sid = stream_id;
    spa.sendv_sndinfo.snd_ppid =
        htonl(binary ? XRTC_SCTP_PPID_BINARY : XRTC_SCTP_PPID_STRING);

    xrtc_plat_mutex_lock(&s->mu);
    if (s->socket == NULL || s->closed) {
        xrtc_plat_mutex_unlock(&s->mu);
        return false;
    }
    const int ret = (int)usrsctp_sendv(s->socket, data, len, NULL, 0, &spa,
                                       sizeof(spa), SCTP_SENDV_SPA, 0);
    xrtc_plat_mutex_unlock(&s->mu);
    return ret >= 0;
}

// ============================================================================
// usrsctp C 回调（经 gate 注册表保活）
// ============================================================================

static int sctp_outbound_packet_cb(void *addr, void *data, size_t length,
                                   uint8_t tos, uint8_t set_df) {
    (void)tos;
    (void)set_df;
    // 可能由 usrsctp 内部定时器线程触发，addr 是 association 缓存的 gate
    // 裸指针；必须经注册表保活，会话已关闭时直接丢弃。
    if (data == NULL)
        return -1;
    XrtcSctpOutboundFn outbound = NULL;
    void *outbound_user = NULL;
    XrtcSctpGate *gate =
        gate_acquire(addr, NULL, &outbound, &outbound_user);
    if (gate == NULL || outbound == NULL) {
        if (gate != NULL)
            gate_release(gate);
        return -1;
    }
    // usrsctp retains ownership of data and frees it after this callback.
    const bool ok = outbound((const uint8_t *)data, (uint32_t)length,
                             outbound_user);
    gate_release(gate);
    return ok ? 0 : -1;
}

static int sctp_inbound_packet_cb(struct socket *sock,
                                  union sctp_sockstore addr, void *data,
                                  size_t length, struct sctp_rcvinfo rcv,
                                  int flags, void *ulp_info) {
    (void)sock;
    (void)addr;
    // ulp_info 为 gate 裸指针（Close 已先置 NULL，新通知直接丢弃）。
    if (ulp_info == NULL) {
        if (data != NULL)
            free(data);
        return 1;
    }
    XrtcSctpSession *self = NULL;
    XrtcSctpGate *gate = gate_acquire(ulp_info, &self, NULL, NULL);
    if (gate == NULL || self == NULL) {
        if (data != NULL)
            free(data);
        if (gate != NULL)
            gate_release(gate);
        return 1;
    }

    uint8_t *bytes = (uint8_t *)data;
    if ((flags & MSG_NOTIFICATION) != 0) {
        if (bytes != NULL && length >= 8u) { // sctp_notification header
            const union sctp_notification *notification =
                (const union sctp_notification *)bytes;
            if (notification->sn_header.sn_type == SCTP_ASSOC_CHANGE &&
                length >= sizeof(struct sctp_assoc_change)) {
                const uint32_t state =
                    notification->sn_assoc_change.sac_state;
                if (state == SCTP_COMM_UP) {
                    XRTC_LOGI("sctp: association established");
                    xrtc_plat_mutex_lock(&self->mu);
                    const XrtcSctpOnAssocFn cb = self->on_assoc_up;
                    void *cb_user = self->on_assoc_up_user;
                    xrtc_plat_mutex_unlock(&self->mu);
                    if (cb != NULL)
                        cb(cb_user);
                } else if (state == SCTP_COMM_LOST ||
                           state == SCTP_CANT_STR_ASSOC) {
                    // 超长中断超过 SCTP 心跳/重传阈值，关联不可恢复：显式
                    // 上抛，由 manager 把通道标记 Closed（不再静默挂死）。
                    XRTC_LOGW("sctp: association lost, sac_state=%u",
                              (unsigned)state);
                    xrtc_plat_mutex_lock(&self->mu);
                    const XrtcSctpOnAssocFn cb = self->on_assoc_down;
                    void *cb_user = self->on_assoc_down_user;
                    xrtc_plat_mutex_unlock(&self->mu);
                    if (cb != NULL)
                        cb(cb_user);
                }
            }
        }
        if (data != NULL)
            free(data);
        gate_release(gate);
        return 1;
    }

    const uint32_t ppid = ntohl(rcv.rcv_ppid);
    if (ppid == XRTC_SCTP_PPID_DCEP && bytes != NULL) {
        if (length >= 12 && bytes[0] == XRTC_DCEP_OPEN) {
            const uint16_t label_len = read_u16_be(bytes + 8);
            if (12u + label_len <= length) {
                // 重入：conninput 持 s->mu（递归锁）时同步触发本回调，
                // ACK 发送与同层回调触发安全。
                xrtc_plat_mutex_lock(&self->mu);
                send_dcep_ack_locked(self, rcv.rcv_sid);
                const XrtcSctpOnOpenFn cb = self->on_open;
                void *cb_user = self->on_open_user;
                xrtc_plat_mutex_unlock(&self->mu);
                if (cb != NULL) {
                    // label 未必 NUL 结尾；拷贝到临时缓冲保证文本安全。
                    char label[XRTC_DC_LABEL_LEN];
                    const size_t copy_len =
                        label_len < sizeof(label) - 1
                            ? label_len
                            : sizeof(label) - 1;
                    memcpy(label, bytes + 12, copy_len);
                    label[copy_len] = '\0';
                    cb(rcv.rcv_sid, label, cb_user);
                }
            }
        } else if (length >= 1 && bytes[0] == XRTC_DCEP_ACK) {
            XRTC_LOGD("sctp: DCEP ack stream=%u", (unsigned)rcv.rcv_sid);
            xrtc_plat_mutex_lock(&self->mu);
            const XrtcSctpOnAckFn cb = self->on_ack;
            void *cb_user = self->on_ack_user;
            xrtc_plat_mutex_unlock(&self->mu);
            if (cb != NULL)
                cb(rcv.rcv_sid, cb_user);
        }
    } else if (ppid == XRTC_SCTP_PPID_STRING || ppid == XRTC_SCTP_PPID_BINARY) {
        xrtc_plat_mutex_lock(&self->mu);
        const XrtcSctpOnMessageFn cb = self->on_message;
        void *cb_user = self->on_message_user;
        xrtc_plat_mutex_unlock(&self->mu);
        if (cb != NULL) {
            cb(rcv.rcv_sid, ppid == XRTC_SCTP_PPID_BINARY, bytes,
               (uint32_t)length, cb_user);
        }
    }

    if (data != NULL)
        free(data);
    gate_release(gate);
    return 1;
}

// ============================================================================
// 回调注册
// ============================================================================

void xrtc_sctp_set_on_open(XrtcSctpSession *s, XrtcSctpOnOpenFn fn,
                           void *user) {
    xrtc_plat_mutex_lock(&s->mu);
    s->on_open = fn;
    s->on_open_user = user;
    xrtc_plat_mutex_unlock(&s->mu);
}

void xrtc_sctp_set_on_ack(XrtcSctpSession *s, XrtcSctpOnAckFn fn,
                          void *user) {
    xrtc_plat_mutex_lock(&s->mu);
    s->on_ack = fn;
    s->on_ack_user = user;
    xrtc_plat_mutex_unlock(&s->mu);
}

void xrtc_sctp_set_on_assoc_up(XrtcSctpSession *s, XrtcSctpOnAssocFn fn,
                               void *user) {
    xrtc_plat_mutex_lock(&s->mu);
    s->on_assoc_up = fn;
    s->on_assoc_up_user = user;
    xrtc_plat_mutex_unlock(&s->mu);
}

void xrtc_sctp_set_on_assoc_down(XrtcSctpSession *s, XrtcSctpOnAssocFn fn,
                                 void *user) {
    xrtc_plat_mutex_lock(&s->mu);
    s->on_assoc_down = fn;
    s->on_assoc_down_user = user;
    xrtc_plat_mutex_unlock(&s->mu);
}

void xrtc_sctp_set_on_message(XrtcSctpSession *s, XrtcSctpOnMessageFn fn,
                              void *user) {
    xrtc_plat_mutex_lock(&s->mu);
    s->on_message = fn;
    s->on_message_user = user;
    xrtc_plat_mutex_unlock(&s->mu);
}
