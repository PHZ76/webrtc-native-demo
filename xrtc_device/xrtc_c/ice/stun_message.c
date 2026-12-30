// stun_message.c — RFC 5389 STUN 报文编解码实现。
//
// MESSAGE-INTEGRITY 与 FINGERPRINT 分别覆盖 RFC 5389 规定的不同消息截断
// 范围；HMAC-SHA1 走 mbedTLS 4.x PSA one-shot MAC（要求进程已
// psa_crypto_init()，xrtc_init() 已包含）。

#include "ice/stun_message.h"

#include <psa/crypto.h>

#include <string.h>

#include "util/crc32.h"
#include "util/io_buffer.h"
#include "util/log.h"
#include "util/random.h"

#define ATTR_HEADER_LEN 4
#define ATTR_ADDR_HDR_LEN 4 // family(2) + port(2)
#define IPV4_ADDR_LEN 4
#define IPV6_ADDR_LEN 16

static uint32_t round_up4(uint32_t v) { return (v + 3u) & ~3u; }

static void write_attr_header(uint8_t *p, uint16_t type, uint16_t length) {
    xrtc_write_u16be(p, type);
    xrtc_write_u16be(p + 2, length);
}

// mbedTLS 4.x：HMAC 走 PSA one-shot MAC（临时导入 key，用完即毁）。
static bool hmac_sha1(const uint8_t *key, uint32_t key_len,
                      const uint8_t *msg, uint32_t msg_len,
                      uint8_t out[XRTC_STUN_HMAC_VALUE_LEN]) {
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&attr, PSA_ALG_HMAC(PSA_ALG_SHA_1));
    mbedtls_svc_key_id_t key_id = MBEDTLS_SVC_KEY_ID_INIT;
    if (psa_import_key(&attr, key, key_len, &key_id) != PSA_SUCCESS) {
        return false;
    }
    size_t mac_len = 0;
    psa_status_t st = psa_mac_compute(key_id, PSA_ALG_HMAC(PSA_ALG_SHA_1),
                                      msg, msg_len, out,
                                      XRTC_STUN_HMAC_VALUE_LEN, &mac_len);
    psa_destroy_key(key_id);
    return st == PSA_SUCCESS && mac_len == XRTC_STUN_HMAC_VALUE_LEN;
}

static bool is_known_stun_attribute(uint16_t type) {
    switch (type) {
        case XRTC_STUN_ATTR_MAPPED_ADDRESS:
        case XRTC_STUN_ATTR_USERNAME:
        case XRTC_STUN_ATTR_MESSAGE_INTEGRITY:
        case XRTC_STUN_ATTR_ERROR_CODE:
        case XRTC_STUN_ATTR_XOR_MAPPED_ADDRESS:
        case XRTC_STUN_ATTR_PRIORITY:
        case XRTC_STUN_ATTR_USE_CANDIDATE:
        case XRTC_STUN_ATTR_FINGERPRINT:
        case XRTC_STUN_ATTR_ICE_CONTROLLED:
        case XRTC_STUN_ATTR_ICE_CONTROLLING:
            return true;
        default:
            return false;
    }
}

void xrtc_stun_xor_ip_address(XrtcStunIpAddress *addr,
                              const uint8_t *transaction_id) {
    if (addr == NULL) {
        return;
    }
    // port XOR magicCookie 高 16 位。
    const uint16_t cookie_hi = (uint16_t)((XRTC_STUN_MAGIC_COOKIE >> 16) & 0xFFFFu);
    addr->port = (uint16_t)(addr->port ^ cookie_hi);

    // address[0..3] XOR magicCookie。
    uint32_t v = xrtc_read_u32be(addr->address);
    v ^= XRTC_STUN_MAGIC_COOKIE;
    xrtc_write_u32be(addr->address, v);

    if (addr->family == XRTC_STUN_IP_V6 && transaction_id != NULL) {
        for (int i = 0; i < XRTC_STUN_TRANSACTION_ID_LEN; ++i) {
            addr->address[4 + i] ^= transaction_id[i];
        }
    }
}

void xrtc_stun_init(XrtcStunMessage *m, uint16_t type,
                    const uint8_t *transaction_id) {
    memset(m, 0, sizeof(*m));
    m->type = type;
    if (transaction_id != NULL) {
        memcpy(m->tid, transaction_id, XRTC_STUN_TRANSACTION_ID_LEN);
    } else {
        const uint64_t r0 = xrtc_random_u64();
        const uint64_t r1 = xrtc_random_u64();
        memcpy(m->tid, &r0, 8);
        memcpy(m->tid + 8, &r1, XRTC_STUN_TRANSACTION_ID_LEN - 8);
    }
}

static XrtcStunAttribute *append_attr(XrtcStunMessage *m, uint16_t type,
                                      XrtcStunAttrKind kind) {
    if (m->attr_count >= XRTC_STUN_MAX_ATTRIBUTE_COUNT) {
        return NULL;
    }
    XrtcStunAttribute *a = &m->attrs[m->attr_count++];
    memset(a, 0, sizeof(*a));
    a->type = type;
    a->kind = kind;
    return a;
}

bool xrtc_stun_add_address(XrtcStunMessage *m, uint16_t type,
                           const XrtcStunIpAddress *addr) {
    XrtcStunAttribute *a =
        append_attr(m, type, XRTC_STUN_ATTR_KIND_ADDRESS);
    if (a == NULL)
        return false;
    a->u.addr = *addr;
    return true;
}

bool xrtc_stun_add_username(XrtcStunMessage *m, const char *name,
                            uint16_t len) {
    if (len > XRTC_STUN_MAX_STRING_LEN)
        return false;
    XrtcStunAttribute *a =
        append_attr(m, XRTC_STUN_ATTR_USERNAME, XRTC_STUN_ATTR_KIND_USERNAME);
    if (a == NULL)
        return false;
    memcpy(a->u.username.text, name, len);
    a->u.username.len = len;
    return true;
}

bool xrtc_stun_add_priority(XrtcStunMessage *m, uint32_t priority) {
    XrtcStunAttribute *a =
        append_attr(m, XRTC_STUN_ATTR_PRIORITY, XRTC_STUN_ATTR_KIND_PRIORITY);
    if (a == NULL)
        return false;
    a->u.priority = priority;
    return true;
}

bool xrtc_stun_add_flag(XrtcStunMessage *m, uint16_t type) {
    return append_attr(m, type, XRTC_STUN_ATTR_KIND_FLAG) != NULL;
}

bool xrtc_stun_add_ice_control(XrtcStunMessage *m, uint16_t type,
                               uint64_t tie_breaker) {
    if (type != XRTC_STUN_ATTR_ICE_CONTROLLING &&
        type != XRTC_STUN_ATTR_ICE_CONTROLLED) {
        return false;
    }
    XrtcStunAttribute *a =
        append_attr(m, type, XRTC_STUN_ATTR_KIND_ICE_CONTROL);
    if (a == NULL)
        return false;
    a->u.tie_breaker = tie_breaker;
    return true;
}

bool xrtc_stun_add_error_code(XrtcStunMessage *m, uint16_t code,
                              const char *phrase, uint16_t phrase_len) {
    if (phrase_len > XRTC_STUN_MAX_STRING_LEN)
        return false;
    XrtcStunAttribute *a = append_attr(m, XRTC_STUN_ATTR_ERROR_CODE,
                                       XRTC_STUN_ATTR_KIND_ERROR_CODE);
    if (a == NULL)
        return false;
    a->u.error_code.code = code;
    memcpy(a->u.error_code.phrase, phrase, phrase_len);
    a->u.error_code.phrase_len = phrase_len;
    return true;
}

const XrtcStunAttribute *xrtc_stun_get_attribute(const XrtcStunMessage *m,
                                                 uint16_t type) {
    for (uint32_t i = 0; i < m->attr_count; ++i) {
        if (m->attrs[i].type == type) {
            return &m->attrs[i];
        }
    }
    return NULL;
}

// ---- Serialize 子步骤 ----

// 属性在 wire 上的总长度（含 4 字节属性头与 4 字节对齐填充）。
static uint32_t attr_wire_length(const XrtcStunAttribute *a) {
    uint32_t len = ATTR_HEADER_LEN;
    switch (a->kind) {
        case XRTC_STUN_ATTR_KIND_FLAG:
            break;
        case XRTC_STUN_ATTR_KIND_USERNAME:
            len += round_up4(a->u.username.len);
            break;
        case XRTC_STUN_ATTR_KIND_PRIORITY:
            len += 4;
            break;
        case XRTC_STUN_ATTR_KIND_ICE_CONTROL:
            len += 8;
            break;
        case XRTC_STUN_ATTR_KIND_ADDRESS:
            len += ATTR_ADDR_HDR_LEN +
                (a->u.addr.family == XRTC_STUN_IP_V4 ? IPV4_ADDR_LEN
                                                     : IPV6_ADDR_LEN);
            break;
        case XRTC_STUN_ATTR_KIND_ERROR_CODE:
            len += 4 + round_up4(a->u.error_code.phrase_len);
            break;
    }
    return len;
}

// 写入单个属性，返回写入后的指针。
static uint8_t *write_attribute(const XrtcStunMessage *m,
                                const XrtcStunAttribute *a, uint8_t *p) {
    uint8_t *attr_start = p;
    switch (a->kind) {
        case XRTC_STUN_ATTR_KIND_FLAG:
            write_attr_header(attr_start, a->type, 0);
            p += ATTR_HEADER_LEN;
            break;
        case XRTC_STUN_ATTR_KIND_USERNAME: {
            const uint16_t raw_len = a->u.username.len;
            const uint32_t padded = round_up4(raw_len);
            write_attr_header(attr_start, a->type, raw_len);
            memset(attr_start + ATTR_HEADER_LEN, 0, padded);
            memcpy(attr_start + ATTR_HEADER_LEN, a->u.username.text, raw_len);
            p += ATTR_HEADER_LEN + padded;
            break;
        }
        case XRTC_STUN_ATTR_KIND_PRIORITY:
            write_attr_header(attr_start, a->type, 4);
            xrtc_write_u32be(attr_start + ATTR_HEADER_LEN, a->u.priority);
            p += ATTR_HEADER_LEN + 4;
            break;
        case XRTC_STUN_ATTR_KIND_ICE_CONTROL:
            write_attr_header(attr_start, a->type, 8);
            xrtc_write_u64be(attr_start + ATTR_HEADER_LEN, a->u.tie_breaker);
            p += ATTR_HEADER_LEN + 8;
            break;
        case XRTC_STUN_ATTR_KIND_ADDRESS: {
            const uint32_t addr_len =
                a->u.addr.family == XRTC_STUN_IP_V4 ? IPV4_ADDR_LEN
                                                    : IPV6_ADDR_LEN;
            const uint16_t value_len =
                (uint16_t)(ATTR_ADDR_HDR_LEN + addr_len);
            write_attr_header(attr_start, a->type, value_len);
            uint8_t *q = attr_start + ATTR_HEADER_LEN;
            q[0] = 0;
            q[1] = (uint8_t)a->u.addr.family;
            XrtcStunIpAddress out_addr = a->u.addr;
            if (a->type == XRTC_STUN_ATTR_XOR_MAPPED_ADDRESS) {
                xrtc_stun_xor_ip_address(&out_addr, m->tid);
            }
            xrtc_write_u16be(q + 2, out_addr.port);
            memcpy(q + 4, out_addr.address, addr_len);
            p += ATTR_HEADER_LEN + value_len;
            break;
        }
        case XRTC_STUN_ATTR_KIND_ERROR_CODE: {
            const uint32_t padded = round_up4(a->u.error_code.phrase_len);
            const uint16_t value_len =
                (uint16_t)(4 + a->u.error_code.phrase_len);
            write_attr_header(attr_start, a->type, value_len);
            uint8_t *q = attr_start + ATTR_HEADER_LEN;
            q[0] = 0;
            q[1] = 0;
            q[2] = (uint8_t)(a->u.error_code.code / 100);
            q[3] = (uint8_t)(a->u.error_code.code % 100);
            memset(q + 4, 0, padded);
            memcpy(q + 4, a->u.error_code.phrase, a->u.error_code.phrase_len);
            p += ATTR_HEADER_LEN + 4 + padded;
            break;
        }
    }
    return p;
}

// 追加 MESSAGE-INTEGRITY 属性并回填消息长度，返回写入后的指针。
static bool write_message_integrity(const uint8_t *password,
                                    uint32_t password_len,
                                    uint8_t *buffer, uint8_t *p,
                                    uint8_t **out_end) {
    uint8_t *attr_start = p;
    write_attr_header(attr_start, XRTC_STUN_ATTR_MESSAGE_INTEGRITY,
                      XRTC_STUN_HMAC_VALUE_LEN);
    // 回填 length（含 MI，不含 STUN 头部 20 字节）。
    xrtc_write_u16be(buffer + 2,
                     (uint16_t)((attr_start + ATTR_HEADER_LEN +
                                 XRTC_STUN_HMAC_VALUE_LEN) -
                                buffer - XRTC_STUN_HEADER_LEN));
    // 计算 HMAC：覆盖 [buffer, attr_start)。
    if (!hmac_sha1(password, password_len, buffer,
                   (uint32_t)(attr_start - buffer),
                   attr_start + ATTR_HEADER_LEN)) {
        return false;
    }
    *out_end = attr_start + ATTR_HEADER_LEN + XRTC_STUN_HMAC_VALUE_LEN;
    return true;
}

// 追加 FINGERPRINT 属性并回填消息长度，返回写入后的指针。
static uint8_t *write_fingerprint(uint8_t *buffer, uint8_t *p) {
    uint8_t *attr_start = p;
    write_attr_header(attr_start, XRTC_STUN_ATTR_FINGERPRINT, 4);
    xrtc_write_u16be(buffer + 2,
                     (uint16_t)((attr_start + ATTR_HEADER_LEN + 4) - buffer -
                                XRTC_STUN_HEADER_LEN));
    const uint32_t crc = xrtc_crc32(buffer, (uint32_t)(attr_start - buffer)) ^
                         XRTC_STUN_FINGERPRINT_XOR;
    xrtc_write_u32be(attr_start + ATTR_HEADER_LEN, crc);
    return attr_start + ATTR_HEADER_LEN + 4;
}

bool xrtc_stun_serialize(const XrtcStunMessage *m,
                         const uint8_t *password, uint32_t password_len,
                         bool generate_message_integrity,
                         bool generate_fingerprint,
                         uint8_t *buffer, uint32_t *size) {
    if (size == NULL) {
        return false;
    }
    if (generate_message_integrity && password == NULL) {
        return false;
    }

    // Pass 1：不写入，仅计算总长度。
    uint32_t total = XRTC_STUN_HEADER_LEN;
    for (uint32_t i = 0; i < m->attr_count; ++i) {
        total += attr_wire_length(&m->attrs[i]);
    }
    if (generate_message_integrity) {
        total += ATTR_HEADER_LEN + XRTC_STUN_HMAC_VALUE_LEN;
    }
    if (generate_fingerprint) {
        total += ATTR_HEADER_LEN + 4;
    }

    if (buffer == NULL) {
        *size = total;
        return true;
    }
    if (*size < total) {
        return false;
    }

    // Pass 2：写入。
    uint8_t *p = buffer;
    xrtc_write_u16be(p, m->type);
    xrtc_write_u16be(p + 2, 0); // length 占位，最后回填。
    xrtc_write_u32be(p + 4, XRTC_STUN_MAGIC_COOKIE);
    memcpy(p + 8, m->tid, XRTC_STUN_TRANSACTION_ID_LEN);
    p += XRTC_STUN_HEADER_LEN;

    for (uint32_t i = 0; i < m->attr_count; ++i) {
        p = write_attribute(m, &m->attrs[i], p);
    }
    // MI/FP 各自回填消息长度（含自身）；两者都没有时在此统一回填。
    if (generate_message_integrity) {
        if (!write_message_integrity(password, password_len, buffer, p, &p)) {
            return false;
        }
    }
    if (generate_fingerprint) {
        p = write_fingerprint(buffer, p);
    }
    if (!generate_message_integrity && !generate_fingerprint) {
        xrtc_write_u16be(buffer + 2,
                         (uint16_t)(p - buffer - XRTC_STUN_HEADER_LEN));
    }

    *size = (uint32_t)(p - buffer);
    return *size == total;
}

// ---- Deserialize 子步骤 ----

// 校验 MESSAGE-INTEGRITY（attr_start 指向属性头）；
// password 为 NULL 时跳过校验视为通过。
static bool verify_message_integrity(const uint8_t *buffer,
                                     const uint8_t *attr_start,
                                     const uint8_t *password,
                                     uint32_t password_len) {
    if (password == NULL) {
        return true;
    }
    // 校验 HMAC：覆盖 [buffer, attr_start)，
    // 但需先把头部 length 字段改为"含本属性末尾"的长度。
    const uint16_t mi_length = (uint16_t)(
        (attr_start + ATTR_HEADER_LEN + XRTC_STUN_HMAC_VALUE_LEN) - buffer -
        XRTC_STUN_HEADER_LEN);
    // 拷贝一份做校验（不修改入参 buffer）。
    uint32_t tmp_len = (uint32_t)(attr_start - buffer);
    uint8_t tmp[2048];
    if (tmp_len > sizeof(tmp)) {
        XRTC_LOGW("stun: verify MI buffer too large %u", tmp_len);
        return false;
    }
    memcpy(tmp, buffer, tmp_len);
    xrtc_write_u16be(tmp + 2, mi_length);
    uint8_t digest[XRTC_STUN_HMAC_VALUE_LEN];
    if (!hmac_sha1(password, password_len, tmp, tmp_len, digest)) {
        return false;
    }
    if (memcmp(digest, attr_start + ATTR_HEADER_LEN,
               XRTC_STUN_HMAC_VALUE_LEN) != 0) {
        XRTC_LOGW("stun: message-integrity mismatch");
        return false;
    }
    return true;
}

// 校验 FINGERPRINT：CRC32 覆盖 attr_start 之前的全部字节。
static bool verify_fingerprint(const uint8_t *buffer,
                               const uint8_t *attr_start,
                               uint32_t expected) {
    const uint32_t crc =
        xrtc_crc32(buffer, (uint32_t)(attr_start - buffer)) ^
        XRTC_STUN_FINGERPRINT_XOR;
    if (crc != expected) {
        XRTC_LOGW("stun: fingerprint mismatch want=0x%08X got=0x%08X",
                  expected, crc);
        return false;
    }
    return true;
}

// 解析单个数据属性并追加到消息；未知属性静默丢弃。格式畸形时返回 false。
static bool parse_data_attribute(XrtcStunMessage *m, uint16_t type,
                                 const uint8_t *val, uint16_t len) {
    switch (type) {
        case XRTC_STUN_ATTR_MAPPED_ADDRESS:
        case XRTC_STUN_ATTR_XOR_MAPPED_ADDRESS: {
            if (len < ATTR_ADDR_HDR_LEN)
                return false;
            XrtcStunIpAddress addr;
            memset(&addr, 0, sizeof(addr));
            addr.family = (XrtcStunIpFamily)val[1];
            addr.port = xrtc_read_u16be(val + 2);
            const uint32_t addr_bytes =
                addr.family == XRTC_STUN_IP_V4 ? IPV4_ADDR_LEN : IPV6_ADDR_LEN;
            if (len != ATTR_ADDR_HDR_LEN + addr_bytes)
                return false;
            memcpy(addr.address, val + 4, addr_bytes);
            if (type == XRTC_STUN_ATTR_XOR_MAPPED_ADDRESS) {
                xrtc_stun_xor_ip_address(&addr, m->tid);
            }
            return xrtc_stun_add_address(m, type, &addr);
        }
        case XRTC_STUN_ATTR_USERNAME:
            return xrtc_stun_add_username(m, (const char *)val, len);
        case XRTC_STUN_ATTR_PRIORITY: {
            if (len != 4)
                return false;
            return xrtc_stun_add_priority(m, xrtc_read_u32be(val));
        }
        case XRTC_STUN_ATTR_USE_CANDIDATE: {
            if (len != 0)
                return false;
            return xrtc_stun_add_flag(m, type);
        }
        case XRTC_STUN_ATTR_ICE_CONTROLLING:
        case XRTC_STUN_ATTR_ICE_CONTROLLED: {
            if (len != 8)
                return false;
            return xrtc_stun_add_ice_control(m, type, xrtc_read_u64be(val));
        }
        case XRTC_STUN_ATTR_ERROR_CODE: {
            if (len < 4)
                return false;
            const uint16_t code = (uint16_t)(val[2] * 100 + val[3]);
            return xrtc_stun_add_error_code(m, code, (const char *)(val + 4),
                                            (uint16_t)(len - 4));
        }
        default:
            // 未知属性按 RFC 5389 静默丢弃。
            return true;
    }
}

bool xrtc_stun_deserialize(XrtcStunMessage *out,
                           const uint8_t *buffer, uint32_t buffer_len,
                           const uint8_t *password, uint32_t password_len) {
    if (buffer == NULL || buffer_len < XRTC_STUN_HEADER_LEN) {
        XRTC_LOGW("stun: too short %u", buffer_len);
        return false;
    }
    const uint16_t msg_type = xrtc_read_u16be(buffer);
    const uint16_t msg_len = xrtc_read_u16be(buffer + 2);
    const uint32_t cookie = xrtc_read_u32be(buffer + 4);
    if (cookie != XRTC_STUN_MAGIC_COOKIE) {
        XRTC_LOGW("stun: magic cookie mismatch 0x%08X", cookie);
        return false;
    }
    if (buffer_len < (uint32_t)msg_len + XRTC_STUN_HEADER_LEN) {
        XRTC_LOGW("stun: truncated buffer_len=%u msg_len=%u", buffer_len,
                  msg_len);
        return false;
    }
    // RFC 5389：message length 必须 4 字节对齐，否则属性格式必然畸形。
    if ((msg_len & 0x3u) != 0) {
        XRTC_LOGW("stun: msg_len %u not 4-byte aligned", msg_len);
        return false;
    }

    memset(out, 0, sizeof(*out));
    out->type = msg_type;
    memcpy(out->tid, buffer + 8, XRTC_STUN_TRANSACTION_ID_LEN);

    const uint8_t *p = buffer + XRTC_STUN_HEADER_LEN;
    const uint8_t *end = p + msg_len;
    bool mi_seen = false;
    bool fp_seen = false;

    while (p + ATTR_HEADER_LEN <= end) {
        const uint16_t a_type = xrtc_read_u16be(p);
        const uint16_t a_len = xrtc_read_u16be(p + 2);
        const uint16_t padded = (uint16_t)round_up4(a_len);
        const uint8_t *a_val = p + ATTR_HEADER_LEN;
        if (a_val + padded > end) {
            XRTC_LOGW("stun: attr 0x%04X len=%u exceeds buffer", a_type,
                      a_len);
            return false;
        }

        // FINGERPRINT 后拒绝任何属性；MI 后拒绝已知的非 FP 属性，未知属性静默丢弃。
        if (fp_seen) {
            XRTC_LOGW("stun: attr 0x%04X after FINGERPRINT", a_type);
            return false;
        }
        const bool known_attr = is_known_stun_attribute(a_type);
        if (mi_seen && known_attr && a_type != XRTC_STUN_ATTR_FINGERPRINT) {
            XRTC_LOGW("stun: attr 0x%04X after MI (expected FP)", a_type);
            return false;
        }

        if (a_type == XRTC_STUN_ATTR_MESSAGE_INTEGRITY) {
            if (a_len != XRTC_STUN_HMAC_VALUE_LEN)
                return false;
            if (!verify_message_integrity(buffer, p, password, password_len)) {
                return false;
            }
            mi_seen = true;
        } else if (a_type == XRTC_STUN_ATTR_FINGERPRINT) {
            if (a_len != 4)
                return false;
            if (!verify_fingerprint(buffer, p, xrtc_read_u32be(a_val))) {
                return false;
            }
            fp_seen = true;
        } else if (!parse_data_attribute(out, a_type, a_val, a_len)) {
            return false;
        }
        p = a_val + padded;
    }
    if (p != end) {
        // 属性区消费完后仍剩 1–3 字节：不符合 STUN 属性格式，拒绝。
        XRTC_LOGW("stun: trailing bytes after attributes");
        return false;
    }
    return true;
}
