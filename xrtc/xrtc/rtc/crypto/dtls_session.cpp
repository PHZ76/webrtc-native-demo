// DTLS 会话实现。
//
// mbedTLS 被配置为数据报传输并通过 BIO 回调与 ICE 对接。握手完成后，导出的
// client/server write key 不直接用于媒体，而是交由 ICE 建立两个方向的 libsrtp
// 会话。所有 mbedTLS 调用都串行化，状态回调必须在锁外执行以避免上层重入死锁。

#include "rtc/crypto/dtls_session.h"

#include <mbedtls/error.h>
#include <mbedtls/ssl.h>

#include <algorithm>
#include <chrono>
#include <cstring>

#include "net/logger.h"
#include "net/time_utils.h"
#include "rtc/crypto/certificate.h"

namespace xrtc {

namespace {

constexpr char kKeyingExtractorLabel[] = "EXTRACTOR-dtls_srtp";
constexpr int kCloseNotifyMaxAttempts = 8;

// RFC 5764 §4.1.2：本工程仅协商 SHA1_80 与 SHA1_32。
mbedtls_ssl_srtp_profile g_supported_srtp_profiles[] = {
    MBEDTLS_TLS_SRTP_AES128_CM_HMAC_SHA1_80,
    MBEDTLS_TLS_SRTP_AES128_CM_HMAC_SHA1_32,
    MBEDTLS_TLS_SRTP_UNSET,
};

// 指纹是十六进制文本，SDP 对端可能使用小写 hex；按大小写无关比较。
bool FingerprintEqualsIgnoreCase(const char* a, const char* b) {
    while (*a != '\0' && *b != '\0') {
        char ca = *a;
        char cb = *b;
        if (ca >= 'A' && ca <= 'F') ca = static_cast<char>(ca | 0x20);
        if (cb >= 'A' && cb <= 'F') cb = static_cast<char>(cb | 0x20);
        if (ca != cb) return false;
        ++a;
        ++b;
    }
    return *a == *b;
}

}  // namespace

DtlsSession::DtlsSession() {
    mbedtls_ssl_config_init(&ssl_cfg_);
    mbedtls_ssl_init(&ssl_ctx_);
    mbedtls_x509_crt_init(&cert_);
    mbedtls_pk_init(&key_);
}

DtlsSession::~DtlsSession() {
    CancelHandshakeTimer();
    if (timer_alive_) {
        std::lock_guard<std::mutex> lk(timer_alive_->mu);
        timer_alive_->alive = false;
    }
    mbedtls_ssl_free(&ssl_ctx_);
    mbedtls_ssl_config_free(&ssl_cfg_);
    // 仅释放本对象自生成的证书；借用外部证书时底层内存归调用方所有，
    // 这里只清理浅拷贝的结构体壳，避免 double-free。
    if (owns_certificate_) {
        FreeCertificateAndKey(&cert_, &key_);
    }
}

bool DtlsSession::Init(TimerQueue* rtc_queue, bool generate_rsa_certificate) {
    if (rtc_queue == nullptr) {
        return false;
    }
    rtc_queue_ = rtc_queue;

    read_buffer_ = std::make_unique<IoBuffer>(kDtlsMtu);

    if (!CreateCertificateAndKey(generate_rsa_certificate, &cert_, &key_)) {
        XRTC_LOGE("dtls: create cert+key failed");
        return false;
    }
    owns_certificate_ = true;

    if (!DtlsCertificateFingerprint(&cert_, fingerprint_)) {
        XRTC_LOGE("dtls: compute fingerprint failed");
        return false;
    }
    return true;
}

bool DtlsSession::InitBorrowedCertificate(TimerQueue* rtc_queue,
                                          mbedtls_x509_crt* cert,
                                          mbedtls_pk_context* key) {
    if (rtc_queue == nullptr || cert == nullptr || key == nullptr) {
        return false;
    }
    rtc_queue_ = rtc_queue;
    read_buffer_ = std::make_unique<IoBuffer>(kDtlsMtu);

    // 借用调用方证书：浅引用 mbedTLS 上下文，析构时不释放（owns_certificate_=false）。
    // mbedtls_ssl_conf_own_cert 只在 ssl_cfg_ 生命周期内访问 cert/key，调用方
    // （IceAgent）保证证书比本对象活得久。
    cert_ = *cert;
    key_ = *key;
    owns_certificate_ = false;

    if (!DtlsCertificateFingerprint(&cert_, fingerprint_)) {
        XRTC_LOGE("dtls: compute borrowed fingerprint failed");
        return false;
    }
    return true;
}

void DtlsSession::SetPacketSendCallback(PacketSendCallback fn) {
    std::lock_guard<std::recursive_mutex> g(ssl_mu_);
    packet_send_callback_ = std::move(fn);
}

void DtlsSession::SetOnStateChange(OnStateChangeFn fn) {
    std::lock_guard<std::recursive_mutex> g(ssl_mu_);
    on_state_change_ = std::move(fn);
}

bool DtlsSession::Start(bool is_server) {
    std::lock_guard<std::recursive_mutex> g(ssl_mu_);
    if (started_.load()) {
        return true;
    }
    started_.store(true);
    ChangeState(DtlsTransportState::kConnecting);

    if (mbedtls_ssl_config_defaults(&ssl_cfg_,
            is_server ? MBEDTLS_SSL_IS_SERVER : MBEDTLS_SSL_IS_CLIENT,
            MBEDTLS_SSL_TRANSPORT_DATAGRAM,
            MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
        XRTC_LOGE("dtls: ssl_config_defaults failed");
        return false;
    }
    mbedtls_ssl_conf_authmode(&ssl_cfg_, MBEDTLS_SSL_VERIFY_OPTIONAL);

    if (mbedtls_ssl_conf_own_cert(&ssl_cfg_, &cert_, &key_) != 0) {
        XRTC_LOGE("dtls: conf_own_cert failed");
        return false;
    }

    // 禁用 HelloVerifyRequest 防 DoS（依赖 ICE consent freshness）。
    mbedtls_ssl_conf_dtls_cookies(&ssl_cfg_, nullptr, nullptr, nullptr);

#if defined(MBEDTLS_SSL_DTLS_SRTP)
    if (mbedtls_ssl_conf_dtls_srtp_protection_profiles(
            &ssl_cfg_, g_supported_srtp_profiles) != 0) {
        XRTC_LOGE("dtls: conf_dtls_srtp_protection_profiles failed");
        return false;
    }
#else
    XRTC_LOGE("dtls: mbedtls built without MBEDTLS_SSL_DTLS_SRTP");
    return false;
#endif

    if (mbedtls_ssl_setup(&ssl_ctx_, &ssl_cfg_) != 0) {
        XRTC_LOGE("dtls: ssl_setup failed");
        return false;
    }
    mbedtls_ssl_set_mtu(&ssl_ctx_, static_cast<std::uint16_t>(kDtlsMtu));
    mbedtls_ssl_set_bio(&ssl_ctx_, this, &DtlsSession::OnSendCallback,
                        &DtlsSession::OnRecvCallback, nullptr);
    mbedtls_ssl_set_export_keys_cb(&ssl_ctx_, &DtlsSession::OnKeyExportCallback,
                                   this);
    mbedtls_ssl_set_timer_cb(&ssl_ctx_, &timer_state_,
                             &DtlsSession::OnSetTimerCallback,
                             &DtlsSession::OnGetTimerCallback);

    XRTC_LOGI("dtls: started role=%s mbedtls=%s",
              is_server ? "server" : "client", MBEDTLS_VERSION_STRING);

    if (!is_server) {
        // 客户端：100ms 后启动周期 200ms 重传定时器，直到握手完成。
        auto alive = timer_alive_;
        timer_id_ = rtc_queue_->AddTimer(
            std::chrono::milliseconds(kDtlsTimerStartDelayMs),
            std::chrono::milliseconds(kDtlsTransmissionIntervalMs),
            [this, alive]() {
                std::lock_guard<std::mutex> lk(alive->mu);
                if (!alive->alive) return;
                DriveHandshakeOnce();
            });
        timer_active_ = (timer_id_ != 0);
    }

    return true;
}

bool DtlsSession::HandshakeComplete() const {
    return mbedtls_ssl_is_handshake_over(
               const_cast<mbedtls_ssl_context*>(&ssl_ctx_)) != 0;
}

void DtlsSession::CancelHandshakeTimer() {
    if (timer_active_ && rtc_queue_ != nullptr) {
        rtc_queue_->Cancel(timer_id_);
    }
    timer_active_ = false;
}

bool DtlsSession::DriveHandshakeOnce() {
    bool notify_connected = false;
    bool notify_failed = false;
    {
        std::lock_guard<std::recursive_mutex> g(ssl_mu_);
        if (shutdown_.load()) {
            return false;
        }
        int ret;
        do {
            ret = mbedtls_ssl_handshake(&ssl_ctx_);
            if (ret != MBEDTLS_ERR_SSL_WANT_WRITE) {
                break;
            }
        } while (true);

        if (ret == 0) {
            notify_connected = true;
            CancelHandshakeTimer();
        } else if (ret == MBEDTLS_ERR_SSL_WANT_READ ||
                   ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
            return true;  // 等数据到来 / 下一次重传周期。
        } else {
            char err_str[256] = {};
            mbedtls_strerror(ret, err_str, sizeof(err_str));
            XRTC_LOGW("dtls: handshake failed ret=-0x%04x %s", -ret, err_str);
            if (read_buffer_ != nullptr) {
                read_buffer_->Reset();
            }
            notify_failed = true;
            CancelHandshakeTimer();
        }
    }

    // 状态回调在锁外触发（见 ChangeState 注释）。
    if (notify_connected) {
        ChangeState(DtlsTransportState::kConnected);
        return true;
    }
    if (notify_failed) {
        ChangeState(DtlsTransportState::kFailed);
        return false;
    }
    return false;
}

bool DtlsSession::ProcessPacket(std::uint8_t* data, std::int32_t* len) {
    if (data == nullptr || len == nullptr) {
        return false;
    }
    if (!started_.load()) {
        return false;
    }
    if (shutdown_.load()) {
        *len = 0;
        return true;
    }

    bool handshake_completed = false;
    bool fail = false;
    {
        std::lock_guard<std::recursive_mutex> g(ssl_mu_);

        if (*len <= 0) {
            *len = 0;
            return false;
        }
        read_buffer_->Reset();
        if (!read_buffer_->Write(data, static_cast<std::uint32_t>(*len))) {
            *len = 0;
            return false;
        }

        // 解密后明文长度不超过入站密文长度 *len；额外 +1 字节保证传给
        // mbedtls_ssl_read 的剩余容量恒 > 0，避免容量耗尽返回 0 被误判为 close_notify。
        const std::size_t max_plain = static_cast<std::size_t>(*len);
        std::vector<std::uint8_t> app_buf(max_plain + 1u);
        std::int32_t read_bytes = 0;
        bool iterate = true;
        while (iterate && read_buffer_->Off() < read_buffer_->Len() &&
               static_cast<std::size_t>(read_bytes) < max_plain) {
            const int ssl_ret = mbedtls_ssl_read(
                &ssl_ctx_, app_buf.data() + read_bytes,
                app_buf.size() - static_cast<std::size_t>(read_bytes));
            if (ssl_ret > 0) {
                read_bytes += ssl_ret;
            } else if (ssl_ret == 0 ||
                       ssl_ret == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
                XRTC_LOGD("dtls: peer close_notify");
                Shutdown();
                iterate = false;
            } else if (ssl_ret == MBEDTLS_ERR_SSL_WANT_READ ||
                       ssl_ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
                iterate = false;
            } else {
                char err_str[256] = {};
                mbedtls_strerror(ssl_ret, err_str, sizeof(err_str));
                XRTC_LOGW("dtls: ssl_read err=-0x%04x %s", -ssl_ret, err_str);
                mbedtls_ssl_session_reset(&ssl_ctx_);
                read_buffer_->Reset();
                read_bytes = 0;
                fail = true;
                iterate = false;
            }
        }

        if (read_bytes > 0) {
            const std::size_t copy_bytes = std::min<std::size_t>(
                static_cast<std::size_t>(read_bytes), max_plain);
            std::memcpy(data, app_buf.data(), copy_bytes);
            read_bytes = static_cast<std::int32_t>(copy_bytes);
        }

        if (!shutdown_.load() &&
            state_ == DtlsTransportState::kConnecting &&
            HandshakeComplete()) {
            read_buffer_->Reset();
            handshake_completed = true;
            CancelHandshakeTimer();
        }

        *len = read_bytes;
    }

    // 状态回调在锁外触发（见 ChangeState 注释）：上层初始化 SRTP/SCTP 时
    // 不能再持有 ssl_mu_，否则与 usrsctp 内部线程可能死锁，表现为 ICE
    // 事件循环卡死、浏览器 6s 后 disconnected/failed。
    if (handshake_completed) {
        ChangeState(DtlsTransportState::kConnected);
    }
    return !fail;
}

bool DtlsSession::PutApplicationData(const std::uint8_t* data,
                                     std::int32_t len) {
    if (data == nullptr || len < 0) {
        return false;
    }
    if (shutdown_.load()) {
        return false;
    }
    std::lock_guard<std::recursive_mutex> g(ssl_mu_);

    std::int32_t written = 0;
    while (written < len) {
        const int max_payload =
            mbedtls_ssl_get_max_out_record_payload(&ssl_ctx_);
        if (max_payload <= 0) {
            return false;
        }
        const std::int32_t write_len = std::min<std::int32_t>(
            len - written, static_cast<std::int32_t>(max_payload));
        const int ssl_ret = mbedtls_ssl_write(
            &ssl_ctx_, data + written, static_cast<std::size_t>(write_len));
        if (ssl_ret > 0) {
            written += ssl_ret;
        } else if (ssl_ret == MBEDTLS_ERR_SSL_WANT_READ ||
                   ssl_ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
            return false;
        } else {
            char err_str[256] = {};
            mbedtls_strerror(ssl_ret, err_str, sizeof(err_str));
            XRTC_LOGW("dtls: ssl_write err=-0x%04x %s", -ssl_ret, err_str);
            return false;
        }
    }
    return written == len;
}

bool DtlsSession::Shutdown() {
    std::lock_guard<std::recursive_mutex> g(ssl_mu_);
    if (shutdown_.load()) {
        return true;
    }
    for (int i = 0; i < kCloseNotifyMaxAttempts; ++i) {
        const int ret = mbedtls_ssl_close_notify(&ssl_ctx_);
        if (ret == 0) {
            break;
        }
        if (ret == MBEDTLS_ERR_SSL_WANT_READ ||
            ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
            continue;
        }
        char err_str[256] = {};
        mbedtls_strerror(ret, err_str, sizeof(err_str));
        XRTC_LOGW("dtls: close_notify failed ret=-0x%04x %s", -ret, err_str);
        break;
    }
    shutdown_.store(true);
    ChangeState(DtlsTransportState::kClosed);
    CancelHandshakeTimer();
    return true;
}

bool DtlsSession::GetLocalCertificateFingerprint(char* out,
                                                 std::uint32_t out_len) const {
    if (out == nullptr || out_len < kCertificateFingerprintLengthSha256) {
        return false;
    }
    std::lock_guard<std::recursive_mutex> g(ssl_mu_);
    const std::size_t copy_len = std::strlen(fingerprint_) + 1;
    if (out_len < copy_len) {
        return false;
    }
    std::memcpy(out, fingerprint_, copy_len);
    return true;
}

bool DtlsSession::VerifyRemoteCertificateFingerprint(const char* expected) {
    if (expected == nullptr) {
        return false;
    }
    const std::size_t expected_len = std::strlen(expected);
    mbedtls_md_type_t hash_type;
    if (expected_len == 95) {
        hash_type = MBEDTLS_MD_SHA256;
    } else if (expected_len == 143) {
        hash_type = MBEDTLS_MD_SHA384;
    } else if (expected_len == 191) {
        hash_type = MBEDTLS_MD_SHA512;
    } else {
        return false;
    }

    std::lock_guard<std::recursive_mutex> g(ssl_mu_);
    const mbedtls_x509_crt* peer = mbedtls_ssl_get_peer_cert(&ssl_ctx_);
    if (peer == nullptr) {
        return false;
    }
    char actual[kCertificateFingerprintBufLen] = {};
    if (!DtlsCertificateFingerprintWithType(
            const_cast<mbedtls_x509_crt*>(peer), hash_type, actual)) {
        return false;
    }
    return FingerprintEqualsIgnoreCase(expected, actual);
}

bool DtlsSession::PopulateKeyingMaterial(DtlsKeyingMaterial* out) {
    if (out == nullptr) {
        return false;
    }
    std::lock_guard<std::recursive_mutex> g(ssl_mu_);

    std::uint8_t buf[kMaxSrtpMasterKeyLen * 2 + kMaxSrtpSaltKeyLen * 2] = {};
    if (mbedtls_ssl_tls_prf(tls_keys_.tls_profile,
                            tls_keys_.master_secret,
                            sizeof(tls_keys_.master_secret),
                            kKeyingExtractorLabel,
                            tls_keys_.rand_bytes,
                            sizeof(tls_keys_.rand_bytes),
                            buf, sizeof(buf)) != 0) {
        return false;
    }

    std::uint32_t offset = 0;
    std::memcpy(out->client_write_key, buf + offset, kMaxSrtpMasterKeyLen);
    offset += kMaxSrtpMasterKeyLen;
    std::memcpy(out->server_write_key, buf + offset, kMaxSrtpMasterKeyLen);
    offset += kMaxSrtpMasterKeyLen;
    std::memcpy(out->client_write_key + kMaxSrtpMasterKeyLen, buf + offset,
                kMaxSrtpSaltKeyLen);
    offset += kMaxSrtpSaltKeyLen;
    std::memcpy(out->server_write_key + kMaxSrtpMasterKeyLen, buf + offset,
                kMaxSrtpSaltKeyLen);

#if defined(MBEDTLS_SSL_DTLS_SRTP)
    mbedtls_dtls_srtp_info negotiated{};
    mbedtls_ssl_get_dtls_srtp_negotiation_result(&ssl_ctx_, &negotiated);
    switch (negotiated.MBEDTLS_PRIVATE(chosen_dtls_srtp_profile)) {
        case MBEDTLS_TLS_SRTP_AES128_CM_HMAC_SHA1_80:
            out->srtp_profile = SrtpProfile::kAes128CmHmacSha1_80;
            break;
        case MBEDTLS_TLS_SRTP_AES128_CM_HMAC_SHA1_32:
            out->srtp_profile = SrtpProfile::kAes128CmHmacSha1_32;
            break;
        default:
            return false;
    }
    return true;
#else
    return false;
#endif
}

void DtlsSession::ChangeState(DtlsTransportState new_state) {
    OnStateChangeFn fn;
    {
        std::lock_guard<std::recursive_mutex> g(ssl_mu_);
        if (state_ == new_state) {
            return;
        }
        state_ = new_state;
        fn = on_state_change_;
    }
    // 回调必须在锁外执行：上层（PeerConnection）在回调里做 SRTP/SCTP 等
    // 重量级初始化，若在持锁状态下执行会阻塞 mbedtls 读路径，并可能与
    // usrsctp 内部线程形成锁死锁（ABBA：ssl_mu_ vs usrsctp 全局锁）。
    if (fn) {
        fn(new_state);
    }
}

// ---- mbedTLS BIO 回调 ------------------------------------------------------

int DtlsSession::OnSendCallback(void* ctx,
                                const unsigned char* buf,
                                size_t len) {
    auto* self = static_cast<DtlsSession*>(ctx);
    if (self == nullptr || self->packet_send_callback_ == nullptr) {
        return MBEDTLS_ERR_SSL_WANT_WRITE;
    }
    if (!self->packet_send_callback_(buf, static_cast<std::uint32_t>(len))) {
        return MBEDTLS_ERR_SSL_WANT_WRITE;
    }
    return static_cast<int>(len);
}

int DtlsSession::OnRecvCallback(void* ctx, unsigned char* buf, size_t len) {
    auto* self = static_cast<DtlsSession*>(ctx);
    if (self == nullptr || self->read_buffer_ == nullptr) {
        return MBEDTLS_ERR_SSL_WANT_READ;
    }
    if (self->read_buffer_->Off() >= self->read_buffer_->Len()) {
        return MBEDTLS_ERR_SSL_WANT_READ;
    }
    std::uint32_t read_bytes = 0;
    if (!self->read_buffer_->Read(buf, static_cast<std::uint32_t>(len),
                                  &read_bytes)) {
        return MBEDTLS_ERR_SSL_WANT_READ;
    }
    if (read_bytes == 0) {
        return MBEDTLS_ERR_SSL_WANT_READ;
    }
    return static_cast<int>(read_bytes);
}

void DtlsSession::OnSetTimerCallback(void* ctx,
                                     std::uint32_t intermediate_ms,
                                     std::uint32_t final_ms) {
    auto* state = static_cast<decltype(timer_state_)*>(ctx);
    if (state == nullptr) {
        return;
    }
    state->intermediate_ms = intermediate_ms;
    state->final_ms = final_ms;
    if (final_ms != 0) {
        state->updated_ms = NowUptimeMs();
    }
}

int DtlsSession::OnGetTimerCallback(void* ctx) {
    auto* state = static_cast<decltype(timer_state_)*>(ctx);
    if (state == nullptr) {
        return -1;
    }
    if (state->final_ms == 0) {
        return -1;
    }
    const std::uint64_t elapsed = NowUptimeMs() - state->updated_ms;
    if (elapsed >= state->final_ms) {
        return 2;
    }
    if (elapsed >= state->intermediate_ms) {
        return 1;
    }
    return 0;
}

void DtlsSession::OnKeyExportCallback(void* ctx,
                                      mbedtls_ssl_key_export_type secret_type,
                                      const unsigned char* secret,
                                      size_t secret_len,
                                      const unsigned char client_random[32],
                                      const unsigned char server_random[32],
                                      mbedtls_tls_prf_types tls_prf_type) {
    auto* self = static_cast<DtlsSession*>(ctx);
    if (self == nullptr) {
        return;
    }
    if (secret_type != MBEDTLS_SSL_KEY_EXPORT_TLS12_MASTER_SECRET) {
        XRTC_LOGE("dtls: SRTP only supports TLS 1.2 master secret, got type=%d",
                  static_cast<int>(secret_type));
        return;
    }
    if (secret_len != sizeof(self->tls_keys_.master_secret)) {
        XRTC_LOGE("dtls: master secret length mismatch %zu != %zu",
                  secret_len, sizeof(self->tls_keys_.master_secret));
        std::memset(self->tls_keys_.master_secret, 0,
                    sizeof(self->tls_keys_.master_secret));
        return;
    }
    std::memcpy(self->tls_keys_.master_secret, secret, secret_len);
    std::memcpy(self->tls_keys_.rand_bytes, client_random,
                kMaxDtlsRandomBytesLen);
    std::memcpy(self->tls_keys_.rand_bytes + kMaxDtlsRandomBytesLen,
                server_random, kMaxDtlsRandomBytesLen);
    self->tls_keys_.tls_profile = tls_prf_type;
}

}  // namespace xrtc
