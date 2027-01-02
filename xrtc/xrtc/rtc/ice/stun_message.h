#ifndef XRTC_STUN_STUN_MESSAGE_H_
#define XRTC_STUN_STUN_MESSAGE_H_

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace xrtc {

inline constexpr std::size_t kStunHeaderLen          = 20;
inline constexpr std::size_t kStunTransactionIdLen   = 12;
inline constexpr std::uint32_t kStunMagicCookie      = 0x2112A442;
inline constexpr std::uint32_t kStunFingerprintXor   = 0x5354554Eu;
inline constexpr std::size_t kStunHmacValueLen       = 20;
inline constexpr std::size_t kStunMaxAttributeCount  = 20;

/// @brief 本实现识别的 STUN 消息类型。
enum class StunMessageType : std::uint16_t {
    kBindingRequest                 = 0x0001,
    kBindingIndication              = 0x0011,
    kBindingResponseSuccess         = 0x0101,
    kBindingResponseError           = 0x0111,
};

/// @brief ICE 连通性检查使用的 STUN 属性类型。
enum class StunAttributeType : std::uint16_t {
    kMappedAddress      = 0x0001,
    kUsername           = 0x0006,
    kMessageIntegrity   = 0x0008,
    kErrorCode          = 0x0009,
    kXorMappedAddress   = 0x0020,
    kPriority           = 0x0024,
    kUseCandidate       = 0x0025,
    kFingerprint        = 0x8028,
    kIceControlled      = 0x8029,
    kIceControlling     = 0x802A,
};

enum class StunIpFamily : std::uint8_t {
    kIPv4 = 0x01,
    kIPv6 = 0x02,
};

/// @brief STUN (XOR-)MAPPED-ADDRESS 地址，字段均为主机字节序。
struct StunIpAddress {
    StunIpFamily family = StunIpFamily::kIPv4;
    std::uint16_t port = 0;
    // IPv4 占前 4 字节；IPv6 占全部 16 字节。
    std::array<std::uint8_t, 16> address{};
};

/// @brief STUN 属性的内存载荷变体。
struct StunAttrFlag {};
struct StunAttrUsername  { std::string name; };
struct StunAttrPriority  { std::uint32_t priority = 0; };
struct StunAttrIceControl { std::uint64_t tie_breaker = 0; };
struct StunAttrAddress   { StunIpAddress addr; };
struct StunAttrErrorCode { std::uint16_t code = 0; std::string phrase; };

using StunAttributeValue = std::variant<
    StunAttrFlag,
    StunAttrUsername,
    StunAttrPriority,
    StunAttrIceControl,
    StunAttrAddress,
    StunAttrErrorCode>;

struct StunAttribute {
    StunAttributeType type;
    StunAttributeValue value;
};

/// @brief RFC 5389 STUN 消息的解析与序列化表示。
/// @note 整数在内存中使用主机字节序；仅序列化边界执行网络字节序转换。
class StunMessage {
 public:
    StunMessage() = default;

    /// @brief 创建消息；transaction_id 为 nullptr 时随机生成 12 字节 ID。
    static std::unique_ptr<StunMessage> Create(
        StunMessageType type,
        const std::uint8_t* transaction_id);

    const std::array<std::uint8_t, kStunTransactionIdLen>& TransactionId() const {
        return tid_;
    }

    /// @brief 追加属性；超过 kStunMaxAttributeCount 时返回 false。
    bool AddAddress(StunAttributeType type, const StunIpAddress& addr);
    bool AddUsername(std::string name);
    bool AddPriority(std::uint32_t priority);
    bool AddFlag(StunAttributeType type);  // USE-CANDIDATE 等
    bool AddIceControl(StunAttributeType type, std::uint64_t tie_breaker);
    bool AddErrorCode(std::uint16_t code, std::string phrase);

    /// @brief 返回第一个指定类型的属性；不存在时为 nullptr。
    const StunAttribute* GetAttribute(StunAttributeType type) const;

    /// @brief 序列化为 wire 格式 STUN 消息。
    /// @param buffer 传 nullptr 时只计算所需容量。
    /// @param[in,out] size 输入容量，输出所需长度。
    /// @param generate_message_integrity 在末尾添加 HMAC-SHA1 MESSAGE-INTEGRITY。
    /// @param generate_fingerprint 在末尾添加 CRC32 FINGERPRINT。
    bool Serialize(const std::uint8_t* password,
                   std::uint32_t password_len,
                   bool generate_message_integrity,
                   bool generate_fingerprint,
                   std::uint8_t* buffer,
                   std::uint32_t* size) const;

    /// @brief 从 wire 数据解析消息并可选校验 MESSAGE-INTEGRITY。
    static std::unique_ptr<StunMessage> Deserialize(
        const std::uint8_t* buffer,
        std::uint32_t buffer_len,
        const std::uint8_t* password,
        std::uint32_t password_len);

 private:
    // ---- Serialize 子步骤 ----
    /// @brief 属性在 wire 上的总长度（含 4 字节属性头与 4 字节对齐填充）。
    static std::uint32_t AttributeWireLength(const StunAttribute& attr);
    /// @brief 写入单个属性，返回写入后的指针。
    std::uint8_t* WriteAttribute(const StunAttribute& attr, std::uint8_t* p) const;
    /// @brief 追加 MESSAGE-INTEGRITY 属性并回填消息长度，返回写入后的指针。
    std::uint8_t* WriteMessageIntegrity(const std::uint8_t* password,
                                        std::uint32_t password_len,
                                        std::uint8_t* buffer,
                                        std::uint8_t* p) const;
    /// @brief 追加 FINGERPRINT 属性并回填消息长度，返回写入后的指针。
    static std::uint8_t* WriteFingerprint(std::uint8_t* buffer, std::uint8_t* p);

    // ---- Deserialize 子步骤 ----
    /// @brief 解析单个数据属性（地址/用户名/优先级等）并追加到消息；
    /// 未知属性静默丢弃。格式畸形时返回 false。
    bool ParseDataAttribute(StunAttributeType type,
                            const std::uint8_t* val, std::uint16_t len);
    /// @brief 校验 MESSAGE-INTEGRITY（attr_start 指向属性头）；
    /// password 为 nullptr 时跳过校验视为通过。
    static bool VerifyMessageIntegrity(const std::uint8_t* buffer,
                                       const std::uint8_t* attr_start,
                                       const std::uint8_t* password,
                                       std::uint32_t password_len);
    /// @brief 校验 FINGERPRINT：CRC32 覆盖 attr_start 之前的全部字节。
    static bool VerifyFingerprint(const std::uint8_t* buffer,
                                  const std::uint8_t* attr_start,
                                  std::uint32_t expected);

    StunMessageType type_ = StunMessageType::kBindingRequest;
    std::array<std::uint8_t, kStunTransactionIdLen> tid_{};
    std::vector<StunAttribute> attrs_;
};

/// @brief 原地执行 XOR-MAPPED-ADDRESS 编解码。
/// @note IPv6 使用 magic cookie 加 12 字节 transaction ID 作为 XOR 掩码。
void StunXorIpAddress(StunIpAddress* addr,
                      const std::uint8_t transaction_id[kStunTransactionIdLen]);

}  // namespace xrtc

#endif  // XRTC_STUN_STUN_MESSAGE_H_
