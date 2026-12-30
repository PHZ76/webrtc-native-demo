// certificate.c — 自签名 DTLS 证书与指纹实现。

#include "crypto/certificate.h"

#include <mbedtls/error.h>
#include <mbedtls/oid.h>
#include <mbedtls/x509_crt.h>

#include <psa/crypto.h>

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "platform/plat_time.h"
#include "util/log.h"

#define XRTC_CERT_SERIAL_LEN 20

static const char kCertSubject[] = "O=KVS-WebRTC-Client,CN=KVS-WebRTC-Client";

// 把毫秒 wall-clock 时间戳格式化成 mbedTLS x509 期望的 "YYYYMMDDHHMMSS"。
static bool format_rfc5280_time(uint64_t wall_ms, char *buf, size_t buf_len) {
    if (buf == NULL || buf_len < 15)
        return false;
    const time_t secs = (time_t)(wall_ms / 1000ULL);
    struct tm tm_buf;
#ifdef _WIN32
    if (gmtime_s(&tm_buf, &secs) != 0)
        return false;
#else
    if (gmtime_r(&secs, &tm_buf) == NULL)
        return false;
#endif
    return strftime(buf, buf_len, "%Y%m%d%H%M%S", &tm_buf) > 0;
}

// mbedTLS 4.x：密钥生成走 PSA；生成后拷贝为独立透明 PK 上下文，PSA key
// 随即销毁。
static bool generate_key_pair(bool generate_rsa, mbedtls_pk_context *key) {
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    // EXPORT 是 mbedtls_pk_copy_from_psa 的前提；SIGN 供 TLS 握手与自签名。
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_HASH |
                                       PSA_KEY_USAGE_VERIFY_HASH |
                                       PSA_KEY_USAGE_EXPORT);
    if (generate_rsa) {
        psa_set_key_type(&attr, PSA_KEY_TYPE_RSA_KEY_PAIR);
        psa_set_key_bits(&attr, XRTC_CERT_GENERATED_BITS);
        psa_set_key_algorithm(&attr,
                              PSA_ALG_RSA_PKCS1V15_SIGN(PSA_ALG_ANY_HASH));
    } else {
        psa_set_key_type(&attr,
                         PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
        psa_set_key_bits(&attr, 256);
        psa_set_key_algorithm(&attr,
                              PSA_ALG_DETERMINISTIC_ECDSA(PSA_ALG_ANY_HASH));
    }
    mbedtls_svc_key_id_t key_id = MBEDTLS_SVC_KEY_ID_INIT;
    if (psa_generate_key(&attr, &key_id) != PSA_SUCCESS)
        return false;
    const int ret = mbedtls_pk_copy_from_psa(key_id, key);
    psa_destroy_key(key_id);
    return ret == 0;
}

bool xrtc_cert_create(bool generate_rsa, mbedtls_x509_crt *cert,
                      mbedtls_pk_context *key) {
    if (cert == NULL || key == NULL)
        return false;

    bool ok = false;
    mbedtls_x509write_cert write_cert;
    mbedtls_x509write_crt_init(&write_cert);

    // 序列号：20 字节随机，清最高位保证 DER INTEGER 为正数。
    {
        uint8_t cert_sn[XRTC_CERT_SERIAL_LEN];
        if (psa_generate_random(cert_sn, sizeof(cert_sn)) != PSA_SUCCESS)
            goto cleanup;
        cert_sn[0] &= 0x7F;
        if (mbedtls_x509write_crt_set_serial_raw(&write_cert, cert_sn,
                                                 sizeof(cert_sn)) != 0)
            goto cleanup;
    }

    if (!generate_key_pair(generate_rsa, key)) {
        XRTC_LOGE("certificate: key generation failed");
        goto cleanup;
    }

    {
        char not_before[16];
        char not_after[16];
        const uint64_t now = xrtc_plat_time_wall_ms();
        const uint64_t after = now + (uint64_t)XRTC_CERT_GENERATED_DAYS * 24 *
                                     3600ULL * 1000ULL;
        if (!format_rfc5280_time(now, not_before, sizeof(not_before)) ||
            !format_rfc5280_time(after, not_after, sizeof(not_after)))
            goto cleanup;
        if (mbedtls_x509write_crt_set_validity(&write_cert, not_before,
                                               not_after) != 0 ||
            mbedtls_x509write_crt_set_subject_name(&write_cert,
                                                   kCertSubject) != 0 ||
            mbedtls_x509write_crt_set_issuer_name(&write_cert,
                                                  kCertSubject) != 0)
            goto cleanup;
        mbedtls_x509write_crt_set_version(&write_cert,
                                          MBEDTLS_X509_CRT_VERSION_3);
        mbedtls_x509write_crt_set_subject_key(&write_cert, key);
        mbedtls_x509write_crt_set_issuer_key(&write_cert, key);
        mbedtls_x509write_crt_set_md_alg(&write_cert, MBEDTLS_MD_SHA256);

        char cert_buf[XRTC_CERT_GENERATED_MAX_SIZE];
        memset(cert_buf, 0, sizeof(cert_buf));
        const int len = mbedtls_x509write_crt_der(
            &write_cert, (unsigned char *)cert_buf, sizeof(cert_buf));
        if (len < 0)
            goto cleanup;

        // mbedtls 从尾部向前写入，需按返回 len 计算实际起点。
        const unsigned char *der_start =
            (const unsigned char *)(cert_buf + sizeof(cert_buf) - len);
        if (mbedtls_x509_crt_parse_der(cert, der_start, (size_t)len) != 0)
            goto cleanup;
    }

    ok = true;

cleanup:
    mbedtls_x509write_crt_free(&write_cert);
    if (!ok)
        xrtc_cert_free(cert, key);
    return ok;
}

void xrtc_cert_free(mbedtls_x509_crt *cert, mbedtls_pk_context *key) {
    if (cert != NULL)
        mbedtls_x509_crt_free(cert);
    if (key != NULL)
        mbedtls_pk_free(key);
}

bool xrtc_cert_fingerprint_with_type(mbedtls_x509_crt *cert,
                                     mbedtls_md_type_t hash_type, char *out) {
    if (cert == NULL || out == NULL)
        return false;
    const mbedtls_md_info_t *md_info = mbedtls_md_info_from_type(hash_type);
    if (md_info == NULL)
        return false;
    uint8_t fp[MBEDTLS_MD_MAX_SIZE];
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
    if (!ok)
        return false;
    const size_t size = (size_t)mbedtls_md_get_size(md_info);
    char *p = out;
    for (size_t i = 0; i < size; ++i) {
        snprintf(p, 4, "%.2X:", fp[i]);
        p += 3;
    }
    *(p - 1) = '\0';
    return true;
}

bool xrtc_cert_fingerprint(mbedtls_x509_crt *cert, char *out) {
    return xrtc_cert_fingerprint_with_type(cert, MBEDTLS_MD_SHA256, out);
}
