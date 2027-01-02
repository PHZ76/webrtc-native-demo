#ifndef XRTC_ICE_ICE_UTILS_H_
#define XRTC_ICE_ICE_UTILS_H_

#include <cstdint>
#include <string>

#include "net/network.h"
#include "rtc/ice/ice_types.h"

namespace xrtc {

inline constexpr std::uint32_t kIceTypePrefHost  = 126;
inline constexpr std::uint32_t kIceTypePrefPrflx = 110;
inline constexpr std::uint32_t kIceTypePrefSrflx = 100;
inline constexpr std::uint16_t kIceLocalPreference = 65535;

/// @brief 按 RFC 5245 计算候选优先级。
std::uint32_t IceComputePriority(IceCandidateType type,
                                 std::uint16_t local_pref,
                                 std::uint8_t component);

/// @brief 按 RFC 5245 Appendix B.5 计算候选对优先级。
std::uint64_t IceComputePairPriority(std::uint32_t controlling_priority,
                                     std::uint32_t controlled_priority);

/// @brief 为本地候选生成 foundation 文本。
std::string IceComputeFoundation(IceCandidateType type,
                                 const SocketAddress& base_addr);

/// @brief 生成字母数字 ICE ufrag 或密码。
std::string IceGenerateUfrag(std::size_t length = 8);
std::string IceGeneratePwd(std::size_t length = 24);

/// @brief 返回 candidate SDP 中 typ 字段使用的类型名称。
const char* IceCandidateTypeName(IceCandidateType type);

/// @brief 比较地址族、端口和地址字节是否相同。
bool IceSocketAddressEquals(const SocketAddress& a, const SocketAddress& b);

/// @brief 生成 STUN connectivity check 的 USERNAME 属性值。
std::string IceComputeCombinedUserName(const std::string& remote_ufrag,
                                       const std::string& local_ufrag);

/// @brief 拆分 stun:host[:port] URL，默认端口 3478。
/// @note 支持 [IPv6]:port；此函数不执行 DNS 解析。
bool IceParseStunUrl(const std::string& url, std::string* out_host,
                     std::uint16_t* out_port);

}  // namespace xrtc

#endif  // XRTC_ICE_ICE_UTILS_H_
