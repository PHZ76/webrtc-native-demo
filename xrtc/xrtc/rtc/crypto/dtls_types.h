#ifndef XRTC_CRYPTO_DTLS_TYPES_H_
#define XRTC_CRYPTO_DTLS_TYPES_H_

namespace xrtc {

/// @brief DTLS 传输会话状态。
/// @details 纯数据类型头，不含任何第三方依赖，供只需要状态枚举的模块
/// （如 PeerConnection 编排层）使用，避免引入 mbedTLS 头。
enum class DtlsTransportState : int {
    kNew = 0,
    kConnecting,
    kConnected,
    kClosed,
    kFailed,
};

}  // namespace xrtc

#endif  // XRTC_CRYPTO_DTLS_TYPES_H_
