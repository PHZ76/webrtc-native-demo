// srtp_session.h — libsrtp 收发会话对。
//
// 加解密操作由内部互斥锁串行化，可供音视频发送器共享；
// 由 xrtc_srtp_init 初始化、xrtc_srtp_deinit 配对释放。

#ifndef XRTC_CRYPTO_SRTP_SESSION_H_
#define XRTC_CRYPTO_SRTP_SESSION_H_

#include <srtp2/srtp.h>

#include <stdbool.h>
#include <stdint.h>

#include "platform/plat_thread.h"

/// @brief DTLS-SRTP 协商支持的保护配置。
typedef enum XrtcSrtpProfile {
    // 与 mbedTLS 协商结果对齐（值无业务含义，仅作 switch case 区分）。
    XRTC_SRTP_AES128_CM_HMAC_SHA1_80 = 0,
    XRTC_SRTP_AES128_CM_HMAC_SHA1_32 = 1,
} XrtcSrtpProfile;

typedef struct XrtcSrtpSession {
    srtp_t transmit;         // owned：发送方向会话
    srtp_t receive;          // owned：接收方向会话
    XrtcPlatMutex mu;
    bool transmit_ready;
    bool receive_ready;
} XrtcSrtpSession;

/// @brief 初始化收发 SRTP 会话（内嵌语义；用 destroy 配对）。
/// @pre receive_key 与 transmit_key 均为 30 字节，且进程已调用 srtp_init()。
bool xrtc_srtp_init(XrtcSrtpSession *s, const uint8_t *receive_key,
                    const uint8_t *transmit_key, XrtcSrtpProfile profile);

/// @brief 释放会话（幂等，NULL 安全）。
void xrtc_srtp_deinit(XrtcSrtpSession *s);

/// @brief 原地保护或解保护 RTP/RTCP；len 为输入输出长度。
bool xrtc_srtp_decrypt_rtp(XrtcSrtpSession *s, void *data, int32_t *len);
bool xrtc_srtp_decrypt_rtcp(XrtcSrtpSession *s, void *data, int32_t *len);
bool xrtc_srtp_encrypt_rtp(XrtcSrtpSession *s, void *data, int32_t *len);
bool xrtc_srtp_encrypt_rtcp(XrtcSrtpSession *s, void *data, int32_t *len);

#endif // XRTC_CRYPTO_SRTP_SESSION_H_
