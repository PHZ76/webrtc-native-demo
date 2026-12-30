// stun_message.h — RFC 5389 STUN 消息解析与序列化。
//
// 消息对象采用固定容量内嵌存储（无堆分配），可直接在栈上构造；
// 整数字段在内存中为主机字节序，仅在序列化边界执行网络字节序转换。

#ifndef XRTC_ICE_STUN_MESSAGE_H_
#define XRTC_ICE_STUN_MESSAGE_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XRTC_STUN_HEADER_LEN 20
#define XRTC_STUN_TRANSACTION_ID_LEN 12
#define XRTC_STUN_MAGIC_COOKIE 0x2112A442u
#define XRTC_STUN_FINGERPRINT_XOR 0x5354554Eu
#define XRTC_STUN_HMAC_VALUE_LEN 20
#define XRTC_STUN_MAX_ATTRIBUTE_COUNT 20
// USERNAME 与 ERROR-CODE reason phrase 的固定容量上限。
#define XRTC_STUN_MAX_STRING_LEN 256

/// @brief 本实现识别的 STUN 消息类型。
typedef enum XrtcStunMessageType {
    XRTC_STUN_BINDING_REQUEST = 0x0001,
    XRTC_STUN_BINDING_INDICATION = 0x0011,
    XRTC_STUN_BINDING_RESPONSE_SUCCESS = 0x0101,
    XRTC_STUN_BINDING_RESPONSE_ERROR = 0x0111,
} XrtcStunMessageType;

/// @brief ICE 连通性检查使用的 STUN 属性类型。
typedef enum XrtcStunAttrType {
    XRTC_STUN_ATTR_MAPPED_ADDRESS = 0x0001,
    XRTC_STUN_ATTR_USERNAME = 0x0006,
    XRTC_STUN_ATTR_MESSAGE_INTEGRITY = 0x0008,
    XRTC_STUN_ATTR_ERROR_CODE = 0x0009,
    XRTC_STUN_ATTR_XOR_MAPPED_ADDRESS = 0x0020,
    XRTC_STUN_ATTR_PRIORITY = 0x0024,
    XRTC_STUN_ATTR_USE_CANDIDATE = 0x0025,
    XRTC_STUN_ATTR_FINGERPRINT = 0x8028,
    XRTC_STUN_ATTR_ICE_CONTROLLED = 0x8029,
    XRTC_STUN_ATTR_ICE_CONTROLLING = 0x802A,
} XrtcStunAttrType;

typedef enum XrtcStunIpFamily {
    XRTC_STUN_IP_V4 = 0x01,
    XRTC_STUN_IP_V6 = 0x02,
} XrtcStunIpFamily;

/// @brief STUN (XOR-)MAPPED-ADDRESS 地址，字段均为主机字节序。
typedef struct XrtcStunIpAddress {
    XrtcStunIpFamily family;
    uint16_t port;
    // IPv4 占前 4 字节；IPv6 占全部 16 字节。
    uint8_t address[16];
} XrtcStunIpAddress;

/// @brief STUN 属性的内存载荷类型。
typedef enum XrtcStunAttrKind {
    XRTC_STUN_ATTR_KIND_FLAG = 0,       // USE-CANDIDATE 等无载荷属性
    XRTC_STUN_ATTR_KIND_USERNAME,
    XRTC_STUN_ATTR_KIND_PRIORITY,
    XRTC_STUN_ATTR_KIND_ICE_CONTROL,
    XRTC_STUN_ATTR_KIND_ADDRESS,
    XRTC_STUN_ATTR_KIND_ERROR_CODE,
} XrtcStunAttrKind;

typedef struct XrtcStunAttribute {
    uint16_t type; // XrtcStunAttrType
    XrtcStunAttrKind kind;
    union {
        // USERNAME：len 为实际字节数（不含 NUL）。
        struct {
            char text[XRTC_STUN_MAX_STRING_LEN];
            uint16_t len;
        } username;
        uint32_t priority;
        uint64_t tie_breaker;
        XrtcStunIpAddress addr;
        // ERROR-CODE：code 为整百整数（如 487），phrase 同 username 语义。
        struct {
            uint16_t code;
            char phrase[XRTC_STUN_MAX_STRING_LEN];
            uint16_t phrase_len;
        } error_code;
    } u;
} XrtcStunAttribute;

/// @brief RFC 5389 STUN 消息（caller-owned，可放栈上；用完无需释放堆资源）。
typedef struct XrtcStunMessage {
    uint16_t type; // XrtcStunMessageType
    uint8_t tid[XRTC_STUN_TRANSACTION_ID_LEN];
    XrtcStunAttribute attrs[XRTC_STUN_MAX_ATTRIBUTE_COUNT];
    uint32_t attr_count;
} XrtcStunMessage;

/// @brief 初始化消息；transaction_id 为 NULL 时随机生成 12 字节 ID。
void xrtc_stun_init(XrtcStunMessage *m, uint16_t type,
                    const uint8_t *transaction_id);

/// @brief 追加属性；超过容量或类型不符返回 false。
bool xrtc_stun_add_address(XrtcStunMessage *m, uint16_t type,
                           const XrtcStunIpAddress *addr);
bool xrtc_stun_add_username(XrtcStunMessage *m, const char *name,
                            uint16_t len);
bool xrtc_stun_add_priority(XrtcStunMessage *m, uint32_t priority);
bool xrtc_stun_add_flag(XrtcStunMessage *m, uint16_t type);
bool xrtc_stun_add_ice_control(XrtcStunMessage *m, uint16_t type,
                               uint64_t tie_breaker);
bool xrtc_stun_add_error_code(XrtcStunMessage *m, uint16_t code,
                              const char *phrase, uint16_t phrase_len);

/// @brief 返回第一个指定类型的属性；不存在时为 NULL（borrowed）。
const XrtcStunAttribute *xrtc_stun_get_attribute(const XrtcStunMessage *m,
                                                 uint16_t type);

/// @brief 序列化为 wire 格式 STUN 消息。
/// @param buffer 传 NULL 时只计算所需容量。
/// @param[in,out] size 输入容量，输出所需长度。
/// @param generate_message_integrity 在末尾添加 HMAC-SHA1 MESSAGE-INTEGRITY。
/// @param generate_fingerprint 在末尾添加 CRC32 FINGERPRINT。
bool xrtc_stun_serialize(const XrtcStunMessage *m,
                         const uint8_t *password, uint32_t password_len,
                         bool generate_message_integrity,
                         bool generate_fingerprint,
                         uint8_t *buffer, uint32_t *size);

/// @brief 从 wire 数据解析消息并可选校验 MESSAGE-INTEGRITY。
/// @return false 表示格式畸形或校验失败。
bool xrtc_stun_deserialize(XrtcStunMessage *out,
                           const uint8_t *buffer, uint32_t buffer_len,
                           const uint8_t *password, uint32_t password_len);

/// @brief 原地执行 XOR-MAPPED-ADDRESS 编解码。
/// @note IPv6 使用 magic cookie 加 12 字节 transaction ID 作为 XOR 掩码。
void xrtc_stun_xor_ip_address(XrtcStunIpAddress *addr,
                              const uint8_t *transaction_id);

#ifdef __cplusplus
}
#endif

#endif // XRTC_ICE_STUN_MESSAGE_H_
