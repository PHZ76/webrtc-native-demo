#ifndef XRTC_CRYPTO_CERTIFICATE_H_
#define XRTC_CRYPTO_CERTIFICATE_H_

#include <mbedtls/md.h>
#include <mbedtls/pk.h>
#include <mbedtls/x509_crt.h>

#include <cstdint>

namespace xrtc {

// 与 KVS 一致：SHA-256 文本指纹长度（含 ':' 分隔，不含末 '\0'）。
inline constexpr std::uint32_t kCertificateFingerprintLengthSha256 = 95;
// 缓冲区上限：足以容纳 SHA-512 指纹 191 + '\0'。
inline constexpr std::uint32_t kCertificateFingerprintBufLen = 256;

inline constexpr std::int32_t  kGeneratedCertificateBits   = 2048;
inline constexpr std::int32_t  kGeneratedCertificateDays   = 365;
inline constexpr std::uint32_t kGeneratedCertificateMaxSize = 4096;

/// @brief 生成自签名 X.509 证书和私钥。
/// @pre cert 与 key 已执行相应 mbedtls 初始化。
/// @return 失败时会释放本次生成的资源。
bool CreateCertificateAndKey(bool generate_rsa,
                             mbedtls_x509_crt* cert,
                             mbedtls_pk_context* key);

/// @brief 释放证书和私钥；空指针安全。
void FreeCertificateAndKey(mbedtls_x509_crt* cert, mbedtls_pk_context* key);

/// @brief 以指定哈希算法计算大写、冒号分隔的证书指纹。
/// @pre out 容量至少为 kCertificateFingerprintBufLen。
bool DtlsCertificateFingerprintWithType(mbedtls_x509_crt* cert,
                                        mbedtls_md_type_t hash_type,
                                        char* out);

/// @brief 计算 SHA-256 证书指纹。
bool DtlsCertificateFingerprint(mbedtls_x509_crt* cert, char* out);

}  // namespace xrtc

#endif  // XRTC_CRYPTO_CERTIFICATE_H_
