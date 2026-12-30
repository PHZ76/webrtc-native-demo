// dns_resolver.h — 异步 DNS 解析器。
//
// Resolve 不阻塞调用方，回调在解析 worker 线程触发，可能晚于调用方对象销毁，
// 生命周期保护由调用方负责。

#ifndef XRTC_NET_DNS_RESOLVER_H_
#define XRTC_NET_DNS_RESOLVER_H_

#include <stdbool.h>
#include <stdint.h>

#include "platform/plat_socket.h"

#ifdef __cplusplus
extern "C" {
#endif

/// @brief 解析结果回调；ok 为 false 时 addr 无意义。
typedef void (*XrtcDnsResolveCb)(bool ok, const XrtcSocketAddress *addr,
                                 void *user);

/// @brief 异步解析 host[:port]；立即返回，完成后在 worker 线程触发 cb。
/// @note 域名解析仅取首个可用结果。
void xrtc_dns_resolve(const char *host, uint16_t port, XrtcDnsResolveCb cb,
                      void *user);

#ifdef __cplusplus
}
#endif

#endif // XRTC_NET_DNS_RESOLVER_H_
