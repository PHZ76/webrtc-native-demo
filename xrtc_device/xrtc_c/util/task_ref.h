// task_ref.h — 会话控制块（引用计数与存活标记原语）。
//
// 职责：跨线程投递的任务仅持有 TaskRef，destroy 时置 alive=false 避免悬垂回调。
// 线程模型：ref/unref/kill/alive 均为线程安全。
// 所有权：create 返回 owned 且 refs=1；最后一处 release 触发 destroy 回调并释放自身。

#ifndef XRTC_UTIL_TASK_REF_H_
#define XRTC_UTIL_TASK_REF_H_

#include <stdbool.h>

typedef struct XrtcTaskRef XrtcTaskRef;

/// @brief refs 归零时的载荷销毁回调；在最后一处 unref 的线程上同步执行。
typedef void (*XrtcTaskRefDestroyFn)(void *payload);

/// @brief 创建 TaskRef：refs=1、alive=true。
/// @param payload 被保护对象（owned；refs 归零时经 destroy 释放）。
XrtcTaskRef *xrtc_task_ref_create(void *payload, XrtcTaskRefDestroyFn destroy);

/// @brief 引用计数 +1。
void xrtc_task_ref_grab(XrtcTaskRef *tref);

/// @brief 引用计数 -1；归零时执行 destroy(payload) 并释放 TaskRef。
void xrtc_task_ref_release(XrtcTaskRef *tref);

/// @brief 置 alive=false（幂等）；此后投递的任务检查 alive 不再执行回调。
void xrtc_task_ref_kill(XrtcTaskRef *tref);

/// @brief 读取存活标记。
bool xrtc_task_ref_alive(XrtcTaskRef *tref);

/// @brief 读取载荷（borrowed；alive 检查后的访问安全由调用方锁保证）。
void *xrtc_task_ref_payload(XrtcTaskRef *tref);

#endif // XRTC_UTIL_TASK_REF_H_
