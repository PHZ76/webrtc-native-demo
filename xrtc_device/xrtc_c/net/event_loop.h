// event_loop.h — 单线程 I/O 事件循环。
//
// 职责：socket 可读事件、任务投递与定时器，全部在专属 I/O 线程执行回调。
// 注册、投递和销毁可从任意线程调用；destroy 返回后 I/O 线程已退出。
// 所有权：create 返回 owned 指针，与 destroy 配对释放。

#ifndef XRTC_NET_EVENT_LOOP_H_
#define XRTC_NET_EVENT_LOOP_H_

#include <stdbool.h>
#include <stdint.h>

#include "platform/plat_socket.h"

typedef struct XrtcEventLoop XrtcEventLoop;
typedef uint64_t XrtcElWatchId;
typedef uint64_t XrtcElTimerId;

/// @brief 事件回调（可读/任务/定时器统一形态）；user 为注册时传入（borrowed）。
typedef void (*XrtcElCb)(void *user);

/// @brief 创建并启动 I/O 线程；失败返回 NULL（owned）。
XrtcEventLoop *xrtc_el_create(void);

/// @brief 停止 I/O 线程并释放本体；已在执行的回调不受影响。
void xrtc_el_destroy(XrtcEventLoop *loop);

/// @brief 异步投递任务到 I/O 线程；已停止时返回 false。
bool xrtc_el_post(XrtcEventLoop *loop, XrtcElCb cb, void *user);

/// @brief 在 I/O 线程执行任务并等待完成。
/// @warning 不得从 I/O 线程调用，否则死锁。
bool xrtc_el_run_wait(XrtcEventLoop *loop, XrtcElCb cb, void *user);

/// @brief 注册 socket 可读回调；回调在 I/O 线程执行。返回监视句柄（>0）。
XrtcElWatchId xrtc_el_add_read_watch(XrtcEventLoop *loop, XrtcSocketFd fd,
                                     XrtcElCb cb, void *user);

/// @brief 注销可读监视；非 I/O 线程等待该监视的在途回调结束，调用时不得持有回调所需的锁。
void xrtc_el_remove_read_watch(XrtcEventLoop *loop, XrtcElWatchId id);

/// @brief 添加定时器；interval_ms 为 0 时只触发一次。返回句柄（>0）。
XrtcElTimerId xrtc_el_add_timer(XrtcEventLoop *loop, uint64_t delay_ms,
                                uint64_t interval_ms, XrtcElCb cb, void *user);

/// @brief 取消定时器；已经开始执行的回调不会被中断。
bool xrtc_el_cancel_timer(XrtcEventLoop *loop, XrtcElTimerId id);

/// @brief 当前调用线程是否为该 loop 的 I/O 线程。
bool xrtc_el_in_io_thread(XrtcEventLoop *loop);

#endif // XRTC_NET_EVENT_LOOP_H_
