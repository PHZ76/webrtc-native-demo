// rtc_ws_http.h — 轻量 HTTP GET 静态页与 WebSocket（RFC 6455）服务端/客户端。
//
// 协议约束：HTTP 仅支持 GET 精确路径（无 keep-alive/chunked）；WebSocket 支持
// 文本帧分片重组与 ping/pong/close，客户端帧带 mask、服务端帧不 mask。
// 线程模型：回调在连接 IO 线程触发；send 接口线程安全；on_close 返回后 conn 失效。
// 所有权：create/connect 返回 owned，destroy/close 配对释放。

#ifndef RTC_WS_HTTP_H_
#define RTC_WS_HTTP_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- 服务端 ----

typedef struct RtcWsServer RtcWsServer;
typedef struct RtcWsConn RtcWsConn;

typedef void (*RtcWsOnOpenFn)(RtcWsConn *conn, void *user);
/// @brief 收到完整文本消息；text 仅在回调期间有效（非 NUL 结尾，用 len）。
typedef void (*RtcWsOnTextFn)(RtcWsConn *conn, const char *text, uint32_t len,
                               void *user);
typedef void (*RtcWsOnCloseFn)(RtcWsConn *conn, void *user);

typedef struct RtcWsServerCbs {
    RtcWsOnOpenFn on_open;   // 可空
    RtcWsOnTextFn on_text;
    RtcWsOnCloseFn on_close; // 可空
} RtcWsServerCbs;

/// @brief 创建服务器；cbs 拷贝持有。owned：destroy 配对。
RtcWsServer *rtc_ws_server_create(const RtcWsServerCbs *cbs, void *user);
/// @brief 注册 GET 页面（精确路径匹配，如 "/"）；content 拷贝持有，
/// 重复注册覆盖。非线程安全，须在 start 前调用。
bool rtc_ws_server_set_page(RtcWsServer *s, const char *path,
                             const char *content, const char *content_type);
/// @brief 启动监听（独立 accept 线程）；端口被占用返回 false。
bool rtc_ws_server_start(RtcWsServer *s, uint16_t port);
/// @brief 停止监听并断开所有连接；幂等。连接线程在 destroy 时汇合。
void rtc_ws_server_stop(RtcWsServer *s);
/// @brief stop（若未调）+ 汇合所有连接线程 + 释放。
void rtc_ws_server_destroy(RtcWsServer *s);

/// @brief 向连接发送文本帧；线程安全（任意线程可调）。
bool rtc_ws_conn_send_text(RtcWsConn *conn, const char *text, uint32_t len);
/// @brief 主动关闭连接（发 close 帧并断开）；线程安全。
void rtc_ws_conn_close(RtcWsConn *conn);

// ---- 客户端（--self-test 与工具用） ----

typedef struct RtcWsClient RtcWsClient;

typedef void (*RtcWsClientOnOpenFn)(void *user);
typedef void (*RtcWsClientOnTextFn)(const char *text, uint32_t len,
                                     void *user);
typedef void (*RtcWsClientOnCloseFn)(void *user);

typedef struct RtcWsClientCbs {
    RtcWsClientOnOpenFn on_open;   // 可空
    RtcWsClientOnTextFn on_text;
    RtcWsClientOnCloseFn on_close; // 可空
} RtcWsClientCbs;

/// @brief 连接并完成握手；读线程立即启动。失败返回 NULL。
RtcWsClient *rtc_ws_client_connect(const char *ip, uint16_t port,
                                     const char *path,
                                     const RtcWsClientCbs *cbs, void *user);
bool rtc_ws_client_send_text(RtcWsClient *c, const char *text, uint32_t len);
/// @brief 发 close 帧、断开、汇合读线程、释放。
void rtc_ws_client_close(RtcWsClient *c);

#ifdef __cplusplus
}
#endif

#endif // RTC_WS_HTTP_H_
