// dtls_session.h — 基于 mbedTLS 的 DTLS 会话与 DTLS-SRTP 密钥导出器。
//
// 线程模型：所有 mbedTLS 调用经内部互斥锁串行化（锁内不重入公开接口），
// 状态回调在锁外触发，允许回调继续驱动上层状态机。
// 所有权：xrtc_dtls_create 返回 owned 指针，xrtc_dtls_destroy 配对释放。

#ifndef XRTC_CRYPTO_DTLS_SESSION_H_
#define XRTC_CRYPTO_DTLS_SESSION_H_

#include <mbedtls/ssl.h>
#include <mbedtls/pk.h>
#include <mbedtls/x509_crt.h>

#include <stdbool.h>
#include <stdint.h>

#include "crypto/dtls_types.h"
#include "crypto/srtp_session.h"
#include "net/timer_queue.h"
#include "platform/plat_thread.h"
#include "util/io_buffer.h"

/// @brief 判断数据报首字节是否属于 RFC 5764 DTLS 区间。
static inline bool xrtc_is_dtls_packet(uint8_t b0) {
    return b0 >= 20 && b0 <= 63;
}

#define XRTC_DTLS_MAX_SRTP_MASTER_KEY_LEN 16
#define XRTC_DTLS_MAX_SRTP_SALT_KEY_LEN 14
#define XRTC_DTLS_MAX_RANDOM_BYTES_LEN 32
#define XRTC_DTLS_MAX_MASTER_KEY_LEN 48
// DTLS MTU 同时约束 mbedtls 记录分片与 BIO 读缓冲，后者必须不小于前者。
#define XRTC_DTLS_MTU 1500
#define XRTC_DTLS_TRANSMISSION_INTERVAL_MS 200
#define XRTC_DTLS_TIMER_START_DELAY_MS 100
// SHA-256 文本指纹缓冲区长度。
#define XRTC_DTLS_FINGERPRINT_BUF_LEN 256

/// @brief DTLS-SRTP 导出的客户/服务端写入密钥材料。
typedef struct XrtcDtlsKeyingMaterial {
    uint8_t client_write_key[XRTC_DTLS_MAX_SRTP_MASTER_KEY_LEN +
                             XRTC_DTLS_MAX_SRTP_SALT_KEY_LEN];
    uint8_t server_write_key[XRTC_DTLS_MAX_SRTP_MASTER_KEY_LEN +
                             XRTC_DTLS_MAX_SRTP_SALT_KEY_LEN];
    XrtcSrtpProfile srtp_profile;
} XrtcDtlsKeyingMaterial;

typedef struct XrtcDtlsSession XrtcDtlsSession;

/// @brief mbedTLS BIO 发送回调；true 表示数据报已交给下层网络。
typedef bool (*XrtcDtlsPacketSendFn)(const uint8_t *data, uint32_t len,
                                     void *user);

/// @brief 状态回调；在锁外触发，可安全驱动上层状态机。
typedef void (*XrtcDtlsOnStateChangeFn)(XrtcDtlsTransportState state,
                                        void *user);

/// @brief 创建会话（mbedTLS 上下文已初始化）；失败返回 NULL（owned）。
XrtcDtlsSession *xrtc_dtls_create(void);

/// @brief 释放本体（内部先 CancelHandshakeTimer，再释放 mbedTLS 资源与
/// 自有证书；借用证书不释放）。NULL 安全。
void xrtc_dtls_destroy(XrtcDtlsSession *s);

/// @brief 创建 SSL 配置和自签名证书。
/// @param rtc_queue 为客户端 DTLS 重传提供定时器（borrowed，由调用方注入）。
/// @param generate_rsa false 生成 ECDSA P-256，true 生成 RSA-2048。
bool xrtc_dtls_init(XrtcDtlsSession *s, XrtcTimerQueue *rtc_queue,
                    bool generate_rsa);

/// @brief 采用外部已生成证书初始化（ICE restart 重建会话时复用同一证书）。
/// @details 本对象不拥有 cert/key（borrowed），调用方必须保证其生命周期
/// 长于本对象；析构时不释放。a=fingerprint 因此在 restart 前后保持不变。
bool xrtc_dtls_init_borrowed_cert(XrtcDtlsSession *s,
                                  XrtcTimerQueue *rtc_queue,
                                  mbedtls_x509_crt *cert,
                                  mbedtls_pk_context *key);

void xrtc_dtls_set_packet_send(XrtcDtlsSession *s, XrtcDtlsPacketSendFn fn,
                               void *user);
void xrtc_dtls_set_on_state_change(XrtcDtlsSession *s,
                                   XrtcDtlsOnStateChangeFn fn, void *user);

/// @brief 启动握手；is_server 仅决定 DTLS 角色。
bool xrtc_dtls_start(XrtcDtlsSession *s, bool is_server);

/// @brief 处理一个网络 DTLS 数据报并原地输出可读的应用数据。
/// @param[in,out] len 输入 DTLS 报文长度，输出解出的应用数据长度。
/// @return 握手或解码失败时返回 false。
bool xrtc_dtls_process_packet(XrtcDtlsSession *s, uint8_t *data, int32_t *len);

/// @brief 通过 DTLS application data 发送上层字节。
bool xrtc_dtls_put_application_data(XrtcDtlsSession *s, const uint8_t *data,
                                    int32_t len);

/// @brief 发送 close_notify 并迁移到 Closed；可安全重复调用。
bool xrtc_dtls_shutdown(XrtcDtlsSession *s);

/// @brief 获取本端 SHA-256 证书指纹文本。
bool xrtc_dtls_local_fingerprint(XrtcDtlsSession *s, char *out,
                                 uint32_t out_len);

/// @brief 借出本会话证书（供 ICE restart 重建 DTLS 时复用）。
/// @note borrowed；返回指针生命周期与本对象一致。
mbedtls_x509_crt *xrtc_dtls_certificate(XrtcDtlsSession *s);
mbedtls_pk_context *xrtc_dtls_private_key(XrtcDtlsSession *s);

/// @brief 校验对端证书是否匹配 SDP 指纹。
bool xrtc_dtls_verify_remote_fingerprint(XrtcDtlsSession *s,
                                         const char *expected);

/// @brief 握手成功后导出 SRTP 收发密钥和配置。
bool xrtc_dtls_populate_keying_material(XrtcDtlsSession *s,
                                        XrtcDtlsKeyingMaterial *out);

#endif // XRTC_CRYPTO_DTLS_SESSION_H_
