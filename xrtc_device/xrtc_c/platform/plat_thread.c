// plat_thread.c — 线程/互斥锁/条件变量薄封装（见 plat_thread.h）。

#include "platform/plat_thread.h"

#include <stdlib.h>
#include <stdint.h>
#include <time.h>

// ---- 互斥锁 ----

void xrtc_plat_mutex_init(XrtcPlatMutex *mu) {
#ifdef _WIN32
    InitializeCriticalSection(&mu->cs);
#else
    pthread_mutex_init(&mu->m, NULL);
#endif
}

void xrtc_plat_mutex_init_recursive(XrtcPlatMutex *mu) {
#ifdef _WIN32
    InitializeCriticalSection(&mu->cs);
#else
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&mu->m, &attr);
    pthread_mutexattr_destroy(&attr);
#endif
}

void xrtc_plat_mutex_lock(XrtcPlatMutex *mu) {
#ifdef _WIN32
    EnterCriticalSection(&mu->cs);
#else
    pthread_mutex_lock(&mu->m);
#endif
}

bool xrtc_plat_mutex_trylock(XrtcPlatMutex *mu) {
#ifdef _WIN32
    return TryEnterCriticalSection(&mu->cs) != 0;
#else
    return pthread_mutex_trylock(&mu->m) == 0;
#endif
}

void xrtc_plat_mutex_unlock(XrtcPlatMutex *mu) {
#ifdef _WIN32
    LeaveCriticalSection(&mu->cs);
#else
    pthread_mutex_unlock(&mu->m);
#endif
}

void xrtc_plat_mutex_deinit(XrtcPlatMutex *mu) {
#ifdef _WIN32
    DeleteCriticalSection(&mu->cs);
#else
    pthread_mutex_destroy(&mu->m);
#endif
}

// ---- 条件变量 ----

void xrtc_plat_cv_init(XrtcPlatCondVar *cv) {
#ifdef _WIN32
    InitializeConditionVariable(&cv->cv);
#else
    pthread_cond_init(&cv->cv, NULL);
#endif
}

void xrtc_plat_cv_signal(XrtcPlatCondVar *cv) {
#ifdef _WIN32
    WakeConditionVariable(&cv->cv);
#else
    pthread_cond_signal(&cv->cv);
#endif
}

void xrtc_plat_cv_broadcast(XrtcPlatCondVar *cv) {
#ifdef _WIN32
    WakeAllConditionVariable(&cv->cv);
#else
    pthread_cond_broadcast(&cv->cv);
#endif
}

void xrtc_plat_cv_wait(XrtcPlatCondVar *cv, XrtcPlatMutex *mu) {
#ifdef _WIN32
    SleepConditionVariableCS(&cv->cv, &mu->cs, INFINITE);
#else
    pthread_cond_wait(&cv->cv, &mu->m);
#endif
}

void xrtc_plat_cv_wait_timeout(XrtcPlatCondVar *cv, XrtcPlatMutex *mu, uint32_t ms) {
#ifdef _WIN32
    SleepConditionVariableCS(&cv->cv, &mu->cs, ms);
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_nsec -= 1000000000L;
        ++ts.tv_sec;
    }
    (void)pthread_cond_timedwait(&cv->cv, &mu->m, &ts);
#endif
}

void xrtc_plat_cv_deinit(XrtcPlatCondVar *cv) {
    // Win32 CONDITION_VARIABLE 与 pthread_cond_destroy 均不阻塞、无资源回收需求
#ifdef _WIN32
    (void)cv;
#else
    pthread_cond_destroy(&cv->cv);
#endif
}

// ---- 线程 ----

struct XrtcPlatThread {
    XrtcPlatThreadFn fn;
    void *user;
#ifdef _WIN32
    HANDLE handle;
#else
    pthread_t handle;
    bool started;
#endif
};

#ifdef _WIN32
static DWORD WINAPI ThreadEntry(LPVOID arg) {
    XrtcPlatThread *t = (XrtcPlatThread *)arg;
    t->fn(t->user);
    return 0;
}
#else
static void *ThreadEntry(void *arg) {
    XrtcPlatThread *t = (XrtcPlatThread *)arg;
    t->fn(t->user);
    return NULL;
}
#endif

XrtcPlatThread *xrtc_plat_thread_create(XrtcPlatThreadFn fn, void *user) {
    XrtcPlatThread *t = (XrtcPlatThread *)calloc(1, sizeof(*t));
    if (t == NULL)
        return NULL;
    t->fn = fn;
    t->user = user;
#ifdef _WIN32
    t->handle = CreateThread(NULL, 0, ThreadEntry, t, 0, NULL);
    if (t->handle == NULL) {
        free(t);
        return NULL;
    }
#else
    if (pthread_create(&t->handle, NULL, ThreadEntry, t) != 0) {
        free(t);
        return NULL;
    }
    t->started = true;
#endif
    return t;
}

void xrtc_plat_thread_destroy(XrtcPlatThread *t) {
    if (t == NULL)
        return;
#ifdef _WIN32
    WaitForSingleObject(t->handle, INFINITE);
    CloseHandle(t->handle);
#else
    if (t->started)
        pthread_join(t->handle, NULL);
#endif
    free(t);
}

// ---- detached 线程（自管理，无句柄回流） ----

typedef struct DetachedThreadCtx {
    XrtcPlatThreadFn fn;
    void *user;
} DetachedThreadCtx;

#ifdef _WIN32
static DWORD WINAPI DetachedEntry(LPVOID arg) {
    DetachedThreadCtx *ctx = (DetachedThreadCtx *)arg;
    ctx->fn(ctx->user);
    free(ctx);
    return 0;
}
#else
static void *DetachedEntry(void *arg) {
    DetachedThreadCtx *ctx = (DetachedThreadCtx *)arg;
    ctx->fn(ctx->user);
    free(ctx);
    return NULL;
}
#endif

bool xrtc_plat_thread_start_detached(XrtcPlatThreadFn fn, void *user,
                                     const char *name) {
    (void)name;
    DetachedThreadCtx *ctx =
        (DetachedThreadCtx *)calloc(1, sizeof(*ctx));
    if (ctx == NULL)
        return false;
    ctx->fn = fn;
    ctx->user = user;
#ifdef _WIN32
    HANDLE h = CreateThread(NULL, 0, DetachedEntry, ctx, 0, NULL);
    if (h == NULL) {
        free(ctx);
        return false;
    }
    CloseHandle(h);
#else
    pthread_t tid;
    if (pthread_create(&tid, NULL, DetachedEntry, ctx) != 0) {
        free(ctx);
        return false;
    }
    pthread_detach(tid);
#endif
    return true;
}

XrtcPlatThreadId xrtc_plat_thread_self_id(void) {
    XrtcPlatThreadId id;
#ifdef _WIN32
    id.id = GetCurrentThreadId();
#else
    id.id = pthread_self();
#endif
    return id;
}

bool xrtc_plat_thread_id_equal(XrtcPlatThreadId a, XrtcPlatThreadId b) {
#ifdef _WIN32
    return a.id == b.id;
#else
    return pthread_equal(a.id, b.id) != 0;
#endif
}
