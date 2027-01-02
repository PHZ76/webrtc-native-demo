// libsrtp 收发会话实现；同一会话的保护和解保护由互斥锁串行化以维护 replay 状态。

#include "rtc/crypto/srtp_session.h"

#include <cstring>

#include "net/logger.h"

namespace xrtc {

SrtpSession::~SrtpSession() {
    Free();
}

void SrtpSession::Free() {
    if (transmit_ != nullptr) {
        const srtp_err_status_t err = srtp_dealloc(transmit_);
        if (err != srtp_err_status_ok) {
            XRTC_LOGW("srtp: dealloc transmit session failed err=%d",
                      static_cast<int>(err));
        }
        transmit_ = nullptr;
    }
    if (receive_ != nullptr) {
        const srtp_err_status_t err = srtp_dealloc(receive_);
        if (err != srtp_err_status_ok) {
            XRTC_LOGW("srtp: dealloc receive session failed err=%d",
                      static_cast<int>(err));
        }
        receive_ = nullptr;
    }
}

bool SrtpSession::Init(const std::uint8_t* receive_key,
                       const std::uint8_t* transmit_key,
                       SrtpProfile profile) {
    if (receive_key == nullptr || transmit_key == nullptr) {
        return false;
    }

    // RTCP 一律用 default(sha1_80) policy；只有 RTP policy 随 profile 变化。
    void (*rtp_setter)(srtp_crypto_policy_t*) = nullptr;
    switch (profile) {
        case SrtpProfile::kAes128CmHmacSha1_32:
            rtp_setter = srtp_crypto_policy_set_aes_cm_128_hmac_sha1_32;
            break;
        case SrtpProfile::kAes128CmHmacSha1_80:
            rtp_setter = srtp_crypto_policy_set_rtp_default;
            break;
        default:
            XRTC_LOGE("srtp: unknown profile %d", static_cast<int>(profile));
            return false;
    }

    const auto make_policy = [rtp_setter](const std::uint8_t* key,
                                          srtp_ssrc_type_t ssrc_type) {
        srtp_policy_t policy{};
        rtp_setter(&policy.rtp);
        srtp_crypto_policy_set_rtp_default(&policy.rtcp);
        policy.key = const_cast<std::uint8_t*>(key);
        policy.ssrc.type = ssrc_type;
        return policy;
    };

    const srtp_policy_t recv_policy = make_policy(receive_key, ssrc_any_inbound);
    srtp_err_status_t err = srtp_create(&receive_, &recv_policy);
    if (err != srtp_err_status_ok) {
        XRTC_LOGE("srtp: create receive session failed err=%d",
                  static_cast<int>(err));
        return false;
    }

    srtp_policy_t xmit_policy =
        make_policy(transmit_key, ssrc_any_outbound);
    // 允许同序号重发：NACK 重传会再次 protect 已用过的序号（音频原包重传
    // 语义上要求同明文同 IV 得到同密文）。仅对出站方向打开，安全前提
    // 是重传载荷必须与原始包逐字节一致（重传路径保证这一点）。
    xmit_policy.allow_repeat_tx = 1;
    err = srtp_create(&transmit_, &xmit_policy);
    if (err != srtp_err_status_ok) {
        XRTC_LOGE("srtp: create transmit session failed err=%d",
                  static_cast<int>(err));
        Free();
        return false;
    }

    return true;
}

bool SrtpSession::DecryptSrtpPacket(void* data, std::int32_t* len) {
    if (receive_ == nullptr || data == nullptr || len == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> g(mu_);
    const srtp_err_status_t err = srtp_unprotect(receive_, data, len);
    if (err != srtp_err_status_ok) {
        XRTC_LOGW("srtp: unprotect rtp failed err=%d", static_cast<int>(err));
        return false;
    }
    return true;
}

bool SrtpSession::DecryptSrtcpPacket(void* data, std::int32_t* len) {
    if (receive_ == nullptr || data == nullptr || len == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> g(mu_);
    const srtp_err_status_t err = srtp_unprotect_rtcp(receive_, data, len);
    if (err != srtp_err_status_ok) {
        XRTC_LOGW("srtp: unprotect rtcp failed err=%d", static_cast<int>(err));
        return false;
    }
    return true;
}

bool SrtpSession::EncryptRtpPacket(void* data, std::int32_t* len) {
    if (transmit_ == nullptr || data == nullptr || len == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> g(mu_);
    const srtp_err_status_t err = srtp_protect(transmit_, data, len);
    if (err != srtp_err_status_ok) {
        XRTC_LOGW("srtp: protect rtp failed err=%d", static_cast<int>(err));
        return false;
    }
    return true;
}

bool SrtpSession::EncryptRtcpPacket(void* data, std::int32_t* len) {
    if (transmit_ == nullptr || data == nullptr || len == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> g(mu_);
    const srtp_err_status_t err = srtp_protect_rtcp(transmit_, data, len);
    if (err != srtp_err_status_ok) {
        XRTC_LOGW("srtp: protect rtcp failed err=%d", static_cast<int>(err));
        return false;
    }
    return true;
}

}  // namespace xrtc
