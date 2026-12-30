// dns_resolver.c — 异步 DNS 解析器实现：每请求一个 detach 线程执行
// getaddrinfo。嵌入式目标线程开销敏感时可改为单 worker 队列，接口不变。

#include "net/dns_resolver.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <netdb.h>
#endif

#include "platform/plat_thread.h"
#include "util/log.h"

typedef struct DnsJob {
    char host[256];
    uint16_t port;
    XrtcDnsResolveCb cb;
    void *user;
} DnsJob;

static void dns_worker(void *arg) {
    DnsJob *job = (DnsJob *)arg;
    char port_str[8];
    snprintf(port_str, sizeof(port_str), "%u", job->port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;

    struct addrinfo *res = NULL;
    XrtcSocketAddress addr;
    memset(&addr, 0, sizeof(addr));
    bool ok = false;
    if (getaddrinfo(job->host, port_str, &hints, &res) == 0 && res != NULL) {
        if (res->ai_addrlen <= sizeof(addr.ss)) {
            memcpy(&addr.ss, res->ai_addr, res->ai_addrlen);
            addr.len = (socklen_t)res->ai_addrlen;
            ok = true;
        }
        freeaddrinfo(res);
    }
    job->cb(ok, ok ? &addr : NULL, job->user);
    free(job);
}

void xrtc_dns_resolve(const char *host, uint16_t port, XrtcDnsResolveCb cb,
                      void *user) {
    DnsJob *job = (DnsJob *)calloc(1, sizeof(DnsJob));
    if (job == NULL) {
        cb(false, NULL, user);
        return;
    }
    snprintf(job->host, sizeof(job->host), "%s", host);
    job->port = port;
    job->cb = cb;
    job->user = user;
    if (!xrtc_plat_thread_start_detached(dns_worker, job, "xrtc-dns")) {
        XRTC_LOGW("dns: start worker thread failed");
        free(job);
        cb(false, NULL, user);
    }
}
