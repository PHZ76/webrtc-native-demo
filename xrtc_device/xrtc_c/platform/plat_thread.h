// plat_thread.h — 线程/互斥锁/条件变量薄封装（Win32 / pthread 二选一）。
//
// 线程模型：业务代码一律经本层创建线程与同步原语，不直接碰平台 API。
// 所有权：create 返回 owned 指针，destroy 配对释放；Mutex/CondVar 为
// _init/_deinit 内嵌语义（不分配堆内存）。

#ifndef XRTC_PLAT_THREAD_H_
#define XRTC_PLAT_THREAD_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <pthread.h>
#endif

// ---- 互斥锁 ----

typedef struct XrtcPlatMutex {
#ifdef _WIN32
    CRITICAL_SECTION cs;
#else
    pthread_mutex_t m;
#endif
} XrtcPlatMutex;

void xrtc_plat_mutex_init(XrtcPlatMutex *mu);
// 递归互斥锁（同一线程可重复加锁）：Windows CRITICAL_SECTION 天然递归；POSIX 用 PTHREAD_MUTEX_RECURSIVE。
void xrtc_plat_mutex_init_recursive(XrtcPlatMutex *mu);
void xrtc_plat_mutex_lock(XrtcPlatMutex *mu);
bool xrtc_plat_mutex_trylock(XrtcPlatMutex *mu);
void xrtc_plat_mutex_unlock(XrtcPlatMutex *mu);
void xrtc_plat_mutex_deinit(XrtcPlatMutex *mu);

// ---- 条件变量 ----

typedef struct XrtcPlatCondVar {
#ifdef _WIN32
    CONDITION_VARIABLE cv;
#else
    pthread_cond_t cv;
#endif
} XrtcPlatCondVar;

void xrtc_plat_cv_init(XrtcPlatCondVar *cv);
void xrtc_plat_cv_signal(XrtcPlatCondVar *cv);
void xrtc_plat_cv_broadcast(XrtcPlatCondVar *cv);
// 必须持锁调用，返回时仍持锁（标准条件变量语义）。
void xrtc_plat_cv_wait(XrtcPlatCondVar *cv, XrtcPlatMutex *mu);
// 带超时的等待；ms 毫秒后自动返回（返回时仍持锁）。
void xrtc_plat_cv_wait_timeout(XrtcPlatCondVar *cv, XrtcPlatMutex *mu, uint32_t ms);
void xrtc_plat_cv_deinit(XrtcPlatCondVar *cv);

// ---- 线程 ----

typedef void (*XrtcPlatThreadFn)(void *user);

typedef struct XrtcPlatThread XrtcPlatThread;

// 创建并启动线程；失败返回 NULL（owned）。
XrtcPlatThread *xrtc_plat_thread_create(XrtcPlatThreadFn fn, void *user);
// 等待线程退出并释放句柄；重复调用安全。
void xrtc_plat_thread_destroy(XrtcPlatThread *t);

// 启动自管理线程（fire-and-forget）：线程体自行释放自己的上下文，
// 调用方不持有句柄。name 仅作调试标签，平台不保证可见。
bool xrtc_plat_thread_start_detached(XrtcPlatThreadFn fn, void *user,
                                     const char *name);

// 线程标识：用于 IsInIoThread 之类的"是否在本线程"判定。
typedef struct XrtcPlatThreadId {
#ifdef _WIN32
    DWORD id;
#else
    pthread_t id;
#endif
} XrtcPlatThreadId;

XrtcPlatThreadId xrtc_plat_thread_self_id(void);
bool xrtc_plat_thread_id_equal(XrtcPlatThreadId a, XrtcPlatThreadId b);

#endif // XRTC_PLAT_THREAD_H_
