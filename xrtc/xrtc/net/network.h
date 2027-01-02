#ifndef XRTC_NET_NETWORK_H_
#define XRTC_NET_NETWORK_H_

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace xrtc {

inline constexpr std::uint32_t kDefaultIceMtu = 1200;

/// @brief IP 地址族。
enum class IpFamily : std::uint8_t {
    kIPv4 = 1,
    kIPv6 = 2,
};

/// @brief 与平台无关的 UDP socket 地址。
struct SocketAddress {
    IpFamily family = IpFamily::kIPv4;
    std::uint16_t port = 0;            // 主机序
    std::array<std::uint8_t, 16> addr{};

    bool IsIPv4() const { return family == IpFamily::kIPv4; }
};

/// @brief 将 IPv4/IPv6 文本解析为地址；端口由调用方填入。
bool ParseIpAddress(const std::string& text, SocketAddress* out);

/// @brief 将地址格式化为不带端口的 IP 文本。
std::string IpAddressToString(const SocketAddress& addr);

/// @brief 枚举可用于 ICE host 候选的 IPv4 地址。
/// @note 排除 loopback、链路本地及已知 VPN/隧道虚拟接口。
std::vector<SocketAddress> EnumerateLocalIPv4Addresses();

/// @brief 枚举可用于 ICE host 候选的 IPv6 地址。
/// @note 排除 loopback、链路本地、VPN 和隧道接口。
std::vector<SocketAddress> EnumerateLocalIPv6Addresses();

/// @brief 判断 IPv4 地址是否为 loopback 或链路本地。
bool IceIsLinkLocalOrLoopbackIpv4(const SocketAddress& addr);

/// @brief 判断 IPv4/IPv6 地址是否为 loopback 或链路本地。
bool IceIsLinkLocalOrLoopback(const SocketAddress& addr);

/// @brief 同步解析主机名为 IPv4 地址。
bool ResolveHostnameIPv4(const std::string& host,
                         std::uint16_t port,
                         SocketAddress* out);

/// @brief 同步解析主机名，优先 IPv4，必要时回退 IPv6。
bool ResolveHostname(const std::string& host,
                     std::uint16_t port,
                     SocketAddress* out);

}  // namespace xrtc

#endif  // XRTC_NET_NETWORK_H_
