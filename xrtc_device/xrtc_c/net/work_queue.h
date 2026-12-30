// work_queue.h — 支持 TaskRef 存活检查的串行任务队列。
//
// 职责：将任务安全交付到专属串行线程；任务可携带 TaskRef，执行前检查 alive 标记避免悬垂回调。
// 线程模型：post 可从任意线程调用；任务在队列专属线程上按序执行。
// 所有权：create 返回 owned 指针，与 destroy 配对释放。

#ifndef XRTC_NET_WORK_QUEUE_H_
#define XRTC_NET_WORK_QUEUE_H_

#include <stdbool.h>

#include "util/task_ref.h"

typedef struct XrtcWorkQueue XrtcWorkQueue;

/// @brief 任务回调；arg 为入队时传入的指针（borrowed）。
typedef void (*XrtcWorkQueueTaskFn)(void *arg);

/// @brief 创建并启动队列线程；失败返回 NULL（owned）。
XrtcWorkQueue *xrtc_work_queue_create(void);

/// @brief 投递任务。
/// @param tref 会话控制块（borrowed；入队时内部 ref，可为 NULL 表示不检查
/// 存活标记——仅限任务自带生命周期保证的场景）。
/// @return 队列已停止或参数非法时返回 false。
bool xrtc_work_queue_post(XrtcWorkQueue *q, XrtcTaskRef *tref, XrtcWorkQueueTaskFn fn, void *arg);

/// @brief 拒绝后续任务、排空已入队任务（跳过 alive=false 的任务）并等待
/// 线程退出。
void xrtc_work_queue_shutdown(XrtcWorkQueue *q);

/// @brief = shutdown + 释放本体。重复调用安全（NULL 与已销毁均不动作）。
void xrtc_work_queue_destroy(XrtcWorkQueue *q);

#endif // XRTC_NET_WORK_QUEUE_H_
