// udp_transport.h — 绑定到 EventLoop 的 UDP socket 封装。
//
// 语义：入站回调在 EventLoop 的 I/O 线程执行；SendTo 可从任意线程调用；
// Close 后延迟交付回调失效，确保不会访问已关闭的 socket。
// 所有权：create 返回 owned 指针，与 destroy 配对释放。

#ifndef XRTC_NET_UDP_TRANSPORT_H_
#define XRTC_NET_UDP_TRANSPORT_H_

#include <stdbool.h>
#include <stdint.h>

#include "net/event_loop.h"
#include "platform/plat_socket.h"

typedef struct XrtcUdpTransport XrtcUdpTransport;

/// @brief 入站数据报回调；在 EventLoop 的 I/O 线程执行。
/// @param data/len 数据报内容（仅在回调期间有效，borrowed）。
/// @param from 来源地址（borrowed，回调期间有效）。
typedef void (*XrtcUdpOnPacket)(const uint8_t *data, uint32_t len,
                                const XrtcSocketAddress *from, void *user);

/// @brief 创建未绑定的 transport；失败返回 NULL（owned）。
XrtcUdpTransport *xrtc_udp_create(void);

/// @brief 绑定 UDP socket 并注册 I/O 监视。
/// @param loop 事件循环（borrowed；须比本 transport 活得久）。
/// @param local_addr 本地地址；端口为 0 时由系统分配。
/// @param reuse_addr 多网卡复用端口时启用 SO_REUSEADDR。
bool xrtc_udp_bind(XrtcUdpTransport *t, XrtcEventLoop *loop,
                   const XrtcSocketAddress *local_addr, bool reuse_addr);

/// @brief 设置入站回调；必须在 bind 后调用。user 为 borrowed。
void xrtc_udp_set_on_packet(XrtcUdpTransport *t, XrtcUdpOnPacket cb, void *user);

/// @brief 发送 UDP 数据报；可从任意线程调用。已关闭时返回 false。
bool xrtc_udp_send_to(XrtcUdpTransport *t, const uint8_t *data, uint32_t len,
                      const XrtcSocketAddress *to);

/// @brief 读取实际绑定的本地地址；未绑定时返回 false。
bool xrtc_udp_local_addr(XrtcUdpTransport *t, XrtcSocketAddress *out);

/// @brief 关闭 socket 并注销监视；幂等。
void xrtc_udp_close(XrtcUdpTransport *t);

/// @brief = close + 释放本体；不得从本 transport 的入站回调中调用。
void xrtc_udp_destroy(XrtcUdpTransport *t);

#endif // XRTC_NET_UDP_TRANSPORT_H_
