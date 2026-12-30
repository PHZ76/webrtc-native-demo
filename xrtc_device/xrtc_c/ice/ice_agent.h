// ice_agent.h — UDP ICE agent 与 RFC 5764 DTLS/SRTP 边界分流。
//
// 每个 host 候选使用独立 UDP socket，选中的候选对承载 STUN、DTLS、
// SRTP/SRTCP 与 SCTP/DTLS；协议回调均在 EventLoop I/O 线程触发。
// 所有权：xrtc_ice_create 返回 owned 指针，xrtc_ice_destroy 配对释放。

#ifndef XRTC_ICE_ICE_AGENT_H_
#define XRTC_ICE_ICE_AGENT_H_

#include <stdbool.h>
#include <stdint.h>

#include "crypto/dtls_session.h"
#include "crypto/srtp_session.h"
#include "ice/ice_types.h"
#include "ice/stun_message.h"
#include "net/event_loop.h"
#include "net/timer_queue.h"
#include "net/udp_transport.h"
#include "platform/plat_thread.h"
#include "platform/plat_time.h"

#ifdef __cplusplus
extern "C" {
#endif

/// @brief ICE 连通性检查与提名的生命周期状态。
typedef enum XrtcIceAgentState {
    XRTC_ICE_NEW = 0,
    XRTC_ICE_CHECK_CONNECTION,
    XRTC_ICE_CONNECTED,
    XRTC_ICE_NOMINATING,
    XRTC_ICE_READY,
    XRTC_ICE_DISCONNECTED,
    XRTC_ICE_FAILED,
    XRTC_ICE_CLOSED,
} XrtcIceAgentState;

/// @brief 返回状态的稳定文本名称。
const char *xrtc_ice_state_name(XrtcIceAgentState s);

/// @brief 判断状态迁移是否允许（任意状态可迁移至 CLOSED）。
bool xrtc_ice_state_can_transition(XrtcIceAgentState from,
                                   XrtcIceAgentState to);

// ICE 时序常量（毫秒）。
#define XRTC_ICE_CHECK_POLLING_INTERVAL_MS 50
#define XRTC_ICE_KEEPALIVE_INTERVAL_MS 1000
#define XRTC_ICE_CONNECTIVITY_TIMEOUT_MS 12000
#define XRTC_ICE_NOMINATION_TIMEOUT_MS 12000
// controlling 方 USE-CANDIDATE 提名请求的重传间隔（RFC 5389 RTO 初始值）。
#define XRTC_ICE_NOMINATION_RETRANSMIT_MS 500
// 连通后静默超过该时长（无任何入站包）即降级为 DISCONNECTED，仍继续发送
// STUN 心跳，对端恢复后可自愈回 READY。
#define XRTC_ICE_DISCONNECT_GRACE_MS 15000
// 进入 DISCONNECTED 后再静默超过该时长仍无入站包，则判定连接彻底死亡，
// 迁移 FAILED 终态（不再尝试）。两段合计 30s。
#define XRTC_ICE_DISCONNECT_FAIL_GRACE_MS 15000

/// @brief ICE 候选对检查状态。
typedef enum XrtcIcePairState {
    XRTC_ICE_PAIR_FROZEN = 0,
    XRTC_ICE_PAIR_WAITING,
    XRTC_ICE_PAIR_IN_PROGRESS,
    XRTC_ICE_PAIR_SUCCEEDED,
    XRTC_ICE_PAIR_FAILED,
} XrtcIcePairState;

/// @brief 使用一个本地 UDP socket 与一个远端地址构成的候选对。
typedef struct XrtcIceCandidatePair {
    XrtcIceCandidateInfo local;
    XrtcIceCandidateInfo remote;
    XrtcUdpTransport *local_transport; // borrowed：指向 agent 持有的 socket
    uint64_t priority;
    XrtcIcePairState state;
    bool nominated;
    // 候选对所属 ICE 代际标记（当前固定为 0）。
    uint32_t generation;
    uint8_t last_tid[12];
    bool tid_valid;
    bool last_request_use_candidate;
    // 上次检查请求携带的角色（RFC 8445 §7.2.5.1：收到 487 后须切到与所发
    // 请求相反的角色——角色可能在请求发出后已因对端请求切换过，不能读现值）。
    bool last_request_controlling;
    bool srflx_probe;
    uint64_t last_request_at_ms;
    uint64_t last_succeeded_at_ms;
} XrtcIceCandidatePair;

typedef struct XrtcIceAgent XrtcIceAgent;

/// @brief 明文媒体数据回调（SRTP 解密后）；I/O 线程触发。
typedef void (*XrtcIceOnDataFn)(const uint8_t *data, uint32_t len,
                                const XrtcSocketAddress *from, void *user);
typedef void (*XrtcIceOnStateFn)(XrtcIceAgentState state, void *user);
typedef void (*XrtcIceOnCandidateFn)(const XrtcIceCandidateInfo *candidate,
                                     void *user);
typedef void (*XrtcIceOnDtlsStateFn)(XrtcDtlsTransportState state,
                                     void *user);
/// @brief 从 DTLS 解出的 SCTP 应用数据回调。
typedef void (*XrtcIceOnSctpDataFn)(const uint8_t *data, uint32_t len,
                                    void *user);

/// @brief 创建 agent（tie-breaker 随机化，证书上下文初始化）；owned。
XrtcIceAgent *xrtc_ice_create(void);

/// @brief = Close + 释放长期证书与本体。
void xrtc_ice_destroy(XrtcIceAgent *a);

/// @brief 初始化事件循环与 DTLS；rtc_queue 用于 DTLS 客户端重传（borrowed）。
bool xrtc_ice_init(XrtcIceAgent *a, XrtcTimerQueue *rtc_queue);

bool xrtc_ice_start(XrtcIceAgent *a);

/// @brief 添加已解析 STUN 服务器；Start 后会补做一轮 srflx 收集。
void xrtc_ice_add_stun_server_addr(XrtcIceAgent *a,
                                   const XrtcSocketAddress *server);

/// @brief 添加 STUN URL 并异步解析。
/// @note Close 或 destroy 后的迟到 DNS 回调会被安全丢弃。
void xrtc_ice_add_stun_server_url(XrtcIceAgent *a, const char *url);

void xrtc_ice_set_remote_ice_credentials(XrtcIceAgent *a, const char *ufrag,
                                         const char *pwd);
void xrtc_ice_set_controlling(XrtcIceAgent *a, bool controlling);
bool xrtc_ice_is_controlling(XrtcIceAgent *a);

/// @brief 本端 ICE 凭据（borrowed，agent 内嵌缓冲）。
const char *xrtc_ice_local_ufrag(XrtcIceAgent *a);
const char *xrtc_ice_local_pwd(XrtcIceAgent *a);

bool xrtc_ice_add_remote_candidate(XrtcIceAgent *a,
                                   const XrtcIceCandidateInfo *candidate);

/// @brief 发送 DTLS 或明文 RTP/RTCP 数据。
/// @details DTLS 记录原样发送；RTP/RTCP 仅在 SRTP 就绪后由本类加密发送。
bool xrtc_ice_send_data(XrtcIceAgent *a, const uint8_t *data, uint32_t len);

/// @brief 返回用于 SDP a=fingerprint 的本端 SHA-256 指纹。
bool xrtc_ice_local_dtls_fingerprint(XrtcIceAgent *a, char *out,
                                     uint32_t out_cap);

/// @brief 设置远端 SDP DTLS 指纹和角色。
/// @param remote_is_active 远端 setup=active 时本端充当 DTLS server。
void xrtc_ice_set_remote_dtls_parameters(XrtcIceAgent *a,
                                         const char *fingerprint,
                                         bool remote_is_active);

void xrtc_ice_set_on_dtls_state(XrtcIceAgent *a, XrtcIceOnDtlsStateFn fn,
                                void *user);
void xrtc_ice_set_on_sctp_data(XrtcIceAgent *a, XrtcIceOnSctpDataFn fn,
                               void *user);
/// @brief 将 SCTP 数据封装为 DTLS application data 发送。
bool xrtc_ice_send_application_data(XrtcIceAgent *a, const uint8_t *data,
                                    uint32_t len);

void xrtc_ice_set_on_data(XrtcIceAgent *a, XrtcIceOnDataFn fn, void *user);
void xrtc_ice_set_on_state(XrtcIceAgent *a, XrtcIceOnStateFn fn, void *user);
void xrtc_ice_set_on_local_candidate(XrtcIceAgent *a,
                                     XrtcIceOnCandidateFn fn, void *user);

/// @brief 停止检查、关闭 socket 和 DTLS，并使异步 DNS 回调失效。
void xrtc_ice_close(XrtcIceAgent *a);

XrtcIceAgentState xrtc_ice_state(XrtcIceAgent *a);

/// @brief 事件循环（borrowed，peer_connection 编排层使用）。
XrtcEventLoop *xrtc_ice_loop(XrtcIceAgent *a);

#ifdef __cplusplus
}
#endif

#endif // XRTC_ICE_ICE_AGENT_H_
