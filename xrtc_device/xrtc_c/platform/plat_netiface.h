// plat_netiface.h — 本机网卡 IPv4/IPv6 地址枚举。
//
// 用途：ICE host 候选收集。仅枚举启用且非环回的地址；
// Windows 跳过链路本地（169.254.*）与临时地址，POSIX 跳过 IPv6 link-local（fe80::*）。

#ifndef XRTC_PLAT_NETIFACE_H_
#define XRTC_PLAT_NETIFACE_H_

#include <stdbool.h>

#include "platform/plat_socket.h"

#ifdef __cplusplus
extern "C" {
#endif

/// @brief 枚举本机可用地址；ipv6 为 false 时仅 IPv4，true 时仅 IPv6。
/// @param[out] addrs 数组；@param[in,out] count 输入容量，输出实际个数。
/// @return false 表示枚举系统调用失败。
bool xrtc_plat_enum_addrs(bool ipv6, XrtcSocketAddress *addrs,
                          uint32_t *count);

#ifdef __cplusplus
}
#endif

#endif // XRTC_PLAT_NETIFACE_H_
