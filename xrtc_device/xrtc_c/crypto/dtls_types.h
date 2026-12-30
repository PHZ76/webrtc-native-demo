// dtls_types.h — DTLS 传输会话状态。
//
// 纯数据类型头，不含任何第三方依赖，供只需要状态枚举的模块（如 pc 编排层）
// 使用，避免引入 mbedTLS 头。

#ifndef XRTC_CRYPTO_DTLS_TYPES_H_
#define XRTC_CRYPTO_DTLS_TYPES_H_

/// @brief DTLS 传输会话状态。
typedef enum XrtcDtlsTransportState {
    XRTC_DTLS_NEW = 0,
    XRTC_DTLS_CONNECTING,
    XRTC_DTLS_CONNECTED,
    XRTC_DTLS_CLOSED,
    XRTC_DTLS_FAILED,
} XrtcDtlsTransportState;

#endif // XRTC_CRYPTO_DTLS_TYPES_H_
