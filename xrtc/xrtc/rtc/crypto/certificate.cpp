// 自签名 DTLS 证书与指纹实现；证书只在会话初始化时生成，指纹用于 SDP 身份绑定。

#include "rtc/crypto/certificate.h"

#include <mbedtls/error.h>
#include <mbedtls/oid.h>
#include <mbedtls/x509_crt.h>

#include <psa/crypto.h>

#include <cstdio>
#include <cstring>
#include <ctime>

#include "net/logger.h"
#include "net/time_utils.h"

namespace xrtc {

namespace {

constexpr char kCertSubject[] = "O=KVS-WebRTC-Client,CN=KVS-WebRTC-Client";
constexpr std::size_t kCertSerialLen = 20;

// 把毫秒 wall-clock 时间戳格式化成 mbedTLS x509 期望的 "YYYYMMDDHHMMSS" 字符串。
bool FormatRfc5280UtcTime(std::uint64_t wall_ms, char* buf, std::size_t buf_len) {
    if (buf == nullptr || buf_len < 15) {
        return false;
    }
    const std::time_t secs = static_cast<std::time_t>(wall_ms / 1000ULL);
    std::tm tm_buf{};
#if defined(_WIN32)
    if (gmtime_s(&tm_buf, &secs) != 0) {
        return false;
    }
#else
    if (gmtime_r(&secs, &tm_buf) == nullptr) {
        return false;
    }
#endif
    const std::size_t n = std::strftime(buf, buf_len, "%Y%m%d%H%M%S", &tm_buf);
    return n > 0;
}

// mbedTLS 4.x：密钥生成走 PSA（不再暴露 RSA/ECP legacy API）。
// 生成后拷贝为独立的透明 PK 上下文，PSA key 随即销毁。
bool GenerateKeyPair(bool generate_rsa, mbedtls_pk_context* key) {
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    // EXPORT 是 mbedtls_pk_copy_from_psa 的前提；SIGN 供 TLS 握手与自签名。
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_HASH |
                                   PSA_KEY_USAGE_VERIFY_HASH |
                                   PSA_KEY_USAGE_EXPORT);
    if (generate_rsa) {
        psa_set_key_type(&attr, PSA_KEY_TYPE_RSA_KEY_PAIR);
        psa_set_key_bits(&attr, kGeneratedCertificateBits);
        psa_set_key_algorithm(&attr,
                              PSA_ALG_RSA_PKCS1V15_SIGN(PSA_ALG_ANY_HASH));
    } else {
        psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
        psa_set_key_bits(&attr, 256);
        psa_set_key_algorithm(&attr,
                              PSA_ALG_DETERMINISTIC_ECDSA(PSA_ALG_ANY_HASH));
    }
    mbedtls_svc_key_id_t key_id = MBEDTLS_SVC_KEY_ID_INIT;
    if (psa_generate_key(&attr, &key_id) != PSA_SUCCESS) {
        return false;
    }
    const int ret = mbedtls_pk_copy_from_psa(key_id, key);
    psa_destroy_key(key_id);
    return ret == 0;
}

}  // namespace

bool CreateCertificateAndKey(bool generate_rsa,
                             mbedtls_x509_crt* cert,
                             mbedtls_pk_context* key) {
    if (cert == nullptr || key == nullptr) {
        return false;
    }

    bool ok = false;

    mbedtls_x509write_cert write_cert;
    mbedtls_x509write_crt_init(&write_cert);

    // 序列号：20 字节随机，清最高位保证 DER INTEGER 为正数。
    {
        std::uint8_t cert_sn[kCertSerialLen];
        if (psa_generate_random(cert_sn, sizeof(cert_sn)) != PSA_SUCCESS) {
            goto cleanup;
        }
        cert_sn[0] &= 0x7F;
        if (mbedtls_x509write_crt_set_serial_raw(&write_cert, cert_sn,
                                                 sizeof(cert_sn)) != 0) {
            goto cleanup;
        }
    }

    if (!GenerateKeyPair(generate_rsa, key)) {
        XRTC_LOGE("certificate: key generation failed");
        goto cleanup;
    }

    {
        char not_before[16];
        char not_after[16];
        const std::uint64_t now = NowWallClockMs();
        const std::uint64_t after =
            now + static_cast<std::uint64_t>(kGeneratedCertificateDays) *
                  static_cast<std::uint64_t>(24) * 3600ULL * 1000ULL;
        if (!FormatRfc5280UtcTime(now, not_before, sizeof(not_before)) ||
            !FormatRfc5280UtcTime(after, not_after, sizeof(not_after))) {
            goto cleanup;
        }
        if (mbedtls_x509write_crt_set_validity(&write_cert, not_before,
                                               not_after) != 0 ||
            mbedtls_x509write_crt_set_subject_name(&write_cert,
                                                   kCertSubject) != 0 ||
            mbedtls_x509write_crt_set_issuer_name(&write_cert,
                                                  kCertSubject) != 0) {
            goto cleanup;
        }
        mbedtls_x509write_crt_set_version(&write_cert, MBEDTLS_X509_CRT_VERSION_3);
        mbedtls_x509write_crt_set_subject_key(&write_cert, key);
        mbedtls_x509write_crt_set_issuer_key(&write_cert, key);
        mbedtls_x509write_crt_set_md_alg(&write_cert, MBEDTLS_MD_SHA256);

        char cert_buf[kGeneratedCertificateMaxSize] = {};
        const int len = mbedtls_x509write_crt_der(
            &write_cert, reinterpret_cast<unsigned char*>(cert_buf),
            sizeof(cert_buf));
        if (len < 0) {
            goto cleanup;
        }

        // mbedtls 从尾部向前写入，需按返回 len 计算实际起点。
        const unsigned char* der_start = reinterpret_cast<unsigned char*>(
            cert_buf + sizeof(cert_buf) - len);
        if (mbedtls_x509_crt_parse_der(cert, der_start,
                                        static_cast<std::size_t>(len)) != 0) {
            goto cleanup;
        }
    }

    ok = true;

cleanup:
    mbedtls_x509write_crt_free(&write_cert);
    if (!ok) {
        FreeCertificateAndKey(cert, key);
    }
    return ok;
}

void FreeCertificateAndKey(mbedtls_x509_crt* cert, mbedtls_pk_context* key) {
    if (cert != nullptr) {
        mbedtls_x509_crt_free(cert);
    }
    if (key != nullptr) {
        mbedtls_pk_free(key);
    }
}

bool DtlsCertificateFingerprintWithType(mbedtls_x509_crt* cert,
                                        mbedtls_md_type_t hash_type,
                                        char* out) {
    if (cert == nullptr || out == nullptr) {
        return false;
    }
    const mbedtls_md_info_t* md_info = mbedtls_md_info_from_type(hash_type);
    if (md_info == nullptr) {
        return false;
    }
    std::uint8_t fp[MBEDTLS_MD_MAX_SIZE];
    mbedtls_md_context_t ctx;
    mbedtls_md_init(&ctx);
    bool ok = false;
    if (mbedtls_md_setup(&ctx, md_info, 0) == 0 &&
        mbedtls_md_starts(&ctx) == 0 &&
        mbedtls_md_update(&ctx, cert->raw.p, cert->raw.len) == 0 &&
        mbedtls_md_finish(&ctx, fp) == 0) {
        ok = true;
    }
    mbedtls_md_free(&ctx);
    if (!ok) {
        return false;
    }
    const std::size_t size =
        static_cast<std::size_t>(mbedtls_md_get_size(md_info));
    char* p = out;
    for (std::size_t i = 0; i < size; ++i) {
        std::snprintf(p, 4, "%.2X:", fp[i]);
        p += 3;
    }
    *(p - 1) = '\0';
    return true;
}

bool DtlsCertificateFingerprint(mbedtls_x509_crt* cert, char* out) {
    return DtlsCertificateFingerprintWithType(cert, MBEDTLS_MD_SHA256, out);
}

}  // namespace xrtc
