// certificate.h — 自签名 DTLS 证书与指纹。
//
// 证书在会话初始化时生成，指纹用于 SDP 身份绑定。
// 所有权：xrtc_cert_create 生成的 cert/key 归调用方，由 xrtc_cert_free 配对释放。

#ifndef XRTC_CRYPTO_CERTIFICATE_H_
#define XRTC_CRYPTO_CERTIFICATE_H_

#include <mbedtls/md.h>
#include <mbedtls/pk.h>
#include <mbedtls/x509_crt.h>

#include <stdbool.h>
#include <stdint.h>

// SHA-256 文本指纹长度（含 ':' 分隔，不含末 '\0'）。
#define XRTC_CERT_FINGERPRINT_LEN_SHA256 95
// 缓冲区上限：足以容纳 SHA-512 指纹 191 + '\0'。
#define XRTC_CERT_FINGERPRINT_BUF_LEN 256

#define XRTC_CERT_GENERATED_BITS 2048
#define XRTC_CERT_GENERATED_DAYS 365
#define XRTC_CERT_GENERATED_MAX_SIZE 4096

/// @brief 生成自签名 X.509 证书和私钥。
/// @pre cert 与 key 已执行相应 mbedtls 初始化。
/// @return 失败时会释放本次生成的资源。
bool xrtc_cert_create(bool generate_rsa, mbedtls_x509_crt *cert,
                      mbedtls_pk_context *key);

/// @brief 释放证书和私钥；空指针安全。
void xrtc_cert_free(mbedtls_x509_crt *cert, mbedtls_pk_context *key);

/// @brief 以指定哈希算法计算大写、冒号分隔的证书指纹。
/// @pre out 容量至少为 XRTC_CERT_FINGERPRINT_BUF_LEN。
bool xrtc_cert_fingerprint_with_type(mbedtls_x509_crt *cert,
                                     mbedtls_md_type_t hash_type, char *out);

/// @brief 计算 SHA-256 证书指纹。
bool xrtc_cert_fingerprint(mbedtls_x509_crt *cert, char *out);

#endif // XRTC_CRYPTO_CERTIFICATE_H_
