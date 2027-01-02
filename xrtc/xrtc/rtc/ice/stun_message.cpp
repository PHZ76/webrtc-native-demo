// STUN wire 编解码实现；整数仅在 wire 边界转换字节序，MESSAGE-INTEGRITY 与
// FINGERPRINT 分别覆盖 RFC 5389 规定的不同消息截断范围。

#include "rtc/ice/stun_message.h"

#include <psa/crypto.h>

#include <algorithm>
#include <cstring>
#include <span>

#include "net/io_buffer.h"
#include "net/crc32.h"
#include "net/logger.h"
#include "net/random_utils.h"

namespace xrtc {

namespace {

constexpr std::uint16_t kAttrHeaderLen   = 4;
constexpr std::uint16_t kAttrAddrHdrLen  = 4;  // family(2) + port(2)
constexpr std::uint32_t kIPv4AddrLen     = 4;
constexpr std::uint32_t kIPv6AddrLen     = 16;

inline std::uint32_t RoundUp4(std::uint32_t v) { return (v + 3u) & ~3u; }

inline void WriteAttrHeader(std::uint8_t* p,
                            StunAttributeType type,
                            std::uint16_t length) {
    WriteU16Be(p,     static_cast<std::uint16_t>(type));
    WriteU16Be(p + 2, length);
}

inline std::array<std::uint8_t, kStunHmacValueLen> HmacSha1(
        const std::uint8_t* key, std::uint32_t key_len,
        const std::uint8_t* msg, std::uint32_t msg_len) {
    std::array<std::uint8_t, kStunHmacValueLen> out{};
    // mbedTLS 4.x：HMAC 走 PSA one-shot MAC（临时导入 key，用完即毁）。
    // 要求进程已 psa_crypto_init()（xrtc::Library::Init 已包含）。
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&attr, PSA_ALG_HMAC(PSA_ALG_SHA_1));
    mbedtls_svc_key_id_t key_id = MBEDTLS_SVC_KEY_ID_INIT;
    if (psa_import_key(&attr, key, key_len, &key_id) != PSA_SUCCESS) {
        return out;
    }
    std::size_t mac_len = 0;
    psa_mac_compute(key_id, PSA_ALG_HMAC(PSA_ALG_SHA_1),
                    msg, msg_len, out.data(), out.size(), &mac_len);
    psa_destroy_key(key_id);
    return out;
}

bool IsKnownStunAttribute(std::uint16_t type) {
    switch (static_cast<StunAttributeType>(type)) {
        case StunAttributeType::kMappedAddress:
        case StunAttributeType::kUsername:
        case StunAttributeType::kMessageIntegrity:
        case StunAttributeType::kErrorCode:
        case StunAttributeType::kXorMappedAddress:
        case StunAttributeType::kPriority:
        case StunAttributeType::kUseCandidate:
        case StunAttributeType::kFingerprint:
        case StunAttributeType::kIceControlled:
        case StunAttributeType::kIceControlling:
            return true;
        default:
            return false;
    }
}

}  // namespace

void StunXorIpAddress(StunIpAddress* addr,
                      const std::uint8_t transaction_id[kStunTransactionIdLen]) {
    if (addr == nullptr) {
        return;
    }
    // port XOR magicCookie 高 16 位。
    const std::uint16_t cookie_hi = static_cast<std::uint16_t>(
        (kStunMagicCookie >> 16) & 0xFFFFu);
    addr->port = addr->port ^ cookie_hi;

    // address[0..3] XOR magicCookie。
    std::uint32_t v = ReadU32Be(addr->address.data());
    v ^= kStunMagicCookie;
    WriteU32Be(addr->address.data(), v);

    if (addr->family == StunIpFamily::kIPv6 && transaction_id != nullptr) {
        for (std::size_t i = 0; i < kStunTransactionIdLen; ++i) {
            addr->address[4 + i] ^= transaction_id[i];
        }
    }
}

std::unique_ptr<StunMessage> StunMessage::Create(
        StunMessageType type,
        const std::uint8_t* transaction_id) {
    auto m = std::make_unique<StunMessage>();
    m->type_ = type;
    if (transaction_id != nullptr) {
        std::memcpy(m->tid_.data(), transaction_id, kStunTransactionIdLen);
    } else {
        const std::uint64_t r0 = RandomU64();
        const std::uint64_t r1 = RandomU64();
        std::memcpy(m->tid_.data(), &r0, 8);
        std::memcpy(m->tid_.data() + 8, &r1, kStunTransactionIdLen - 8);
    }
    return m;
}

bool StunMessage::AddAddress(StunAttributeType type, const StunIpAddress& addr) {
    if (attrs_.size() >= kStunMaxAttributeCount) {
        return false;
    }
    attrs_.push_back(StunAttribute{type, StunAttrAddress{addr}});
    return true;
}

bool StunMessage::AddUsername(std::string name) {
    if (attrs_.size() >= kStunMaxAttributeCount) {
        return false;
    }
    attrs_.push_back(StunAttribute{StunAttributeType::kUsername,
                                   StunAttrUsername{std::move(name)}});
    return true;
}

bool StunMessage::AddPriority(std::uint32_t priority) {
    if (attrs_.size() >= kStunMaxAttributeCount) {
        return false;
    }
    attrs_.push_back(StunAttribute{StunAttributeType::kPriority,
                                   StunAttrPriority{priority}});
    return true;
}

bool StunMessage::AddFlag(StunAttributeType type) {
    if (attrs_.size() >= kStunMaxAttributeCount) {
        return false;
    }
    attrs_.push_back(StunAttribute{type, StunAttrFlag{}});
    return true;
}

bool StunMessage::AddIceControl(StunAttributeType type, std::uint64_t tie_breaker) {
    if (attrs_.size() >= kStunMaxAttributeCount) {
        return false;
    }
    if (type != StunAttributeType::kIceControlling &&
        type != StunAttributeType::kIceControlled) {
        return false;
    }
    attrs_.push_back(StunAttribute{type, StunAttrIceControl{tie_breaker}});
    return true;
}

bool StunMessage::AddErrorCode(std::uint16_t code, std::string phrase) {
    if (attrs_.size() >= kStunMaxAttributeCount) {
        return false;
    }
    attrs_.push_back(StunAttribute{StunAttributeType::kErrorCode,
                                   StunAttrErrorCode{code, std::move(phrase)}});
    return true;
}

const StunAttribute* StunMessage::GetAttribute(StunAttributeType type) const {
    for (const auto& a : attrs_) {
        if (a.type == type) {
            return &a;
        }
    }
    return nullptr;
}

bool StunMessage::Serialize(const std::uint8_t* password,
                            std::uint32_t password_len,
                            bool generate_message_integrity,
                            bool generate_fingerprint,
                            std::uint8_t* buffer,
                            std::uint32_t* size) const {
    if (size == nullptr) {
        return false;
    }
    if (generate_message_integrity && password == nullptr) {
        return false;
    }

    // Pass 1：不写入，仅计算总长度。
    std::uint32_t total = static_cast<std::uint32_t>(kStunHeaderLen);
    for (const auto& a : attrs_) {
        total += AttributeWireLength(a);
    }
    if (generate_message_integrity) {
        total += kAttrHeaderLen + kStunHmacValueLen;
    }
    if (generate_fingerprint) {
        total += kAttrHeaderLen + 4;
    }

    if (buffer == nullptr) {
        *size = total;
        return true;
    }
    if (*size < total) {
        return false;
    }

    // Pass 2：写入。
    std::uint8_t* p = buffer;
    WriteU16Be(p, static_cast<std::uint16_t>(type_));
    WriteU16Be(p + 2, 0);  // length 占位，最后回填。
    WriteU32Be(p + 4, kStunMagicCookie);
    std::memcpy(p + 8, tid_.data(), kStunTransactionIdLen);
    p += kStunHeaderLen;

    for (const auto& a : attrs_) {
        p = WriteAttribute(a, p);
    }
    // MI/FP 各自回填消息长度（含自身）；两者都没有时在此统一回填。
    if (generate_message_integrity) {
        p = WriteMessageIntegrity(password, password_len, buffer, p);
    }
    if (generate_fingerprint) {
        p = WriteFingerprint(buffer, p);
    }
    if (!generate_message_integrity && !generate_fingerprint) {
        WriteU16Be(buffer + 2,
                   static_cast<std::uint16_t>(p - buffer - kStunHeaderLen));
    }

    *size = static_cast<std::uint32_t>(p - buffer);
    return *size == total;
}

std::uint32_t StunMessage::AttributeWireLength(const StunAttribute& attr) {
    std::uint32_t len = kAttrHeaderLen;
    std::visit([&](const auto& v) {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, StunAttrFlag>) {
            // 仅 header。
        } else if constexpr (std::is_same_v<T, StunAttrUsername>) {
            len += RoundUp4(static_cast<std::uint32_t>(v.name.size()));
        } else if constexpr (std::is_same_v<T, StunAttrPriority>) {
            len += 4;
        } else if constexpr (std::is_same_v<T, StunAttrIceControl>) {
            len += 8;
        } else if constexpr (std::is_same_v<T, StunAttrAddress>) {
            len += kAttrAddrHdrLen +
                (v.addr.family == StunIpFamily::kIPv4 ? kIPv4AddrLen : kIPv6AddrLen);
        } else if constexpr (std::is_same_v<T, StunAttrErrorCode>) {
            len += 4 + RoundUp4(static_cast<std::uint32_t>(v.phrase.size()));
        }
    }, attr.value);
    return len;
}

std::uint8_t* StunMessage::WriteAttribute(const StunAttribute& attr,
                                          std::uint8_t* p) const {
    std::uint8_t* attr_start = p;
    std::visit([&](const auto& v) {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, StunAttrFlag>) {
            WriteAttrHeader(attr_start, attr.type, 0);
            p += kAttrHeaderLen;
        } else if constexpr (std::is_same_v<T, StunAttrUsername>) {
            const auto raw_len = static_cast<std::uint16_t>(v.name.size());
            const std::uint32_t padded = RoundUp4(raw_len);
            WriteAttrHeader(attr_start, attr.type, raw_len);
            std::memset(attr_start + kAttrHeaderLen, 0, padded);
            std::memcpy(attr_start + kAttrHeaderLen, v.name.data(), raw_len);
            p += kAttrHeaderLen + padded;
        } else if constexpr (std::is_same_v<T, StunAttrPriority>) {
            WriteAttrHeader(attr_start, attr.type, 4);
            WriteU32Be(attr_start + kAttrHeaderLen, v.priority);
            p += kAttrHeaderLen + 4;
        } else if constexpr (std::is_same_v<T, StunAttrIceControl>) {
            WriteAttrHeader(attr_start, attr.type, 8);
            WriteU64Be(attr_start + kAttrHeaderLen, v.tie_breaker);
            p += kAttrHeaderLen + 8;
        } else if constexpr (std::is_same_v<T, StunAttrAddress>) {
            const std::uint32_t addr_len =
                v.addr.family == StunIpFamily::kIPv4 ? kIPv4AddrLen : kIPv6AddrLen;
            const std::uint16_t value_len =
                static_cast<std::uint16_t>(kAttrAddrHdrLen + addr_len);
            WriteAttrHeader(attr_start, attr.type, value_len);
            std::uint8_t* q = attr_start + kAttrHeaderLen;
            q[0] = 0;
            q[1] = static_cast<std::uint8_t>(v.addr.family);
            StunIpAddress out_addr = v.addr;
            if (attr.type == StunAttributeType::kXorMappedAddress) {
                StunXorIpAddress(&out_addr, tid_.data());
            }
            WriteU16Be(q + 2, out_addr.port);
            std::memcpy(q + 4, out_addr.address.data(), addr_len);
            p += kAttrHeaderLen + value_len;
        } else if constexpr (std::is_same_v<T, StunAttrErrorCode>) {
            const std::uint32_t padded =
                RoundUp4(static_cast<std::uint32_t>(v.phrase.size()));
            const std::uint16_t value_len =
                static_cast<std::uint16_t>(4 + v.phrase.size());
            WriteAttrHeader(attr_start, attr.type, value_len);
            std::uint8_t* q = attr_start + kAttrHeaderLen;
            q[0] = 0;
            q[1] = 0;
            q[2] = static_cast<std::uint8_t>(v.code / 100);
            q[3] = static_cast<std::uint8_t>(v.code % 100);
            std::memset(q + 4, 0, padded);
            std::memcpy(q + 4, v.phrase.data(), v.phrase.size());
            p += kAttrHeaderLen + 4 + padded;
        }
    }, attr.value);
    return p;
}

std::uint8_t* StunMessage::WriteMessageIntegrity(
        const std::uint8_t* password, std::uint32_t password_len,
        std::uint8_t* buffer, std::uint8_t* p) const {
    std::uint8_t* attr_start = p;
    WriteAttrHeader(attr_start, StunAttributeType::kMessageIntegrity,
                    kStunHmacValueLen);
    // 回填 length（含 MI，不含 STUN 头部 20 字节）。
    WriteU16Be(buffer + 2, static_cast<std::uint16_t>(
        (attr_start + kAttrHeaderLen + kStunHmacValueLen) - buffer
        - kStunHeaderLen));
    // 计算 HMAC：覆盖 [buffer, attr_start)。
    auto digest = HmacSha1(password, password_len, buffer,
                           static_cast<std::uint32_t>(attr_start - buffer));
    std::memcpy(attr_start + kAttrHeaderLen, digest.data(), digest.size());
    return attr_start + kAttrHeaderLen + kStunHmacValueLen;
}

std::uint8_t* StunMessage::WriteFingerprint(std::uint8_t* buffer,
                                            std::uint8_t* p) {
    std::uint8_t* attr_start = p;
    WriteAttrHeader(attr_start, StunAttributeType::kFingerprint, 4);
    WriteU16Be(buffer + 2, static_cast<std::uint16_t>(
        (attr_start + kAttrHeaderLen + 4) - buffer - kStunHeaderLen));
    const std::uint32_t crc = Crc32(std::span<const std::uint8_t>(
        buffer, static_cast<std::size_t>(attr_start - buffer)))
        ^ kStunFingerprintXor;
    WriteU32Be(attr_start + kAttrHeaderLen, crc);
    return attr_start + kAttrHeaderLen + 4;
}

std::unique_ptr<StunMessage> StunMessage::Deserialize(
        const std::uint8_t* buffer,
        std::uint32_t buffer_len,
        const std::uint8_t* password,
        std::uint32_t password_len) {
    if (buffer == nullptr || buffer_len < kStunHeaderLen) {
        XRTC_LOGW("stun: too short %u", buffer_len);
        return nullptr;
    }
    const std::uint16_t msg_type = ReadU16Be(buffer);
    const std::uint16_t msg_len  = ReadU16Be(buffer + 2);
    const std::uint32_t cookie   = ReadU32Be(buffer + 4);
    if (cookie != kStunMagicCookie) {
        XRTC_LOGW("stun: magic cookie mismatch 0x%08X", cookie);
        return nullptr;
    }
    if (buffer_len < static_cast<std::uint32_t>(msg_len) + kStunHeaderLen) {
        XRTC_LOGW("stun: truncated buffer_len=%u msg_len=%u", buffer_len, msg_len);
        return nullptr;
    }
    // RFC 5389：message length 必须 4 字节对齐，否则属性格式必然畸形。
    if ((msg_len & 0x3u) != 0) {
        XRTC_LOGW("stun: msg_len %u not 4-byte aligned", msg_len);
        return nullptr;
    }

    auto msg = std::make_unique<StunMessage>();
    msg->type_ = static_cast<StunMessageType>(msg_type);
    std::memcpy(msg->tid_.data(), buffer + 8, kStunTransactionIdLen);

    const std::uint8_t* p   = buffer + kStunHeaderLen;
    const std::uint8_t* end = p + msg_len;
    bool mi_seen = false;
    bool fp_seen = false;

    while (p + kAttrHeaderLen <= end) {
        const std::uint16_t a_type = ReadU16Be(p);
        const std::uint16_t a_len  = ReadU16Be(p + 2);
        const std::uint16_t padded = static_cast<std::uint16_t>(RoundUp4(a_len));
        const std::uint8_t* a_val  = p + kAttrHeaderLen;
        if (a_val + padded > end) {
            XRTC_LOGW("stun: attr 0x%04X len=%u exceeds buffer", a_type, a_len);
            return nullptr;
        }

        // 与 KVS 对齐：FINGERPRINT 后拒绝任何属性；MI 后只拒绝已知的非 FP 属性，未知属性静默丢弃。
        if (fp_seen) {
            XRTC_LOGW("stun: attr 0x%04X after FINGERPRINT", a_type);
            return nullptr;
        }
        const bool known_attr = IsKnownStunAttribute(a_type);
        if (mi_seen && known_attr &&
            static_cast<StunAttributeType>(a_type) != StunAttributeType::kFingerprint) {
            XRTC_LOGW("stun: attr 0x%04X after MI (expected FP)", a_type);
            return nullptr;
        }

        const auto t = static_cast<StunAttributeType>(a_type);
        if (t == StunAttributeType::kMessageIntegrity) {
            if (a_len != kStunHmacValueLen) return nullptr;
            if (!VerifyMessageIntegrity(buffer, p, password, password_len)) {
                return nullptr;
            }
            mi_seen = true;
        } else if (t == StunAttributeType::kFingerprint) {
            if (a_len != 4) return nullptr;
            if (!VerifyFingerprint(buffer, p, ReadU32Be(a_val))) {
                return nullptr;
            }
            fp_seen = true;
        } else if (!msg->ParseDataAttribute(t, a_val, a_len)) {
            return nullptr;
        }
        p = a_val + padded;
    }
    if (p != end) {
        // 属性区消费完后仍剩 1–3 字节：不符合 STUN 属性格式，拒绝。
        XRTC_LOGW("stun: %td trailing bytes after attributes", end - p);
        return nullptr;
    }
    if (password != nullptr && !mi_seen) {
        XRTC_LOGW("stun: missing required MESSAGE-INTEGRITY");
        return nullptr;
    }
    return msg;
}

bool StunMessage::ParseDataAttribute(StunAttributeType type,
                                     const std::uint8_t* val,
                                     std::uint16_t len) {
    switch (type) {
        case StunAttributeType::kMappedAddress:
        case StunAttributeType::kXorMappedAddress: {
            if (len < kAttrAddrHdrLen) return false;
            StunIpAddress addr{};
            addr.family = static_cast<StunIpFamily>(val[1]);
            addr.port   = ReadU16Be(val + 2);
            const std::uint32_t addr_bytes =
                addr.family == StunIpFamily::kIPv4 ? kIPv4AddrLen : kIPv6AddrLen;
            if (len != kAttrAddrHdrLen + addr_bytes) return false;
            std::memcpy(addr.address.data(), val + 4, addr_bytes);
            if (type == StunAttributeType::kXorMappedAddress) {
                StunXorIpAddress(&addr, tid_.data());
            }
            attrs_.push_back(StunAttribute{type, StunAttrAddress{addr}});
            break;
        }
        case StunAttributeType::kUsername: {
            std::string name(reinterpret_cast<const char*>(val), len);
            attrs_.push_back(StunAttribute{
                type, StunAttrUsername{std::move(name)}});
            break;
        }
        case StunAttributeType::kPriority: {
            if (len != 4) return false;
            attrs_.push_back(StunAttribute{
                type, StunAttrPriority{ReadU32Be(val)}});
            break;
        }
        case StunAttributeType::kUseCandidate: {
            if (len != 0) return false;
            attrs_.push_back(StunAttribute{type, StunAttrFlag{}});
            break;
        }
        case StunAttributeType::kIceControlling:
        case StunAttributeType::kIceControlled: {
            if (len != 8) return false;
            attrs_.push_back(StunAttribute{
                type, StunAttrIceControl{ReadU64Be(val)}});
            break;
        }
        case StunAttributeType::kErrorCode: {
            if (len < 4) return false;
            StunAttrErrorCode ec;
            ec.code = static_cast<std::uint16_t>(val[2] * 100 + val[3]);
            ec.phrase.assign(reinterpret_cast<const char*>(val + 4), len - 4);
            attrs_.push_back(StunAttribute{type, std::move(ec)});
            break;
        }
        default:
            // 未知属性：按 RFC 5389 / KVS 实现策略静默丢弃。
            break;
    }
    return true;
}

bool StunMessage::VerifyMessageIntegrity(
        const std::uint8_t* buffer, const std::uint8_t* attr_start,
        const std::uint8_t* password, std::uint32_t password_len) {
    if (password == nullptr) {
        return true;
    }
    // 校验 HMAC：覆盖 [buffer, attr_start)，
    // 但需先把头部 length 字段改为"含本属性末尾"的长度。
    const std::uint16_t mi_length = static_cast<std::uint16_t>(
        (attr_start + kAttrHeaderLen + kStunHmacValueLen) - buffer
        - kStunHeaderLen);
    // 拷贝一份做校验（不修改入参 buffer）。
    std::vector<std::uint8_t> tmp(buffer, attr_start);
    WriteU16Be(tmp.data() + 2, mi_length);
    auto digest = HmacSha1(password, password_len, tmp.data(),
                           static_cast<std::uint32_t>(tmp.size()));
    if (std::memcmp(digest.data(), attr_start + kAttrHeaderLen,
                    kStunHmacValueLen) != 0) {
        XRTC_LOGW("stun: message-integrity mismatch");
        return false;
    }
    return true;
}

bool StunMessage::VerifyFingerprint(const std::uint8_t* buffer,
                                    const std::uint8_t* attr_start,
                                    std::uint32_t expected) {
    const std::uint32_t crc = Crc32(std::span<const std::uint8_t>(
        buffer, static_cast<std::size_t>(attr_start - buffer)))
        ^ kStunFingerprintXor;
    if (crc != expected) {
        XRTC_LOGW("stun: fingerprint mismatch want=0x%08X got=0x%08X",
                  expected, crc);
        return false;
    }
    return true;
}

}  // namespace xrtc
