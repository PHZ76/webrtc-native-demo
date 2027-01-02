#ifndef XRTC_CRYPTO_SRTP_SESSION_H_
#define XRTC_CRYPTO_SRTP_SESSION_H_

#include <srtp2/srtp.h>

#include <cstdint>
#include <mutex>

namespace xrtc {

/// @brief DTLS-SRTP 协商支持的保护配置。
enum class SrtpProfile : int {
    // 与 mbedTLS 协商结果对齐（值无业务含义，仅作 switch case 区分）。
    kAes128CmHmacSha1_80 = 0,
    kAes128CmHmacSha1_32 = 1,
};

/// @brief libsrtp 收发会话对。
/// @note 加解密操作由内部锁串行化，可供音视频发送器共享。
class SrtpSession {
 public:
    SrtpSession() = default;
    ~SrtpSession();

    SrtpSession(const SrtpSession&) = delete;
    SrtpSession& operator=(const SrtpSession&) = delete;

    /// @brief 初始化收发 SRTP 会话。
    /// @pre receive_key 与 transmit_key 均为 30 字节，且进程已调用 srtp_init()。
    bool Init(const std::uint8_t* receive_key,
              const std::uint8_t* transmit_key,
              SrtpProfile profile);

    /// @brief 原地保护或解保护 RTP/RTCP；len 为输入输出长度。
    /// @pre data 缓冲包含足够空间，len 指向有效 std::int32_t。
    bool DecryptSrtpPacket(void* data, std::int32_t* len);
    bool DecryptSrtcpPacket(void* data, std::int32_t* len);
    bool EncryptRtpPacket(void* data, std::int32_t* len);
    bool EncryptRtcpPacket(void* data, std::int32_t* len);

 private:
    void Free();

    srtp_t transmit_ = nullptr;
    srtp_t receive_ = nullptr;
    // libsrtp 的 srtp_protect / srtp_unprotect 对同一 srtp_t 不是线程安全的；
    // 视频与音频 sender 共享同一 SrtpSession 时需串行化（与 KVS pSrtpSessionLock 等价）。
    std::mutex mu_;
};

}  // namespace xrtc

#endif  // XRTC_CRYPTO_SRTP_SESSION_H_
