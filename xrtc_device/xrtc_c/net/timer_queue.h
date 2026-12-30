// timer_queue.h — 通用单线程定时器队列。
//
// 线程模型：回调在队列专属调度线程执行；Add/Cancel 可从任意线程调用。
// 所有权：create 返回 owned 指针，与 destroy 配对释放。

#ifndef XRTC_NET_TIMER_QUEUE_H_
#define XRTC_NET_TIMER_QUEUE_H_

#include <stdbool.h>
#include <stdint.h>

typedef struct XrtcTimerQueue XrtcTimerQueue;
typedef uint64_t XrtcTimerId;

/// @brief 定时器回调；user 为注册时传入的指针（borrowed）。
typedef void (*XrtcTimerCb)(void *user);

/// @brief 创建并启动调度线程；失败返回 NULL（owned）。
XrtcTimerQueue *xrtc_tq_create(void);

/// @brief 添加定时器；delay_ms 后首次触发，interval_ms 为 0 时仅触发一次。
/// @return 定时器句柄（>0）；失败返回 0。
XrtcTimerId xrtc_tq_add(XrtcTimerQueue *tq, uint64_t delay_ms,
                        uint64_t interval_ms, XrtcTimerCb cb, void *user);

/// @brief 取消定时器；已被调度的回调仍可能执行一次。
bool xrtc_tq_cancel(XrtcTimerQueue *tq, XrtcTimerId id);

/// @brief 停止调度并等待线程退出；已入队且未触发的回调不再执行。
void xrtc_tq_shutdown(XrtcTimerQueue *tq);

/// @brief = shutdown + 释放本体。
void xrtc_tq_destroy(XrtcTimerQueue *tq);

#endif // XRTC_NET_TIMER_QUEUE_H_
