// udp_transport.c — 绑定到 EventLoop 的 UDP socket 封装（见 udp_transport.h）。

#include "net/udp_transport.h"

#include <stdlib.h>
#include <string.h>

#include "platform/plat_thread.h"
#include "util/log.h"

struct XrtcUdpTransport {
    XrtcEventLoop *loop;        // borrowed
    XrtcSocketFd fd;
    XrtcElWatchId watch_id;
    XrtcSocketAddress local_addr;
    XrtcUdpOnPacket on_packet;
    void *on_packet_user;
    XrtcPlatMutex mu;
    bool closed;                // mu 保护；Close 后置位，回调/SendTo 失效
};

XrtcUdpTransport *xrtc_udp_create(void) {
    XrtcUdpTransport *t = (XrtcUdpTransport *)calloc(1, sizeof(*t));
    if (t == NULL)
        return NULL;
    t->fd = XRTC_INVALID_SOCKET_FD;
    xrtc_plat_mutex_init(&t->mu);
    return t;
}

// I/O 线程可读回调：非阻塞读空后逐包交付。
static void on_readable(void *user) {
    XrtcUdpTransport *t = (XrtcUdpTransport *)user;
    uint8_t buf[2048];
    for (;;) {
        XrtcSocketAddress from;
        xrtc_plat_mutex_lock(&t->mu);
        if (t->closed) {
            xrtc_plat_mutex_unlock(&t->mu);
            return;
        }
        int n = xrtc_socket_recv_from(t->fd, buf, sizeof(buf), &from);
        XrtcUdpOnPacket cb = t->on_packet;
        void *cb_user = t->on_packet_user;
        xrtc_plat_mutex_unlock(&t->mu);
        if (n <= 0)
            return;
        if (cb == NULL)
            continue;
        cb(buf, (uint32_t)n, &from, cb_user);
    }
}

bool xrtc_udp_bind(XrtcUdpTransport *t, XrtcEventLoop *loop,
                   const XrtcSocketAddress *local_addr, bool reuse_addr) {
    if (t->fd != XRTC_INVALID_SOCKET_FD)
        return false; // 重复 bind

    bool ok = false;
    XrtcSocketFd fd = XRTC_INVALID_SOCKET_FD;
    fd = xrtc_socket_create_udp(xrtc_addr_is_ipv6(local_addr));
    if (fd == XRTC_INVALID_SOCKET_FD)
        goto fail;
    if (!xrtc_socket_bind(fd, local_addr, reuse_addr))
        goto fail;
    if (!xrtc_socket_local_addr(fd, &t->local_addr))
        goto fail;

    t->loop = loop;
    t->fd = fd;
    t->watch_id = xrtc_el_add_read_watch(loop, fd, on_readable, t);
    if (t->watch_id == 0)
        goto fail;
    return true;

fail:
    if (fd != XRTC_INVALID_SOCKET_FD)
        xrtc_socket_close(fd);
    return ok;
}

void xrtc_udp_set_on_packet(XrtcUdpTransport *t, XrtcUdpOnPacket cb, void *user) {
    xrtc_plat_mutex_lock(&t->mu);
    t->on_packet = cb;
    t->on_packet_user = user;
    xrtc_plat_mutex_unlock(&t->mu);
}

bool xrtc_udp_send_to(XrtcUdpTransport *t, const uint8_t *data, uint32_t len,
                      const XrtcSocketAddress *to) {
    xrtc_plat_mutex_lock(&t->mu);
    if (t->closed || t->fd == XRTC_INVALID_SOCKET_FD) {
        xrtc_plat_mutex_unlock(&t->mu);
        return false;
    }
    int n = xrtc_socket_send_to(t->fd, data, len, to);
    xrtc_plat_mutex_unlock(&t->mu);
    if (n < 0) {
        XRTC_LOGD("udp send_to failed (len=%u)", (unsigned)len);
        return false;
    }
    return true;
}

bool xrtc_udp_local_addr(XrtcUdpTransport *t, XrtcSocketAddress *out) {
    xrtc_plat_mutex_lock(&t->mu);
    bool bound = t->fd != XRTC_INVALID_SOCKET_FD && !t->closed;
    if (bound)
        *out = t->local_addr;
    xrtc_plat_mutex_unlock(&t->mu);
    return bound;
}

void xrtc_udp_close(XrtcUdpTransport *t) {
    if (t == NULL)
        return;
    xrtc_plat_mutex_lock(&t->mu);
    if (t->closed) {
        xrtc_plat_mutex_unlock(&t->mu);
        return; // 幂等
    }
    t->closed = true;
    XrtcSocketFd fd = t->fd;
    XrtcElWatchId watch_id = t->watch_id;
    XrtcEventLoop *loop = t->loop;
    t->fd = XRTC_INVALID_SOCKET_FD;
    t->watch_id = 0;
    xrtc_plat_mutex_unlock(&t->mu);

    if (watch_id != 0 && loop != NULL)
        xrtc_el_remove_read_watch(loop, watch_id);
    if (fd != XRTC_INVALID_SOCKET_FD)
        xrtc_socket_close(fd);
}

void xrtc_udp_destroy(XrtcUdpTransport *t) {
    if (t == NULL)
        return;
    xrtc_udp_close(t);
    xrtc_plat_mutex_deinit(&t->mu);
    free(t);
}
