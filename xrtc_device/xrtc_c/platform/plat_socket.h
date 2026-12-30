// plat_socket.h — UDP/TCP socket 与网络地址薄封装。
//
// UDP 路径支持 IPv4/IPv6 双栈与非阻塞收发；TCP 路径仅用于信令传输（阻塞模型）。
// 所有权：create 返回的句柄由调用方持有，需与 xrtc_socket_close 配对关闭。

#ifndef XRTC_PLAT_SOCKET_H_
#define XRTC_PLAT_SOCKET_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#include <netinet/in.h>
#endif

#include "platform/plat_thread.h"

#ifdef _WIN32
typedef SOCKET XrtcSocketFd;
#define XRTC_INVALID_SOCKET_FD INVALID_SOCKET
#else
typedef int XrtcSocketFd;
#define XRTC_INVALID_SOCKET_FD (-1)
#endif

// ---- 地址 ----

/// @brief UDP 端点地址（IPv4 或 IPv6）。
typedef struct XrtcSocketAddress {
    struct sockaddr_storage ss;
    socklen_t len;
} XrtcSocketAddress;

/// @brief 从 "ip[:port]" 或 ip + port 构造地址；ip 为点分十进制或 IPv6 文本。
/// @return 解析失败返回 false。
bool xrtc_addr_from_string(XrtcSocketAddress *out, const char *ip, uint16_t port);

/// @brief 格式化为 "ip:port"（IPv6 为 "[ip]:port"）写入 buf。
/// @return 成功返回 true（buf 被 NUL 结尾截断保证）。
bool xrtc_addr_to_string(const XrtcSocketAddress *addr, char *buf, size_t cap);

/// @brief 仅格式化 IP 部分（不含端口）写入 buf（用于 SDP candidate 地址字段）。
/// @return 成功返回 true（buf 被 NUL 结尾截断保证）。
bool xrtc_addr_ip_to_string(const XrtcSocketAddress *addr, char *buf, size_t cap);

uint16_t xrtc_addr_port(const XrtcSocketAddress *addr);
bool xrtc_addr_is_ipv6(const XrtcSocketAddress *addr);
/// @brief 同族且 ip/port 相同。
bool xrtc_addr_equal(const XrtcSocketAddress *a, const XrtcSocketAddress *b);
/// @brief 清零并把端口设为 port 的"任意地址"（0.0.0.0 或 ::）。
void xrtc_addr_any(XrtcSocketAddress *out, bool ipv6, uint16_t port);

// ---- 进程级网络初始化（Windows WSAStartup；POSIX 空操作） ----

bool xrtc_plat_net_init(void);
void xrtc_plat_net_deinit(void);

// ---- UDP socket 原语 ----

/// @brief 创建非阻塞 UDP socket；ipv6 双栈（同时收 v4 映射地址）。
XrtcSocketFd xrtc_socket_create_udp(bool ipv6);
/// @brief 绑定；addr->len 为 0 视作未设置，失败返回 false。
bool xrtc_socket_bind(XrtcSocketFd fd, const XrtcSocketAddress *addr, bool reuse_addr);
/// @brief 读取实际绑定的本地地址（含系统分配端口）。
bool xrtc_socket_local_addr(XrtcSocketFd fd, XrtcSocketAddress *out);
/// @brief 发送数据报；返回发送字节数，失败返回 -1（EAGAIN 也返回 -1）。
int xrtc_socket_send_to(XrtcSocketFd fd, const uint8_t *data, uint32_t len,
                        const XrtcSocketAddress *to);
/// @brief 接收数据报；返回字节数，无数据（非阻塞空转）返回 0，硬错误返回 -1。
int xrtc_socket_recv_from(XrtcSocketFd fd, uint8_t *buf, uint32_t cap,
                          XrtcSocketAddress *from);
void xrtc_socket_close(XrtcSocketFd fd);

// ---- TCP socket 原语（demo 的 HTTP/WebSocket 信令用；阻塞模型） ----

/// @brief 创建阻塞 TCP socket（IPv4）。
XrtcSocketFd xrtc_socket_create_tcp(void);
/// @brief 绑定并 listen。Windows 用 SO_EXCLUSIVEADDRUSE（端口被占用时直接
/// bind 失败，避免残留进程静默分走连接），POSIX 用 SO_REUSEADDR。
bool xrtc_socket_listen_tcp(XrtcSocketFd fd, uint16_t port, int backlog);
/// @brief 阻塞 accept；失败/被 shutdown 打断返回 XRTC_INVALID_SOCKET_FD。
XrtcSocketFd xrtc_socket_accept(XrtcSocketFd listen_fd,
                                XrtcSocketAddress *out_peer);
/// @brief 阻塞 connect；addr 为 ip+port 文本解析结果。
bool xrtc_socket_connect_tcp(XrtcSocketFd fd, const XrtcSocketAddress *addr);
/// @brief 循环 send 直到发完；出错返回 false（对端关闭/中断）。
bool xrtc_socket_send_all(XrtcSocketFd fd, const uint8_t *data, uint32_t len);
/// @brief 阻塞 recv；>0 字节数，0 = 对端有序关闭，-1 = 错误/被打断。
int xrtc_socket_recv_tcp(XrtcSocketFd fd, uint8_t *buf, uint32_t cap);
/// @brief shutdown(SHUT_RDWR)：让阻塞中的 accept/recv 立即返回错误（stop 用）。
void xrtc_socket_shutdown(XrtcSocketFd fd);

#endif // XRTC_PLAT_SOCKET_H_
