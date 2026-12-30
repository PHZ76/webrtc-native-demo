// plat_socket.c — UDP socket 与地址薄封装（见 plat_socket.h）。

#include "platform/plat_socket.h"

#include <stdio.h>
#include <string.h>

#ifndef _WIN32
#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#endif

#include "util/log.h"

// ---- 地址 ----

bool xrtc_addr_from_string(XrtcSocketAddress *out, const char *ip, uint16_t port) {
    if (out == NULL || ip == NULL)
        return false;
    memset(out, 0, sizeof(*out));
    struct sockaddr_in *sa4 = (struct sockaddr_in *)&out->ss;
    if (inet_pton(AF_INET, ip, &sa4->sin_addr) == 1) {
        sa4->sin_family = AF_INET;
        sa4->sin_port = htons(port);
        out->len = (socklen_t)sizeof(*sa4);
        return true;
    }
    struct sockaddr_in6 *sa6 = (struct sockaddr_in6 *)&out->ss;
    if (inet_pton(AF_INET6, ip, &sa6->sin6_addr) == 1) {
        sa6->sin6_family = AF_INET6;
        sa6->sin6_port = htons(port);
        out->len = (socklen_t)sizeof(*sa6);
        return true;
    }
    return false;
}

bool xrtc_addr_to_string(const XrtcSocketAddress *addr, char *buf, size_t cap) {
    if (addr == NULL || buf == NULL || cap == 0)
        return false;
    char ip[INET6_ADDRSTRLEN];
    const void *src;
    uint16_t port;
    if (addr->ss.ss_family == AF_INET) {
        const struct sockaddr_in *sa4 = (const struct sockaddr_in *)&addr->ss;
        src = &sa4->sin_addr;
        port = ntohs(sa4->sin_port);
        if (inet_ntop(AF_INET, src, ip, sizeof(ip)) == NULL)
            return false;
        return snprintf(buf, cap, "%s:%u", ip, (unsigned)port) < (int)cap;
    }
    if (addr->ss.ss_family == AF_INET6) {
        const struct sockaddr_in6 *sa6 = (const struct sockaddr_in6 *)&addr->ss;
        src = &sa6->sin6_addr;
        port = ntohs(sa6->sin6_port);
        if (inet_ntop(AF_INET6, src, ip, sizeof(ip)) == NULL)
            return false;
        return snprintf(buf, cap, "[%s]:%u", ip, (unsigned)port) < (int)cap;
    }
    return false;
}

bool xrtc_addr_ip_to_string(const XrtcSocketAddress *addr, char *buf, size_t cap) {
    if (addr == NULL || buf == NULL || cap == 0)
        return false;
    const void *src;
    if (addr->ss.ss_family == AF_INET) {
        src = &((const struct sockaddr_in *)&addr->ss)->sin_addr;
        return inet_ntop(AF_INET, src, buf, (socklen_t)cap) != NULL;
    }
    if (addr->ss.ss_family == AF_INET6) {
        src = &((const struct sockaddr_in6 *)&addr->ss)->sin6_addr;
        return inet_ntop(AF_INET6, src, buf, (socklen_t)cap) != NULL;
    }
    return false;
}

uint16_t xrtc_addr_port(const XrtcSocketAddress *addr) {
    if (addr->ss.ss_family == AF_INET)
        return ntohs(((const struct sockaddr_in *)&addr->ss)->sin_port);
    if (addr->ss.ss_family == AF_INET6)
        return ntohs(((const struct sockaddr_in6 *)&addr->ss)->sin6_port);
    return 0;
}

bool xrtc_addr_is_ipv6(const XrtcSocketAddress *addr) {
    return addr->ss.ss_family == AF_INET6;
}

bool xrtc_addr_equal(const XrtcSocketAddress *a, const XrtcSocketAddress *b) {
    if (a->ss.ss_family != b->ss.ss_family)
        return false;
    if (a->ss.ss_family == AF_INET) {
        const struct sockaddr_in *x = (const struct sockaddr_in *)&a->ss;
        const struct sockaddr_in *y = (const struct sockaddr_in *)&b->ss;
        return x->sin_port == y->sin_port &&
               memcmp(&x->sin_addr, &y->sin_addr, sizeof(x->sin_addr)) == 0;
    }
    if (a->ss.ss_family == AF_INET6) {
        const struct sockaddr_in6 *x = (const struct sockaddr_in6 *)&a->ss;
        const struct sockaddr_in6 *y = (const struct sockaddr_in6 *)&b->ss;
        return x->sin6_port == y->sin6_port &&
               memcmp(&x->sin6_addr, &y->sin6_addr, sizeof(x->sin6_addr)) == 0;
    }
    return false;
}

void xrtc_addr_any(XrtcSocketAddress *out, bool ipv6, uint16_t port) {
    memset(out, 0, sizeof(*out));
    if (!ipv6) {
        struct sockaddr_in *sa4 = (struct sockaddr_in *)&out->ss;
        sa4->sin_family = AF_INET;
        sa4->sin_port = htons(port);
        sa4->sin_addr.s_addr = htonl(INADDR_ANY);
        out->len = (socklen_t)sizeof(*sa4);
    } else {
        struct sockaddr_in6 *sa6 = (struct sockaddr_in6 *)&out->ss;
        sa6->sin6_family = AF_INET6;
        sa6->sin6_port = htons(port);
        sa6->sin6_addr = in6addr_any;
        out->len = (socklen_t)sizeof(*sa6);
    }
}

// ---- 进程级网络初始化 ----

bool xrtc_plat_net_init(void) {
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        XRTC_LOGE("WSAStartup failed: %d", WSAGetLastError());
        return false;
    }
#endif
    return true;
}

void xrtc_plat_net_deinit(void) {
#ifdef _WIN32
    WSACleanup();
#endif
}

// ---- UDP socket 原语 ----

static void set_nonblocking(XrtcSocketFd fd) {
#ifdef _WIN32
    u_long mode = 1;
    ioctlsocket(fd, FIONBIO, &mode);
#else
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0)
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
#endif
}

XrtcSocketFd xrtc_socket_create_udp(bool ipv6) {
    XrtcSocketFd fd = socket(ipv6 ? AF_INET6 : AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd == XRTC_INVALID_SOCKET_FD)
        return fd;
    if (ipv6) {
        // 双栈：同时接收 IPv4 映射地址。
        int off = 0;
        (void)setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, (const char *)&off, sizeof(off));
    }
    set_nonblocking(fd);
    return fd;
}

bool xrtc_socket_bind(XrtcSocketFd fd, const XrtcSocketAddress *addr, bool reuse_addr) {
    if (reuse_addr) {
        int on = 1;
        if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&on, sizeof(on)) != 0)
            return false;
    }
    return bind(fd, (const struct sockaddr *)&addr->ss, addr->len) == 0;
}

bool xrtc_socket_local_addr(XrtcSocketFd fd, XrtcSocketAddress *out) {
    out->len = (socklen_t)sizeof(out->ss);
    return getsockname(fd, (struct sockaddr *)&out->ss, &out->len) == 0;
}

int xrtc_socket_send_to(XrtcSocketFd fd, const uint8_t *data, uint32_t len,
                        const XrtcSocketAddress *to) {
    int n = sendto(fd, (const char *)data, (int)len, 0,
                   (const struct sockaddr *)&to->ss, to->len);
    return n;
}

int xrtc_socket_recv_from(XrtcSocketFd fd, uint8_t *buf, uint32_t cap,
                          XrtcSocketAddress *from) {
    if (from != NULL)
        from->len = (socklen_t)sizeof(from->ss);
    struct sockaddr_storage *dst = from != NULL ? &from->ss : NULL;
    socklen_t *dlen = from != NULL ? &from->len : NULL;
    int n = recvfrom(fd, (char *)buf, (int)cap, 0, (struct sockaddr *)dst, dlen);
    if (n < 0) {
#ifdef _WIN32
        if (WSAGetLastError() == WSAEWOULDBLOCK)
            return 0;
#else
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return 0;
#endif
        return -1;
    }
    return n;
}

void xrtc_socket_close(XrtcSocketFd fd) {
    if (fd == XRTC_INVALID_SOCKET_FD)
        return;
#ifdef _WIN32
    closesocket(fd);
#else
    close(fd);
#endif
}

// ---- TCP socket 原语 ----

XrtcSocketFd xrtc_socket_create_tcp(void) {
    return socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
}

bool xrtc_socket_listen_tcp(XrtcSocketFd fd, uint16_t port, int backlog) {
#ifdef _WIN32
    BOOL exclusive = TRUE;
    if (setsockopt(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&exclusive,
                   sizeof(exclusive)) != 0)
        return false;
#else
    int on = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&on,
                   sizeof(on)) != 0)
        return false;
#endif
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (const struct sockaddr *)&sa, (socklen_t)sizeof(sa)) != 0)
        return false;
    return listen(fd, backlog) == 0;
}

XrtcSocketFd xrtc_socket_accept(XrtcSocketFd listen_fd,
                                XrtcSocketAddress *out_peer) {
    struct sockaddr_storage ss;
    socklen_t len = (socklen_t)sizeof(ss);
    XrtcSocketFd c = accept(listen_fd, (struct sockaddr *)&ss, &len);
    if (c == XRTC_INVALID_SOCKET_FD)
        return c;
    if (out_peer != NULL) {
        memcpy(&out_peer->ss, &ss, len);
        out_peer->len = len;
    }
    return c;
}

bool xrtc_socket_connect_tcp(XrtcSocketFd fd, const XrtcSocketAddress *addr) {
    return connect(fd, (const struct sockaddr *)&addr->ss, addr->len) == 0;
}

bool xrtc_socket_send_all(XrtcSocketFd fd, const uint8_t *data, uint32_t len) {
    uint32_t off = 0;
    while (off < len) {
        int n = send(fd, (const char *)data + off, (int)(len - off), 0);
        if (n <= 0)
            return false;
        off += (uint32_t)n;
    }
    return true;
}

int xrtc_socket_recv_tcp(XrtcSocketFd fd, uint8_t *buf, uint32_t cap) {
    int n = recv(fd, (char *)buf, (int)cap, 0);
    if (n < 0)
        return -1;
    return n; // 0 = 对端有序关闭
}

void xrtc_socket_shutdown(XrtcSocketFd fd) {
    if (fd == XRTC_INVALID_SOCKET_FD)
        return;
#ifdef _WIN32
    (void)shutdown(fd, SD_BOTH);
#else
    (void)shutdown(fd, SHUT_RDWR);
#endif
}
