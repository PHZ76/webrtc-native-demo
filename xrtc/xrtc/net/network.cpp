#include "net/network.h"

#include <cstring>
#include <cwctype>
#include <string>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netdb.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

#include "net/logger.h"

namespace xrtc {

bool ParseIpAddress(const std::string& text, SocketAddress* out) {
    if (out == nullptr || text.empty()) {
        return false;
    }
    in_addr v4{};
    if (inet_pton(AF_INET, text.c_str(), &v4) == 1) {
        out->family = IpFamily::kIPv4;
        out->addr.fill(0);
        std::memcpy(out->addr.data(), &v4, 4);
        return true;
    }
    in6_addr v6{};
    if (inet_pton(AF_INET6, text.c_str(), &v6) == 1) {
        out->family = IpFamily::kIPv6;
        std::memcpy(out->addr.data(), &v6, 16);
        return true;
    }
    return false;
}

std::string IpAddressToString(const SocketAddress& addr) {
    char buf[INET6_ADDRSTRLEN] = {};
    if (addr.family == IpFamily::kIPv4) {
        in_addr v4{};
        std::memcpy(&v4, addr.addr.data(), 4);
        if (inet_ntop(AF_INET, &v4, buf, sizeof(buf)) != nullptr) {
            return buf;
        }
    } else {
        in6_addr v6{};
        std::memcpy(&v6, addr.addr.data(), 16);
        if (inet_ntop(AF_INET6, &v6, buf, sizeof(buf)) != nullptr) {
            return buf;
        }
    }
    return {};
}

namespace {

// getaddrinfo 公共实现。family 为 AF_INET/AF_INET6 时限定该协议族；
// AF_UNSPEC 时两者都接受，优先返回 IPv4（与历史行为一致）。
bool ResolveHostnameWithFamily(const std::string& host, std::uint16_t port,
                               int family, SocketAddress* out) {
    if (out == nullptr || host.empty()) return false;

    // 字面量地址直接解析，避免不必要的 DNS 查询。
    SocketAddress literal;
    if (ParseIpAddress(host, &literal)) {
        const bool family_ok =
            (family == AF_UNSPEC) ||
            (family == AF_INET && literal.family == IpFamily::kIPv4) ||
            (family == AF_INET6 && literal.family == IpFamily::kIPv6);
        if (family_ok) {
            literal.port = port;
            *out = literal;
            return true;
        }
        return false;
    }

    addrinfo hints{};
    hints.ai_family = family;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* result = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &result) != 0) {
        return false;
    }
    bool ok = false;
    SocketAddress first_v6;
    bool has_v6 = false;
    for (auto* it = result; it != nullptr; it = it->ai_next) {
        if (it->ai_addr == nullptr) continue;
        if (it->ai_family == AF_INET) {
            auto* sin = reinterpret_cast<sockaddr_in*>(it->ai_addr);
            SocketAddress sa;
            sa.family = IpFamily::kIPv4;
            sa.port = port;
            sa.addr.fill(0);
            std::memcpy(sa.addr.data(), &sin->sin_addr, 4);
            *out = sa;
            ok = true;
            break;
        }
        if (it->ai_family == AF_INET6 && !has_v6) {
            auto* sin6 = reinterpret_cast<sockaddr_in6*>(it->ai_addr);
            first_v6.family = IpFamily::kIPv6;
            first_v6.port = port;
            std::memcpy(first_v6.addr.data(), &sin6->sin6_addr, 16);
            has_v6 = true;
            // v4 优先：继续遍历，找不到 v4 才用 v6。
        }
    }
    if (!ok && has_v6 && family != AF_INET) {
        *out = first_v6;
        ok = true;
    }
    freeaddrinfo(result);
    return ok;
}

}  // namespace

bool ResolveHostnameIPv4(const std::string& host, std::uint16_t port,
                         SocketAddress* out) {
    return ResolveHostnameWithFamily(host, port, AF_INET, out);
}

bool ResolveHostname(const std::string& host, std::uint16_t port,
                     SocketAddress* out) {
    return ResolveHostnameWithFamily(host, port, AF_UNSPEC, out);
}

bool IceIsLinkLocalOrLoopbackIpv4(const SocketAddress& addr) {
    if (!addr.IsIPv4()) {
        return false;
    }
    const std::uint8_t a = addr.addr[0];
    const std::uint8_t b = addr.addr[1];
    if (a == 127) {
        return true;
    }
    if (a == 169 && b == 254) {
        return true;
    }
    return false;
}

bool IceIsLinkLocalOrLoopback(const SocketAddress& addr) {
    if (addr.IsIPv4()) {
        return IceIsLinkLocalOrLoopbackIpv4(addr);
    }
    // ::1 loopback
    bool all_zero = true;
    for (std::size_t i = 0; i < 15; ++i) {
        if (addr.addr[i] != 0) {
            all_zero = false;
            break;
        }
    }
    if (all_zero && addr.addr[15] == 1) {
        return true;
    }
    // fe80::/10 链路本地
    if (addr.addr[0] == 0xfe && (addr.addr[1] & 0xc0) == 0x80) {
        return true;
    }
    return false;
}

#ifdef _WIN32

// 判断是否为 VPN/隧道类虚拟网卡。这类网卡通常不适合做 ICE host candidate：
// STUN 小包偶尔能通过（本机内核直接交付），但持续 RTP/DTLS 流量会被 VPN
// 驱动拦截，表现为连接短暂 connected 后必然超时断开。
static bool IsVpnOrTunnelAdapter(const IP_ADAPTER_ADDRESSES* a) {
    // PPP 拨号接口（拨号 VPN 等）
    if (a->IfType == IF_TYPE_PPP) {
        return true;
    }

    // 按 Description / FriendlyName 关键词识别常见 VPN 虚拟网卡
    auto contains_keyword = [](const wchar_t* str) -> bool {
        if (str == nullptr) {
            return false;
        }
        std::wstring lower;
        for (const wchar_t* p = str; *p != L'\0'; ++p) {
            lower.push_back(static_cast<wchar_t>(std::towlower(*p)));
        }
        static const wchar_t* kKeywords[] = {
            L"vpn",
            L"atrust",       // 深信服零信任 aTrust
            L"sangfor",      // 深信服
            L"tap-windows",  // OpenVPN TAP
            L"tap adapter",
            L"anyconnect",   // Cisco AnyConnect
            L"teredo",       // IPv6 隧道
            L"isatap",
            L"6to4",
            L"hamachi",
        };
        for (auto kw : kKeywords) {
            if (lower.find(kw) != std::wstring::npos) {
                return true;
            }
        }
        return false;
    };

    if (contains_keyword(a->Description)) {
        return true;
    }
    if (contains_keyword(a->FriendlyName)) {
        return true;
    }

    return false;
}

// GetAdaptersAddresses 的缓冲区协商封装。成功返回 true 且 *head 指向 buf 内数据。
static bool QueryAdaptersAddresses(ULONG family,
                                   std::vector<std::uint8_t>* buf,
                                   IP_ADAPTER_ADDRESSES** head) {
    ULONG bufLen = static_cast<ULONG>(buf->size());
    *head = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf->data());
    DWORD ret = GetAdaptersAddresses(family,
                                     GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                                         GAA_FLAG_SKIP_DNS_SERVER,
                                     nullptr, *head, &bufLen);
    if (ret == ERROR_BUFFER_OVERFLOW) {
        buf->resize(bufLen);
        *head = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf->data());
        ret = GetAdaptersAddresses(family,
                                   GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                                       GAA_FLAG_SKIP_DNS_SERVER,
                                   nullptr, *head, &bufLen);
    }
    if (ret != ERROR_SUCCESS) {
        XRTC_LOGW("network: GetAdaptersAddresses failed %lu", ret);
        return false;
    }
    return true;
}

std::vector<SocketAddress> EnumerateLocalIPv4Addresses() {
    std::vector<SocketAddress> out;
    std::vector<std::uint8_t> buf(16 * 1024);
    IP_ADAPTER_ADDRESSES* head = nullptr;
    if (!QueryAdaptersAddresses(AF_INET, &buf, &head)) {
        return out;
    }

    for (auto* a = head; a != nullptr; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp) continue;
        if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        if (IsVpnOrTunnelAdapter(a)) {
            XRTC_LOGI("network: skip VPN/tunnel adapter %S",
                      a->Description ? a->Description : L"(unknown)");
            continue;
        }

        for (auto* ua = a->FirstUnicastAddress; ua != nullptr; ua = ua->Next) {
            if (ua->Address.lpSockaddr->sa_family != AF_INET) continue;
            auto* sin = reinterpret_cast<sockaddr_in*>(ua->Address.lpSockaddr);
            SocketAddress sa;
            sa.family = IpFamily::kIPv4;
            sa.addr.fill(0);
            std::memcpy(sa.addr.data(), &sin->sin_addr, 4);
            if (IceIsLinkLocalOrLoopbackIpv4(sa)) {
                continue;
            }
            out.push_back(sa);
        }
    }
    return out;
}

std::vector<SocketAddress> EnumerateLocalIPv6Addresses() {
    std::vector<SocketAddress> out;
    std::vector<std::uint8_t> buf(16 * 1024);
    IP_ADAPTER_ADDRESSES* head = nullptr;
    if (!QueryAdaptersAddresses(AF_INET6, &buf, &head)) {
        return out;
    }

    for (auto* a = head; a != nullptr; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp) continue;
        if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        // Teredo/ISATAP/6to4 隧道接口不适合作 host candidate。
        if (a->IfType == IF_TYPE_TUNNEL) continue;
        if (IsVpnOrTunnelAdapter(a)) {
            XRTC_LOGI("network: skip VPN/tunnel adapter %S",
                      a->Description ? a->Description : L"(unknown)");
            continue;
        }

        for (auto* ua = a->FirstUnicastAddress; ua != nullptr; ua = ua->Next) {
            if (ua->Address.lpSockaddr->sa_family != AF_INET6) continue;
            auto* sin6 = reinterpret_cast<sockaddr_in6*>(ua->Address.lpSockaddr);
            SocketAddress sa;
            sa.family = IpFamily::kIPv6;
            std::memcpy(sa.addr.data(), &sin6->sin6_addr, 16);
            if (IceIsLinkLocalOrLoopback(sa)) {
                continue;
            }
            out.push_back(sa);
        }
    }
    return out;
}

#else

std::vector<SocketAddress> EnumerateLocalIPv4Addresses() {
    std::vector<SocketAddress> out;
    ifaddrs* head = nullptr;
    if (getifaddrs(&head) != 0) {
        return out;
    }
    for (auto* a = head; a != nullptr; a = a->ifa_next) {
        if (a->ifa_addr == nullptr) continue;
        if (a->ifa_addr->sa_family != AF_INET) continue;
        if ((a->ifa_flags & IFF_LOOPBACK) != 0) continue;
        if ((a->ifa_flags & IFF_UP) == 0) continue;
        auto* sin = reinterpret_cast<sockaddr_in*>(a->ifa_addr);
        SocketAddress sa;
        sa.family = IpFamily::kIPv4;
        sa.addr.fill(0);
        std::memcpy(sa.addr.data(), &sin->sin_addr, 4);
        if (IceIsLinkLocalOrLoopbackIpv4(sa)) {
            continue;
        }
        out.push_back(sa);
    }
    freeifaddrs(head);
    return out;
}

std::vector<SocketAddress> EnumerateLocalIPv6Addresses() {
    std::vector<SocketAddress> out;
    ifaddrs* head = nullptr;
    if (getifaddrs(&head) != 0) {
        return out;
    }
    for (auto* a = head; a != nullptr; a = a->ifa_next) {
        if (a->ifa_addr == nullptr) continue;
        if (a->ifa_addr->sa_family != AF_INET6) continue;
        if ((a->ifa_flags & IFF_LOOPBACK) != 0) continue;
        if ((a->ifa_flags & IFF_UP) == 0) continue;
        auto* sin6 = reinterpret_cast<sockaddr_in6*>(a->ifa_addr);
        SocketAddress sa;
        sa.family = IpFamily::kIPv6;
        std::memcpy(sa.addr.data(), &sin6->sin6_addr, 16);
        if (IceIsLinkLocalOrLoopback(sa)) {
            continue;
        }
        out.push_back(sa);
    }
    freeifaddrs(head);
    return out;
}

#endif

}  // namespace xrtc
