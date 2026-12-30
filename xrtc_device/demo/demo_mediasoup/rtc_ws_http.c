// rtc_ws_http.c — HTTP GET + WebSocket 服务端/客户端实现（见 rtc_ws_http.h）。

#include "rtc_ws_http.h"

#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
// MSVC 无 strncasecmp（POSIX 扩展），映射到 _strnicmp。
#define strncasecmp _strnicmp
#endif

#include <psa/crypto.h>

#include "platform/plat_socket.h"
#include "platform/plat_thread.h"
#include "util/log.h"
#include "util/random.h"

// ---- 常量 ----

#define RTC_WS_MAX_HEADER_BYTES 16384   // HTTP 头上限（防止恶意长头）
#define RTC_WS_MAX_MESSAGE_BYTES (1u << 20) // 单条消息上限 1 MiB
#define RTC_WS_MAX_CONNS 16             // 服务端并发连接上限（demo 规模）
#define RTC_WS_MAX_PAGES 8              // 注册页面数量上限

static const char kWsGuid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

// ---- base64 编码（仅编码：accept key 与 client key 都是产出侧） ----

static const char kB64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static uint32_t b64_encode(const uint8_t *in, uint32_t in_len, char *out,
                           uint32_t out_cap) {
    uint32_t need = ((in_len + 2) / 3) * 4 + 1;
    if (out_cap < need)
        return 0;
    uint32_t o = 0;
    uint32_t i = 0;
    while (i + 3 <= in_len) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8) |
                     in[i + 2];
        out[o++] = kB64[(v >> 18) & 0x3F];
        out[o++] = kB64[(v >> 12) & 0x3F];
        out[o++] = kB64[(v >> 6) & 0x3F];
        out[o++] = kB64[v & 0x3F];
        i += 3;
    }
    if (i < in_len) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < in_len)
            v |= (uint32_t)in[i + 1] << 8;
        out[o++] = kB64[(v >> 18) & 0x3F];
        out[o++] = kB64[(v >> 12) & 0x3F];
        out[o++] = (i + 1 < in_len) ? kB64[(v >> 6) & 0x3F] : '=';
        out[o++] = '=';
    }
    out[o] = '\0';
    return o;
}

// ---- 小工具 ----

// 从大小写不敏感的 HTTP 头里取指定字段值（截断到 cap，去首尾空白）。
// headers 为完整请求/响应头文本（NUL 结尾）。找不到返回 false。
static bool http_header_get(const char *headers, const char *name,
                            char *out, uint32_t cap) {
    const size_t name_len = strlen(name);
    const char *p = headers;
    while (*p != '\0') {
        // 行首：跳过 CRLF
        while (*p == '\r' || *p == '\n')
            ++p;
        if (*p == '\0')
            break;
        const char *eol = strstr(p, "\r\n");
        const char *end = eol != NULL ? eol : p + strlen(p);
        const char *colon = memchr(p, ':', (size_t)(end - p));
        if (colon != NULL && (size_t)(colon - p) == name_len &&
            strncasecmp(p, name, name_len) == 0) {
            const char *v = colon + 1;
            while (v < end && (*v == ' ' || *v == '\t'))
                ++v;
            uint32_t n = (uint32_t)(end - v);
            if (n >= cap)
                n = cap - 1;
            memcpy(out, v, n);
            out[n] = '\0';
            return true;
        }
        p = end;
    }
    return false;
}

// 阻塞读满 n 字节；提前 EOF/错误返回 false。
static bool recv_exact(XrtcSocketFd fd, uint8_t *buf, uint32_t n) {
    uint32_t off = 0;
    while (off < n) {
        int r = xrtc_socket_recv_tcp(fd, buf + off, n - off);
        if (r <= 0)
            return false;
        off += (uint32_t)r;
    }
    return true;
}

// 读 HTTP 头直到 "\r\n\r\n"；返回总字节数，超限/EOF 返回 0。
// out 保证 NUL 结尾。
static uint32_t read_http_headers(XrtcSocketFd fd, char *out, uint32_t cap) {
    uint32_t off = 0;
    while (off < cap - 1) {
        uint8_t c;
        int r = xrtc_socket_recv_tcp(fd, &c, 1);
        if (r <= 0)
            return 0;
        out[off++] = (char)c;
        if (off >= 4 && memcmp(out + off - 4, "\r\n\r\n", 4) == 0) {
            out[off] = '\0';
            return off;
        }
    }
    return 0;
}

// ---- WebSocket 帧编解码 ----

typedef enum RtcWsFrameKind {
    RTC_WS_FRAME_TEXT,
    RTC_WS_FRAME_CLOSE,
    RTC_WS_FRAME_PING,
    RTC_WS_FRAME_ERROR, // 协议错误/EOF：调用方应断开
} RtcWsFrameKind;

// 发送一帧；mask 为 4 字节 key（客户端用）或 NULL（服务端不 mask）。
static bool ws_send_frame(XrtcSocketFd fd, uint8_t opcode, const uint8_t *data,
                          uint32_t len, const uint8_t *mask_key) {
    uint8_t hdr[10];
    uint32_t hlen = 2;
    hdr[0] = 0x80 | opcode; // FIN=1（控制帧/单帧消息）
    if (len < 126) {
        hdr[1] = (uint8_t)len;
    } else if (len <= 0xFFFF) {
        hdr[1] = 126;
        hdr[2] = (uint8_t)(len >> 8);
        hdr[3] = (uint8_t)(len & 0xFF);
        hlen = 4;
    } else {
        hdr[1] = 127;
        uint64_t l = len;
        for (int i = 0; i < 8; ++i)
            hdr[2 + i] = (uint8_t)(l >> (56 - 8 * i));
        hlen = 10;
    }
    if (mask_key != NULL)
        hdr[1] |= 0x80;
    if (!xrtc_socket_send_all(fd, hdr, hlen))
        return false;
    if (mask_key != NULL) {
        // 拷贝一份异或后发送（调用方缓冲不可改）。
        uint8_t *masked = (uint8_t *)malloc(len > 0 ? len : 1);
        if (masked == NULL)
            return false;
        for (uint32_t i = 0; i < len; ++i)
            masked[i] = data[i] ^ mask_key[i & 3];
        bool ok = xrtc_socket_send_all(fd, mask_key, 4) &&
                  xrtc_socket_send_all(fd, masked, len);
        free(masked);
        return ok;
    }
    return len == 0 || xrtc_socket_send_all(fd, data, len);
}

typedef struct RtcWsFrame {
    RtcWsFrameKind kind;
    uint8_t opcode;       // TEXT 时为原始 opcode（含分帧 continuation）
    bool fin;
    uint8_t *payload;     // owned（cap 按 len+1 分配并 NUL 结尾）
    uint32_t len;
} RtcWsFrame;

// 读取一帧；mask 自动去。返回 false = EOF/错误。
static bool ws_read_frame(XrtcSocketFd fd, bool expect_mask,
                          RtcWsFrame *frame) {
    uint8_t hdr[2];
    if (!recv_exact(fd, hdr, 2))
        return false;
    frame->fin = (hdr[0] & 0x80) != 0;
    frame->opcode = hdr[0] & 0x0F;
    const bool masked = (hdr[1] & 0x80) != 0;
    if (expect_mask && !masked) {
        XRTC_LOGW("[ws] client frame without mask");
        return false;
    }
    uint64_t len = hdr[1] & 0x7F;
    if (len == 126) {
        uint8_t e[2];
        if (!recv_exact(fd, e, 2))
            return false;
        len = ((uint64_t)e[0] << 8) | e[1];
    } else if (len == 127) {
        uint8_t e[8];
        if (!recv_exact(fd, e, 8))
            return false;
        len = 0;
        for (int i = 0; i < 8; ++i)
            len = (len << 8) | e[i];
    }
    if (len > RTC_WS_MAX_MESSAGE_BYTES) {
        XRTC_LOGW("[ws] frame too large: %llu", (unsigned long long)len);
        return false;
    }
    uint8_t mask_key[4] = {0};
    if (masked && !recv_exact(fd, mask_key, 4))
        return false;
    frame->payload = (uint8_t *)malloc((size_t)len + 1);
    if (frame->payload == NULL)
        return false;
    if (len > 0 && !recv_exact(fd, frame->payload, (uint32_t)len)) {
        free(frame->payload);
        return false;
    }
    if (masked) {
        for (uint64_t i = 0; i < len; ++i)
            frame->payload[i] ^= mask_key[i & 3];
    }
    frame->payload[len] = '\0';
    frame->len = (uint32_t)len;
    switch (frame->opcode) {
    case 0x1:
        frame->kind = RTC_WS_FRAME_TEXT;
        break;
    case 0x0: // continuation：按 TEXT 归并（demo 无二进制消息）
        frame->kind = RTC_WS_FRAME_TEXT;
        break;
    case 0x8:
        frame->kind = RTC_WS_FRAME_CLOSE;
        break;
    case 0x9:
        frame->kind = RTC_WS_FRAME_PING;
        break;
    case 0xA: // pong：丢弃
        free(frame->payload);
        return ws_read_frame(fd, expect_mask, frame);
    default:
        XRTC_LOGW("[ws] unknown opcode %u", frame->opcode);
        free(frame->payload);
        return false;
    }
    return true;
}

// 完整消息重组：读帧直到 FIN（分帧支持），控制帧途中处理。
// 成功时 *out_text 为 owned 缓冲（NUL 结尾），*out_len 为字节数。
// 返回 false = 连接应关闭（EOF/close/错误）；*out_close 置位表示收到 close 帧。
static bool ws_read_message(XrtcSocketFd fd, bool expect_mask,
                            uint8_t **out_text, uint32_t *out_len,
                            bool *out_close) {
    uint8_t *buf = NULL;
    uint32_t len = 0;
    uint32_t cap = 0;
    for (;;) {
        RtcWsFrame f;
        memset(&f, 0, sizeof(f));
        if (!ws_read_frame(fd, expect_mask, &f)) {
            free(buf);
            return false;
        }
        if (f.kind == RTC_WS_FRAME_CLOSE) {
            free(f.payload);
            *out_close = true;
            free(buf);
            return false;
        }
        if (f.kind == RTC_WS_FRAME_PING) {
            // 自动回复 pong：客户端角色（expect_mask=false）发出的帧须按 RFC 6455 携带 mask。
            uint8_t pong_mask[4];
            const uint8_t *mask = NULL;
            if (!expect_mask) {
                const uint64_t r = xrtc_random_u64();
                memcpy(pong_mask, &r, 4);
                mask = pong_mask;
            }
            (void)ws_send_frame(fd, 0xA, f.payload, f.len, mask);
            free(f.payload);
            continue;
        }
        if (len + f.len > RTC_WS_MAX_MESSAGE_BYTES) {
            free(f.payload);
            free(buf);
            return false;
        }
        if (len + f.len + 1 > cap) {
            cap = (len + f.len + 1) * 2;
            uint8_t *nb = (uint8_t *)realloc(buf, cap);
            if (nb == NULL) {
                free(f.payload);
                free(buf);
                return false;
            }
            buf = nb;
        }
        memcpy(buf + len, f.payload, f.len);
        len += f.len;
        const bool fin = f.fin;
        free(f.payload);
        if (fin) {
            buf[len] = '\0';
            *out_text = buf;
            *out_len = len;
            return true;
        }
    }
}

// 计算 Sec-WebSocket-Accept：base64(sha1(key + GUID))。
static bool ws_accept_key(const char *key, char *out, uint32_t cap) {
    char input[128];
    const int n = snprintf(input, sizeof(input), "%s%s", key, kWsGuid);
    if (n <= 0 || (size_t)n >= sizeof(input))
        return false;
    uint8_t digest[20];
    size_t dlen = 0;
    if (psa_hash_compute(PSA_ALG_SHA_1, (const uint8_t *)input, (size_t)n,
                         digest, sizeof(digest), &dlen) != PSA_SUCCESS ||
        dlen != sizeof(digest))
        return false;
    return b64_encode(digest, (uint32_t)sizeof(digest), out, cap) > 0;
}

// ---- 服务端 ----

typedef struct RtcWsPage {
    char *path;         // owned
    char *content;      // owned
    char content_type[64];
} RtcWsPage;

typedef struct RtcWsConnSlot {
    RtcWsConn *conn;            // 非 NULL = 槽位占用
    XrtcPlatThread *thread;      // join 句柄（线程退出后仍保留至 destroy）
    bool thread_done;
} RtcWsConnSlot;

struct RtcWsConn {
    RtcWsServer *server;   // borrowed
    XrtcSocketFd fd;
    XrtcPlatMutex send_mu;  // 串行化 send（帧不可交错）
    volatile bool open;     // false = 已关闭（send 拒绝）
};

struct RtcWsServer {
    RtcWsServerCbs cbs;
    void *user;
    XrtcSocketFd listen_fd;
    XrtcPlatThread *accept_thread;
    volatile bool running;
    XrtcPlatMutex mu; // 保护 pages/conns
    RtcWsPage pages[RTC_WS_MAX_PAGES];
    RtcWsConnSlot conns[RTC_WS_MAX_CONNS];
};

// 服务端发 HTTP 响应（无 keep-alive，发完即关）。
static void ws_http_respond(XrtcSocketFd fd, int status, const char *reason,
                            const char *content_type, const char *body) {
    const uint32_t body_len = body != NULL ? (uint32_t)strlen(body) : 0;
    char head[512];
    const int n = snprintf(head, sizeof(head),
                           "HTTP/1.1 %d %s\r\n"
                           "Content-Type: %s\r\n"
                           "Content-Length: %u\r\n"
                           "Connection: close\r\n\r\n",
                           status, reason, content_type, body_len);
    if (n <= 0 || (size_t)n >= sizeof(head))
        return;
    (void)xrtc_socket_send_all(fd, (const uint8_t *)head, (uint32_t)n);
    if (body_len > 0)
        (void)xrtc_socket_send_all(fd, (const uint8_t *)body, body_len);
}

// 服务端 WS 握手：成功返回 true 且 fd 进入帧模式。
static bool ws_server_handshake(XrtcSocketFd fd, const char *headers) {
    char key[128];
    if (!http_header_get(headers, "Sec-WebSocket-Key", key, sizeof(key)))
        return false;
    char accept[32];
    if (!ws_accept_key(key, accept, sizeof(accept)))
        return false;
    char resp[256];
    const int n = snprintf(resp, sizeof(resp),
                           "HTTP/1.1 101 Switching Protocols\r\n"
                           "Upgrade: websocket\r\n"
                           "Connection: Upgrade\r\n"
                           "Sec-WebSocket-Accept: %s\r\n\r\n",
                           accept);
    if (n <= 0 || (size_t)n >= sizeof(resp))
        return false;
    return xrtc_socket_send_all(fd, (const uint8_t *)resp, (uint32_t)n);
}

// 连接 IO 线程：HTTP 分流 → WS 帧循环 → on_close → 归还槽位。
static void ws_conn_thread(void *user) {
    RtcWsConn *conn = (RtcWsConn *)user;
    RtcWsServer *s = conn->server;
    RtcWsConnSlot *slot = NULL;
    {
        // 找自己的槽位（fd 匹配）。
        xrtc_plat_mutex_lock(&s->mu);
        for (int i = 0; i < RTC_WS_MAX_CONNS; ++i) {
            if (s->conns[i].conn == conn) {
                slot = &s->conns[i];
                break;
            }
        }
        xrtc_plat_mutex_unlock(&s->mu);
    }

    char headers[RTC_WS_MAX_HEADER_BYTES];
    if (read_http_headers(conn->fd, headers, sizeof(headers)) == 0)
        goto out;

    // 解析请求行：METHOD PATH HTTP/x
    char method[8] = {0};
    char path[256] = {0};
    if (sscanf(headers, "%7s %255s", method, path) != 2)
        goto out;

    // Upgrade 值需独立缓冲：method 仅 8 字节，"websocket"（9 字符）会被
    // 截断导致分流失败。取值大小写不敏感（RFC 6455 允许任意大小写）。
    char upgrade[32] = {0};
    if (http_header_get(headers, "Upgrade", upgrade, sizeof(upgrade)) &&
        strncasecmp(upgrade, "websocket", 9) == 0) {
        // WebSocket 分流
        if (!ws_server_handshake(conn->fd, headers))
            goto out;
        if (s->cbs.on_open != NULL)
            s->cbs.on_open(conn, s->user);
        bool close_frame = false;
        while (conn->open) {
            uint8_t *text = NULL;
            uint32_t len = 0;
            if (!ws_read_message(conn->fd, true, &text, &len, &close_frame))
                break;
            s->cbs.on_text(conn, (const char *)text, len, s->user);
            free(text);
        }
        if (close_frame && conn->open) {
            // 回 close 帧后断开。
            conn->open = false;
            (void)ws_send_frame(conn->fd, 0x8, NULL, 0, NULL);
        }
        if (s->cbs.on_close != NULL)
            s->cbs.on_close(conn, s->user);
    } else {
        // HTTP GET 分流：精确路径匹配注册页面。
        bool served = false;
        xrtc_plat_mutex_lock(&s->mu);
        for (int i = 0; i < RTC_WS_MAX_PAGES; ++i) {
            if (s->pages[i].path != NULL && strcmp(s->pages[i].path, path) == 0) {
                ws_http_respond(conn->fd, 200, "OK", s->pages[i].content_type,
                                s->pages[i].content);
                served = true;
                break;
            }
        }
        xrtc_plat_mutex_unlock(&s->mu);
        if (!served)
            ws_http_respond(conn->fd, 404, "Not Found", "text/plain", "404");
    }

out:
    conn->open = false;
    xrtc_socket_close(conn->fd);
    if (slot != NULL) {
        xrtc_plat_mutex_lock(&s->mu);
        slot->conn = NULL;
        slot->thread_done = true;
        xrtc_plat_mutex_unlock(&s->mu);
    }
    xrtc_plat_mutex_deinit(&conn->send_mu);
    free(conn);
}

// accept 线程：每连接一个 IO 线程，登记槽位。
static void ws_accept_thread(void *user) {
    RtcWsServer *s = (RtcWsServer *)user;
    while (s->running) {
        XrtcSocketFd fd = xrtc_socket_accept(s->listen_fd, NULL);
        if (fd == XRTC_INVALID_SOCKET_FD)
            break; // listen fd 被 shutdown：退出
        RtcWsConn *conn = NULL;
        bool registered = false;
        xrtc_plat_mutex_lock(&s->mu);
        for (int i = 0; i < RTC_WS_MAX_CONNS; ++i) {
            if (s->conns[i].conn == NULL) {
                conn = (RtcWsConn *)calloc(1, sizeof(*conn));
                if (conn != NULL) {
                    conn->server = s;
                    conn->fd = fd;
                    conn->open = true;
                    xrtc_plat_mutex_init(&conn->send_mu);
                    s->conns[i].conn = conn;
                    s->conns[i].thread_done = false;
                    registered = true;
                }
                break;
            }
        }
        xrtc_plat_mutex_unlock(&s->mu);
        if (!registered || conn == NULL) {
            XRTC_LOGW("[ws] connection table full, dropping");
            xrtc_socket_close(fd);
            free(conn);
            continue;
        }
        // 找到刚登记的槽位建线程。
        RtcWsConnSlot *slot = NULL;
        xrtc_plat_mutex_lock(&s->mu);
        for (int i = 0; i < RTC_WS_MAX_CONNS; ++i) {
            if (s->conns[i].conn == conn) {
                slot = &s->conns[i];
                break;
            }
        }
        xrtc_plat_mutex_unlock(&s->mu);
        if (slot != NULL)
            slot->thread = xrtc_plat_thread_create(ws_conn_thread, conn);
        if (slot == NULL || slot->thread == NULL) {
            xrtc_socket_close(fd);
            free(conn);
        }
    }
}

RtcWsServer *rtc_ws_server_create(const RtcWsServerCbs *cbs, void *user) {
    if (cbs == NULL || cbs->on_text == NULL)
        return NULL;
    RtcWsServer *s = (RtcWsServer *)calloc(1, sizeof(*s));
    if (s == NULL)
        return NULL;
    s->cbs = *cbs;
    s->user = user;
    s->listen_fd = XRTC_INVALID_SOCKET_FD;
    xrtc_plat_mutex_init(&s->mu);
    return s;
}

static void ws_page_free(RtcWsPage *p) {
    free(p->path);
    free(p->content);
    p->path = NULL;
    p->content = NULL;
}

bool rtc_ws_server_set_page(RtcWsServer *s, const char *path,
                             const char *content, const char *content_type) {
    if (s == NULL || path == NULL || content == NULL)
        return false;
    char *path_copy = (char *)malloc(strlen(path) + 1);
    char *content_copy = (char *)malloc(strlen(content) + 1);
    if (path_copy == NULL || content_copy == NULL) {
        free(path_copy);
        free(content_copy);
        return false;
    }
    strcpy(path_copy, path);
    strcpy(content_copy, content);
    xrtc_plat_mutex_lock(&s->mu);
    // 覆盖同路径，否则用空槽。
    for (int i = 0; i < RTC_WS_MAX_PAGES; ++i) {
        if (s->pages[i].path != NULL && strcmp(s->pages[i].path, path) == 0) {
            ws_page_free(&s->pages[i]);
            s->pages[i].path = path_copy;
            s->pages[i].content = content_copy;
            snprintf(s->pages[i].content_type,
                     sizeof(s->pages[i].content_type), "%s",
                     content_type != NULL ? content_type : "text/plain");
            xrtc_plat_mutex_unlock(&s->mu);
            return true;
        }
    }
    for (int i = 0; i < RTC_WS_MAX_PAGES; ++i) {
        if (s->pages[i].path == NULL) {
            s->pages[i].path = path_copy;
            s->pages[i].content = content_copy;
            snprintf(s->pages[i].content_type,
                     sizeof(s->pages[i].content_type), "%s",
                     content_type != NULL ? content_type : "text/plain");
            xrtc_plat_mutex_unlock(&s->mu);
            return true;
        }
    }
    xrtc_plat_mutex_unlock(&s->mu);
    free(path_copy);
    free(content_copy);
    return false;
}

bool rtc_ws_server_start(RtcWsServer *s, uint16_t port) {
    if (s == NULL || s->running)
        return false;
    s->listen_fd = xrtc_socket_create_tcp();
    if (s->listen_fd == XRTC_INVALID_SOCKET_FD)
        return false;
    if (!xrtc_socket_listen_tcp(s->listen_fd, port, 8)) {
        XRTC_LOGE("[ws] bind port %u failed（端口被占用？）", (unsigned)port);
        xrtc_socket_close(s->listen_fd);
        s->listen_fd = XRTC_INVALID_SOCKET_FD;
        return false;
    }
    s->running = true;
    s->accept_thread = xrtc_plat_thread_create(ws_accept_thread, s);
    if (s->accept_thread == NULL) {
        s->running = false;
        xrtc_socket_close(s->listen_fd);
        s->listen_fd = XRTC_INVALID_SOCKET_FD;
        return false;
    }
    XRTC_LOGI("[ws] HTTP/WebSocket listening on %u", (unsigned)port);
    return true;
}

void rtc_ws_server_stop(RtcWsServer *s) {
    if (s == NULL || !s->running)
        return;
    s->running = false;
    // 打断 accept 阻塞。
    xrtc_socket_shutdown(s->listen_fd);
    xrtc_socket_close(s->listen_fd);
    s->listen_fd = XRTC_INVALID_SOCKET_FD;
    // 断开所有活跃连接（shutdown 使各自 recv 返回错误）。
    xrtc_plat_mutex_lock(&s->mu);
    for (int i = 0; i < RTC_WS_MAX_CONNS; ++i) {
        if (s->conns[i].conn != NULL) {
            s->conns[i].conn->open = false;
            xrtc_socket_shutdown(s->conns[i].conn->fd);
        }
    }
    xrtc_plat_mutex_unlock(&s->mu);
}

void rtc_ws_server_destroy(RtcWsServer *s) {
    if (s == NULL)
        return;
    rtc_ws_server_stop(s);
    if (s->accept_thread != NULL)
        xrtc_plat_thread_destroy(s->accept_thread);
    // 汇合连接线程（stop 已断开 fd，线程会自行退出并清空槽位）。
    for (int i = 0; i < RTC_WS_MAX_CONNS; ++i) {
        if (s->conns[i].thread != NULL)
            xrtc_plat_thread_destroy(s->conns[i].thread);
    }
    for (int i = 0; i < RTC_WS_MAX_PAGES; ++i)
        ws_page_free(&s->pages[i]);
    xrtc_plat_mutex_deinit(&s->mu);
    free(s);
}

bool rtc_ws_conn_send_text(RtcWsConn *conn, const char *text, uint32_t len) {
    if (conn == NULL || text == NULL || !conn->open)
        return false;
    xrtc_plat_mutex_lock(&conn->send_mu);
    const bool ok = conn->open &&
                    ws_send_frame(conn->fd, 0x1, (const uint8_t *)text, len,
                                  NULL);
    xrtc_plat_mutex_unlock(&conn->send_mu);
    return ok;
}

void rtc_ws_conn_close(RtcWsConn *conn) {
    if (conn == NULL)
        return;
    xrtc_plat_mutex_lock(&conn->send_mu);
    if (conn->open) {
        conn->open = false;
        (void)ws_send_frame(conn->fd, 0x8, NULL, 0, NULL);
        xrtc_socket_shutdown(conn->fd);
    }
    xrtc_plat_mutex_unlock(&conn->send_mu);
}

// ---- 客户端 ----

struct RtcWsClient {
    XrtcSocketFd fd;
    RtcWsClientCbs cbs;
    void *user;
    XrtcPlatThread *read_thread;
    XrtcPlatMutex send_mu;
    volatile bool open;
};

static void ws_client_read_thread(void *user) {
    RtcWsClient *c = (RtcWsClient *)user;
    if (c->cbs.on_open != NULL)
        c->cbs.on_open(c->user);
    bool close_frame = false;
    while (c->open) {
        uint8_t *text = NULL;
        uint32_t len = 0;
        if (!ws_read_message(c->fd, false, &text, &len, &close_frame))
            break;
        c->cbs.on_text((const char *)text, len, c->user);
        free(text);
    }
    c->open = false;
    if (c->cbs.on_close != NULL)
        c->cbs.on_close(c->user);
}

RtcWsClient *rtc_ws_client_connect(const char *ip, uint16_t port,
                                     const char *path,
                                     const RtcWsClientCbs *cbs, void *user) {
    if (ip == NULL || path == NULL || cbs == NULL || cbs->on_text == NULL)
        return NULL;
    XrtcSocketAddress addr;
    if (!xrtc_addr_from_string(&addr, ip, port))
        return NULL;
    XrtcSocketFd fd = xrtc_socket_create_tcp();
    if (fd == XRTC_INVALID_SOCKET_FD ||
        !xrtc_socket_connect_tcp(fd, &addr)) {
        XRTC_LOGE("[ws] client: tcp connect to %s:%u failed", ip,
                  (unsigned)port);
        xrtc_socket_close(fd);
        return NULL;
    }
    // 16 字节随机 key → base64（demo 用途，splitmix64 足够）。
    uint8_t raw_key[16];
    for (int i = 0; i < 4; ++i) {
        const uint64_t r = xrtc_random_u64();
        memcpy(raw_key + i * 4, &r, 4); // 取低 32 位即可
    }
    char key[32];
    if (b64_encode(raw_key, sizeof(raw_key), key, sizeof(key)) == 0) {
        xrtc_socket_close(fd);
        return NULL;
    }
    char req[512];
    const int n = snprintf(req, sizeof(req),
                           "GET %s HTTP/1.1\r\n"
                           "Host: %s:%u\r\n"
                           "Upgrade: websocket\r\n"
                           "Connection: Upgrade\r\n"
                           "Sec-WebSocket-Key: %s\r\n"
                           "Sec-WebSocket-Version: 13\r\n\r\n",
                           path, ip, (unsigned)port, key);
    if (n <= 0 || (size_t)n >= sizeof(req) ||
        !xrtc_socket_send_all(fd, (const uint8_t *)req, (uint32_t)n)) {
        xrtc_socket_close(fd);
        return NULL;
    }
    char resp[RTC_WS_MAX_HEADER_BYTES];
    if (read_http_headers(fd, resp, sizeof(resp)) == 0 ||
        strstr(resp, " 101") == NULL) {
        XRTC_LOGE("[ws] client: handshake response invalid");
        xrtc_socket_close(fd);
        return NULL;
    }
    RtcWsClient *c = (RtcWsClient *)calloc(1, sizeof(*c));
    if (c == NULL) {
        xrtc_socket_close(fd);
        return NULL;
    }
    c->fd = fd;
    c->cbs = *cbs;
    c->user = user;
    c->open = true;
    xrtc_plat_mutex_init(&c->send_mu);
    c->read_thread = xrtc_plat_thread_create(ws_client_read_thread, c);
    if (c->read_thread == NULL) {
        xrtc_socket_close(fd);
        xrtc_plat_mutex_deinit(&c->send_mu);
        free(c);
        return NULL;
    }
    return c;
}

bool rtc_ws_client_send_text(RtcWsClient *c, const char *text, uint32_t len) {
    if (c == NULL || text == NULL || !c->open)
        return false;
    uint8_t mask_key[4];
    const uint64_t r = xrtc_random_u64();
    memcpy(mask_key, &r, 4);
    xrtc_plat_mutex_lock(&c->send_mu);
    const bool ok = c->open && ws_send_frame(c->fd, 0x1, (const uint8_t *)text,
                                             len, mask_key);
    xrtc_plat_mutex_unlock(&c->send_mu);
    return ok;
}

void rtc_ws_client_close(RtcWsClient *c) {
    if (c == NULL)
        return;
    xrtc_plat_mutex_lock(&c->send_mu);
    if (c->open) {
        c->open = false;
        // close 帧同样必须 mask（RFC 6455 客户端帧一律 mask）。
        uint8_t mask_key[4];
        const uint64_t r = xrtc_random_u64();
        memcpy(mask_key, &r, 4);
        (void)ws_send_frame(c->fd, 0x8, NULL, 0, mask_key);
    }
    xrtc_socket_shutdown(c->fd);
    xrtc_plat_mutex_unlock(&c->send_mu);
    if (c->read_thread != NULL)
        xrtc_plat_thread_destroy(c->read_thread);
    xrtc_socket_close(c->fd);
    xrtc_plat_mutex_deinit(&c->send_mu);
    free(c);
}
