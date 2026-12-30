// plat_netiface.c — 网卡地址枚举实现。
// Windows 用 GetAdaptersAddresses；POSIX 用 getifaddrs。

#include "platform/plat_netiface.h"

#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <iphlpapi.h>
#else
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#endif

static void sockaddr_to_xrtc(const struct sockaddr *sa, socklen_t len,
                             XrtcSocketAddress *out) {
    memset(out, 0, sizeof(*out));
    memcpy(&out->ss, sa, len);
    out->len = len;
}

#ifdef _WIN32

static bool addr_is_usable_ipv4(const struct sockaddr_in *sa4) {
    const uint8_t *b = (const uint8_t *)&sa4->sin_addr;
    // 跳过链路本地 169.254.*
    if (b[0] == 169 && b[1] == 254)
        return false;
    // 跳过环回 127.*
    if (b[0] == 127)
        return false;
    return true;
}

static bool addr_is_usable_ipv6(const struct sockaddr_in6 *sa6) {
    const uint8_t *b = (const uint8_t *)&sa6->sin6_addr;
    // 跳过 link-local fe80::* 与环回 ::1
    if (b[0] == 0xFE && (b[1] & 0xC0) == 0x80)
        return false;
    static const uint8_t kLoopback[16] = {0};
    if (memcmp(b, kLoopback, 15) == 0 && b[15] == 1)
        return false;
    return true;
}

bool xrtc_plat_enum_addrs(bool ipv6, XrtcSocketAddress *addrs,
                          uint32_t *count) {
    if (count == NULL || *count == 0)
        return false;
    uint32_t cap = *count;
    *count = 0;

    ULONG buf_len = 15000;
    IP_ADAPTER_ADDRESSES *list =
        (IP_ADAPTER_ADDRESSES *)malloc(buf_len);
    if (list == NULL)
        return false;
    const DWORD ret = GetAdaptersAddresses(
        ipv6 ? AF_INET6 : AF_INET,
        GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
            GAA_FLAG_SKIP_DNS_SERVER,
        NULL, list, &buf_len);
    if (ret != NO_ERROR) {
        free(list);
        return false;
    }

    for (IP_ADAPTER_ADDRESSES *ad = list; ad != NULL; ad = ad->Next) {
        if (ad->OperStatus != IfOperStatusUp)
            continue;
        for (IP_ADAPTER_UNICAST_ADDRESS *ua = ad->FirstUnicastAddress;
             ua != NULL; ua = ua->Next) {
            const struct sockaddr *sa = ua->Address.lpSockaddr;
            if (sa == NULL)
                continue;
            if (*count >= cap) {
                free(list);
                return true;
            }
            if (!ipv6 && sa->sa_family == AF_INET) {
                const struct sockaddr_in *sa4 = (const struct sockaddr_in *)sa;
                if (!addr_is_usable_ipv4(sa4))
                    continue;
                sockaddr_to_xrtc(sa, sizeof(struct sockaddr_in),
                                 &addrs[*count]);
                ++*count;
            } else if (ipv6 && sa->sa_family == AF_INET6) {
                const struct sockaddr_in6 *sa6 =
                    (const struct sockaddr_in6 *)sa;
                if (!addr_is_usable_ipv6(sa6))
                    continue;
                sockaddr_to_xrtc(sa, sizeof(struct sockaddr_in6),
                                 &addrs[*count]);
                ++*count;
            }
        }
    }
    free(list);
    return true;
}

#else // POSIX

static bool addr_is_usable_ipv6(const struct sockaddr_in6 *sa6) {
    const uint8_t *b = (const uint8_t *)&sa6->sin6_addr;
    if (b[0] == 0xFE && (b[1] & 0xC0) == 0x80)
        return false;
    static const uint8_t kLoopback[16] = {0};
    if (memcmp(b, kLoopback, 15) == 0 && b[15] == 1)
        return false;
    return true;
}

bool xrtc_plat_enum_addrs(bool ipv6, XrtcSocketAddress *addrs,
                          uint32_t *count) {
    if (count == NULL || *count == 0)
        return false;
    uint32_t cap = *count;
    *count = 0;

    struct ifaddrs *list = NULL;
    if (getifaddrs(&list) != 0 || list == NULL)
        return false;

    for (struct ifaddrs *ifa = list; ifa != NULL; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == NULL)
            continue;
        if (!(ifa->ifa_flags & IFF_UP))
            continue;
        if (*count >= cap)
            break;
        if (!ipv6 && ifa->ifa_addr->sa_family == AF_INET) {
            const struct sockaddr_in *sa4 =
                (const struct sockaddr_in *)ifa->ifa_addr;
            const uint8_t *b = (const uint8_t *)&sa4->sin_addr;
            if (b[0] == 127)
                continue;
            sockaddr_to_xrtc(ifa->ifa_addr, sizeof(struct sockaddr_in),
                             &addrs[*count]);
            ++*count;
        } else if (ipv6 && ifa->ifa_addr->sa_family == AF_INET6) {
            const struct sockaddr_in6 *sa6 =
                (const struct sockaddr_in6 *)ifa->ifa_addr;
            if (!addr_is_usable_ipv6(sa6))
                continue;
            sockaddr_to_xrtc(ifa->ifa_addr, sizeof(struct sockaddr_in6),
                             &addrs[*count]);
            ++*count;
        }
    }
    freeifaddrs(list);
    return true;
}

#endif
