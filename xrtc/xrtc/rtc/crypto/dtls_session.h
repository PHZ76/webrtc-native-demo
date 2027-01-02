#ifndef XRTC_CRYPTO_DTLS_SESSION_H_
#define XRTC_CRYPTO_DTLS_SESSION_H_

#include <mbedtls/ssl.h>
#include <mbedtls/pk.h>
#include <mbedtls/x509_crt.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>

#include "net/timer_queue.h"
#include "net/io_buffer.h"
#include "rtc/crypto/certificate.h"
#include "rtc/crypto/dtls_types.h"
#include "rtc/crypto/srtp_session.h"

namespace xrtc {

/// @brief 判断数据报首字节是否属于 RFC 5764 DTLS 区间。
inline bool IsDtlsPacket(std::uint8_t b0) {
    return b0 >= 20 && b0 <= 63;
}

// 与 KVS 一致的常量。
inline constexpr std::uint32_t kMaxSrtpMasterKeyLen   = 16;
inline constexpr std::uint32_t kMaxSrtpSaltKeyLen     = 14;
inline constexpr std::uint32_t kMaxDtlsRandomBytesLen = 32;
inline constexpr std::uint32_t kMaxDtlsMasterKeyLen   = 48;
// DTLS MTU 同时约束 mbedtls 记录分片与 BIO 读缓冲，后者必须不小于前者。
inline constexpr std::uint32_t kDtlsMtu               = 1500;
inline constexpr std::uint32_t kDtlsTransmissionIntervalMs = 200;
inline constexpr std::uint32_t kDtlsTimerStartDelayMs      = 100;

/// @brief DTLS-SRTP 导出的客户/服务端写入密钥材料。
struct DtlsKeyingMaterial {
    std::uint8_t client_write_key[kMaxSrtpMasterKeyLen + kMaxSrtpSaltKeyLen];
    std::uint8_t server_write_key[kMaxSrtpMasterKeyLen + kMaxSrtpSaltKeyLen];
    SrtpProfile  srtp_profile = SrtpProfile::kAes128CmHmacSha1_80;
};

/// @brief 基于 mbedTLS 的 DTLS 会话与 DTLS-SRTP 密钥导出器。
/// @details 所有 mbedTLS 状态由内部递归锁保护。网络层通过 PacketSendCallback 取得
/// DTLS 数据报；状态回调在锁外触发，允许回调继续驱动上层状态机。
class DtlsSession {
 public:
    /// @brief mbedTLS BIO 发送回调；true 表示数据报已交给下层网络。
    using PacketSendCallback = std::function<bool(const std::uint8_t* data, std::uint32_t len)>;
    using OnStateChangeFn = std::function<void(DtlsTransportState state)>;

    DtlsSession();
    ~DtlsSession();

    DtlsSession(const DtlsSession&) = delete;
    DtlsSession& operator=(const DtlsSession&) = delete;

    /// @brief 创建 SSL 配置和自签名证书。
    /// @param rtc_queue 为客户端 DTLS 重传提供定时器（非拥有，由调用方注入）。
    /// @param generate_rsa_certificate false 生成 ECDSA P-256，true 生成 RSA-2048。
    bool Init(TimerQueue* rtc_queue, bool generate_rsa_certificate);

    /// @brief 采用外部已生成证书初始化（ICE restart 重建会话时复用同一证书）。
    /// @details 本对象不拥有 cert/key，调用方必须保证其生命周期长于本对象；
    ///          析构时不会释放借用的证书。a=fingerprint 因此在 restart 前后
    ///          保持不变，对端指纹校验持续有效。
    bool InitBorrowedCertificate(TimerQueue* rtc_queue,
                                 mbedtls_x509_crt* cert,
                                 mbedtls_pk_context* key);

    void SetPacketSendCallback(PacketSendCallback fn);
    void SetOnStateChange(OnStateChangeFn fn);

    /// @brief 启动握手；is_server 仅决定 DTLS 角色。
    bool Start(bool is_server);

    /// @brief 处理一个网络 DTLS 数据报并原地输出可读的应用数据。
    /// @param[in,out] len 输入 DTLS 报文长度，输出 mbedTLS 解出的应用数据长度。
    /// @return 握手或解码失败时返回 false。
    bool ProcessPacket(std::uint8_t* data, std::int32_t* len);

    /// @brief 通过 DTLS application data 发送上层字节。
    bool PutApplicationData(const std::uint8_t* data, std::int32_t len);

    /// @brief 发送 close_notify 并迁移到 Closed；可安全重复调用。
    bool Shutdown();

    /// @brief 获取本端 SHA-256 证书指纹文本。
    bool GetLocalCertificateFingerprint(char* out, std::uint32_t out_len) const;

    /// @brief 借出本会话证书（供 ICE restart 重建 DTLS 时复用）。
    /// @note 借用方不得释放；返回指针生命周期与本对象一致。
    mbedtls_x509_crt* Certificate() { return &cert_; }
    mbedtls_pk_context* PrivateKey() { return &key_; }

    /// @brief 校验对端证书是否匹配 SDP 指纹。
    bool VerifyRemoteCertificateFingerprint(const char* expected);

    /// @brief 握手成功后导出 SRTP 收发密钥和配置。
    bool PopulateKeyingMaterial(DtlsKeyingMaterial* out);

 private:
    // mbedTLS BIO 回调（C 风格签名）。
    static int OnSendCallback(void* ctx, const unsigned char* buf, size_t len);
    static int OnRecvCallback(void* ctx, unsigned char* buf, size_t len);
    static void OnSetTimerCallback(void* ctx, std::uint32_t intermediate_ms,
                                   std::uint32_t final_ms);
    static int OnGetTimerCallback(void* ctx);
    static void OnKeyExportCallback(void* ctx,
                                    mbedtls_ssl_key_export_type secret_type,
                                    const unsigned char* secret,
                                    size_t secret_len,
                                    const unsigned char client_random[32],
                                    const unsigned char server_random[32],
                                    mbedtls_tls_prf_types tls_prf_type);

    void ChangeState(DtlsTransportState new_state);
    bool DriveHandshakeOnce();          // client 周期定时器中调用
    bool HandshakeComplete() const;
    void CancelHandshakeTimer();

    mutable std::recursive_mutex ssl_mu_;

    PacketSendCallback packet_send_callback_;
    OnStateChangeFn on_state_change_;

    DtlsTransportState state_ = DtlsTransportState::kNew;
    std::atomic<bool> started_{false};
    std::atomic<bool> shutdown_{false};

    // mbedTLS 资源。
    mbedtls_ssl_config     ssl_cfg_{};
    mbedtls_ssl_context    ssl_ctx_{};
    mbedtls_x509_crt       cert_{};
    mbedtls_pk_context     key_{};
    // 证书是否由本对象拥有（Init 自生成）；借用外部证书时为 false，析构不释放。
    bool owns_certificate_ = true;

    char fingerprint_[kCertificateFingerprintBufLen] = {};

    // mbedTLS DTLS 重传定时状态。
    struct {
        std::uint64_t updated_ms = 0;
        std::uint32_t intermediate_ms = 0;
        std::uint32_t final_ms = 0;
    } timer_state_;

    // BIO 接收侧缓冲区。
    std::unique_ptr<IoBuffer> read_buffer_;

    // 握手完成后保存 master secret + client/server random + tls_prf 类型。
    struct {
        std::uint8_t master_secret[kMaxDtlsMasterKeyLen]{};
        std::uint8_t rand_bytes[2 * kMaxDtlsRandomBytesLen]{};
        mbedtls_tls_prf_types tls_profile = MBEDTLS_SSL_TLS_PRF_NONE;
    } tls_keys_;

    // 客户端握手定时器（仅 client）。
    struct TimerAliveToken {
        std::mutex mu;
        bool alive = true;
    };
    std::shared_ptr<TimerAliveToken> timer_alive_ =
        std::make_shared<TimerAliveToken>();
    TimerQueue* rtc_queue_ = nullptr;  // 非拥有，由调用方注入
    TimerQueue::TimerId timer_id_ = 0;
    bool timer_active_ = false;
};

}  // namespace xrtc

#endif  // XRTC_CRYPTO_DTLS_SESSION_H_
