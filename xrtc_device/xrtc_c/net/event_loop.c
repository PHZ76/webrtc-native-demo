// event_loop.c — 单线程 I/O 事件循环实现（见 event_loop.h）。
//
// watches/timers/tasks 经互斥锁保护；select 前快照 fd 集与最早到期时刻，
// select 后先解锁再执行回调，避免持锁回调导致死锁。
// 唤醒机制：POSIX 使用 pipe，Windows 使用 UDP 环回 socket 对。

#include "net/event_loop.h"

#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#else
#include <ws2tcpip.h>
#endif

#include "platform/plat_thread.h"
#include "platform/plat_time.h"
#include "util/log.h"

typedef struct ElTask {
    XrtcElCb cb;
    void *user;
} ElTask;

typedef struct ElWatch {
    XrtcElWatchId id;
    XrtcSocketFd fd;
    XrtcElCb cb;
    void *user;
    bool removed;
} ElWatch;

typedef struct ElTimer {
    XrtcElTimerId id;
    uint64_t deadline_ms;
    uint64_t interval_ms;
    XrtcElCb cb;
    void *user;
    bool canceled;
} ElTimer;

struct XrtcEventLoop {
    XrtcPlatMutex mu;
    XrtcPlatCondVar watch_cv;
    XrtcElWatchId active_watch_id;
    XrtcPlatThread *thread;
    XrtcPlatThreadId io_thread_id;
    bool io_thread_ready;
    bool running;
    bool accepting;

    ElTask *tasks;
    size_t task_count;
    size_t task_capacity;

    ElWatch *watches;
    size_t watch_count;
    size_t watch_capacity;
    XrtcElWatchId next_watch_id;

    ElTimer *timers;
    size_t timer_count;
    size_t timer_capacity;
    XrtcElTimerId next_timer_id;

#ifdef _WIN32
    SOCKET wake_rx;              // UDP 环回读端
    SOCKET wake_tx;              // UDP 环回写端
    struct sockaddr_in wake_addr;
#else
    int wake_fds[2];             // pipe：wake_fds[1] 写、wake_fds[0] 读
#endif
};

// ---- 唤醒 ----

static bool wakeup_create(XrtcEventLoop *loop) {
#ifdef _WIN32
    XrtcSocketAddress addr;
    xrtc_addr_any(&addr, false, 0);
    loop->wake_rx = xrtc_socket_create_udp(false);
    if (loop->wake_rx == XRTC_INVALID_SOCKET_FD)
        return false;
    if (!xrtc_socket_bind(loop->wake_rx, &addr, false)) {
        xrtc_socket_close(loop->wake_rx);
        return false;
    }
    XrtcSocketAddress local;
    if (!xrtc_socket_local_addr(loop->wake_rx, &local)) {
        xrtc_socket_close(loop->wake_rx);
        return false;
    }
    // select 只认 socket；写端向读端实际绑定地址发 UDP 唤醒字节。
    memcpy(&loop->wake_addr, &local.ss, sizeof(struct sockaddr_in));
    loop->wake_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    loop->wake_tx = xrtc_socket_create_udp(false);
    if (loop->wake_tx == XRTC_INVALID_SOCKET_FD) {
        xrtc_socket_close(loop->wake_rx);
        return false;
    }
    return true;
#else
    if (pipe(loop->wake_fds) != 0)
        return false;
    for (int i = 0; i < 2; ++i) {
        int flags = fcntl(loop->wake_fds[i], F_GETFL, 0);
        if (flags >= 0)
            (void)fcntl(loop->wake_fds[i], F_SETFL, flags | O_NONBLOCK);
    }
    return true;
#endif
}

static void wakeup_signal(XrtcEventLoop *loop) {
#ifdef _WIN32
    const uint8_t b = 0xFF;
    XrtcSocketAddress to;
    memset(&to, 0, sizeof(to));
    memcpy(&to.ss, &loop->wake_addr, sizeof(struct sockaddr_in));
    to.len = (socklen_t)sizeof(struct sockaddr_in);
    (void)xrtc_socket_send_to(loop->wake_tx, &b, 1, &to);
#else
    const uint8_t b = 0xFF;
    ssize_t n = write(loop->wake_fds[1], &b, 1);
    (void)n;
#endif
}

static void wakeup_drain(XrtcEventLoop *loop) {
    uint8_t buf[64];
#ifdef _WIN32
    while (xrtc_socket_recv_from(loop->wake_rx, buf, sizeof(buf), NULL) > 0) {
    }
#else
    while (read(loop->wake_fds[0], buf, sizeof(buf)) > 0) {
    }
#endif
}

static void wakeup_close(XrtcEventLoop *loop) {
#ifdef _WIN32
    xrtc_socket_close(loop->wake_rx);
    xrtc_socket_close(loop->wake_tx);
#else
    close(loop->wake_fds[0]);
    close(loop->wake_fds[1]);
#endif
}

// ---- 动态数组维护 ----

static bool push_task(XrtcEventLoop *loop, XrtcElCb cb, void *user) {
    if (loop->task_count == loop->task_capacity) {
        size_t new_cap = loop->task_capacity == 0 ? 16 : loop->task_capacity * 2;
        ElTask *p = (ElTask *)realloc(loop->tasks, new_cap * sizeof(ElTask));
        if (p == NULL)
            return false;
        loop->tasks = p;
        loop->task_capacity = new_cap;
    }
    loop->tasks[loop->task_count].cb = cb;
    loop->tasks[loop->task_count].user = user;
    ++loop->task_count;
    return true;
}

static bool push_watch(XrtcEventLoop *loop, ElWatch w) {
    if (loop->watch_count == loop->watch_capacity) {
        size_t new_cap = loop->watch_capacity == 0 ? 8 : loop->watch_capacity * 2;
        ElWatch *p = (ElWatch *)realloc(loop->watches, new_cap * sizeof(ElWatch));
        if (p == NULL)
            return false;
        loop->watches = p;
        loop->watch_capacity = new_cap;
    }
    loop->watches[loop->watch_count++] = w;
    return true;
}

static bool push_timer(XrtcEventLoop *loop, ElTimer t) {
    if (loop->timer_count == loop->timer_capacity) {
        size_t new_cap = loop->timer_capacity == 0 ? 8 : loop->timer_capacity * 2;
        ElTimer *p = (ElTimer *)realloc(loop->timers, new_cap * sizeof(ElTimer));
        if (p == NULL)
            return false;
        loop->timers = p;
        loop->timer_capacity = new_cap;
    }
    loop->timers[loop->timer_count++] = t;
    return true;
}

// 压缩数组：去掉 removed/canceled 条目（重建快照时惰性清理）。
static void compact_arrays(XrtcEventLoop *loop) {
    size_t w = 0;
    for (size_t i = 0; i < loop->watch_count; ++i) {
        if (!loop->watches[i].removed)
            loop->watches[w++] = loop->watches[i];
    }
    loop->watch_count = w;
    w = 0;
    for (size_t i = 0; i < loop->timer_count; ++i) {
        if (!loop->timers[i].canceled)
            loop->timers[w++] = loop->timers[i];
    }
    loop->timer_count = w;
}

// ---- I/O 线程主循环 ----

static void io_run(void *user) {
    XrtcEventLoop *loop = (XrtcEventLoop *)user;
    xrtc_plat_mutex_lock(&loop->mu);
    loop->io_thread_id = xrtc_plat_thread_self_id();
    loop->io_thread_ready = true;
    xrtc_plat_mutex_unlock(&loop->mu);
    for (;;) {
        xrtc_plat_mutex_lock(&loop->mu);
        if (!loop->running) {
            xrtc_plat_mutex_unlock(&loop->mu);
            return;
        }
        compact_arrays(loop);

        fd_set rfds;
        FD_ZERO(&rfds);
        int nfds = 0;
#ifdef _WIN32
        FD_SET(loop->wake_rx, &rfds);
#else
        FD_SET(loop->wake_fds[0], &rfds);
        nfds = loop->wake_fds[0] + 1;
#endif
        // 快照 watch 数组（fd + 回调），select 后按快照分发。
        ElWatch snapshot[64];
        size_t snap_count = 0;
        for (size_t i = 0; i < loop->watch_count && snap_count < 64; ++i) {
            snapshot[snap_count] = loop->watches[i];
            FD_SET(snapshot[snap_count].fd, &rfds);
#ifndef _WIN32
            if ((int)snapshot[snap_count].fd + 1 > nfds)
                nfds = (int)snapshot[snap_count].fd + 1;
#endif
            ++snap_count;
        }
        if (loop->watch_count > 64)
            XRTC_LOGW("event loop watch count %zu exceeds snapshot cap 64",
                      loop->watch_count);

        // 最早到期定时器决定 select 超时。
        uint64_t now = xrtc_plat_time_ms();
        uint64_t earliest = UINT64_MAX;
        for (size_t i = 0; i < loop->timer_count; ++i) {
            if (loop->timers[i].deadline_ms < earliest)
                earliest = loop->timers[i].deadline_ms;
        }
        struct timeval tv;
        struct timeval *ptv = NULL;
        if (earliest != UINT64_MAX) {
            uint64_t wait_ms = earliest > now ? earliest - now : 0;
            tv.tv_sec = (long)(wait_ms / 1000);
            tv.tv_usec = (long)(wait_ms % 1000) * 1000;
            ptv = &tv;
        }
        bool has_tasks = loop->task_count > 0;
        xrtc_plat_mutex_unlock(&loop->mu);

        // 已有任务则跳过 select 直接处理，避免延迟。
        int ready = 0;
        if (!has_tasks)
            ready = select(nfds, &rfds, NULL, NULL, ptv);

        // 1) 到期定时器：快照后无锁执行。
        ElTimer due[32];
        size_t due_count = 0;
        now = xrtc_plat_time_ms();
        xrtc_plat_mutex_lock(&loop->mu);
        for (size_t i = 0; i < loop->timer_count && due_count < 32; ++i) {
            ElTimer *t = &loop->timers[i];
            if (!t->canceled && t->deadline_ms <= now) {
                due[due_count] = *t;
                if (t->interval_ms > 0)
                    t->deadline_ms = now + t->interval_ms;
                else
                    t->canceled = true;
                ++due_count;
            }
        }
        // 2) 待处理任务全部取出（无锁执行）。
        size_t pending = loop->task_count;
        ElTask *pending_tasks = NULL;
        if (pending > 0) {
            pending_tasks = (ElTask *)malloc(pending * sizeof(ElTask));
            if (pending_tasks != NULL) {
                memcpy(pending_tasks, loop->tasks, pending * sizeof(ElTask));
                loop->task_count = 0;
            }
        }
        xrtc_plat_mutex_unlock(&loop->mu);

        for (size_t i = 0; i < due_count; ++i)
            due[i].cb(due[i].user);

        // 3) 可读 socket 回调（快照分发）。
        if (ready > 0) {
            for (size_t i = 0; i < snap_count; ++i) {
                if (!FD_ISSET(snapshot[i].fd, &rfds))
                    continue;
                bool live = false;
                xrtc_plat_mutex_lock(&loop->mu);
                for (size_t j = 0; j < loop->watch_count; ++j) {
                    if (loop->watches[j].id == snapshot[i].id &&
                        !loop->watches[j].removed) {
                        live = true;
                        loop->active_watch_id = snapshot[i].id;
                        break;
                    }
                }
                xrtc_plat_mutex_unlock(&loop->mu);
                if (!live)
                    continue;
                snapshot[i].cb(snapshot[i].user);
                xrtc_plat_mutex_lock(&loop->mu);
                loop->active_watch_id = 0;
                xrtc_plat_cv_broadcast(&loop->watch_cv);
                xrtc_plat_mutex_unlock(&loop->mu);
            }
#ifdef _WIN32
            if (FD_ISSET(loop->wake_rx, &rfds))
                wakeup_drain(loop);
#else
            if (FD_ISSET(loop->wake_fds[0], &rfds))
                wakeup_drain(loop);
#endif
        }

        if (pending_tasks != NULL) {
            for (size_t i = 0; i < pending; ++i)
                pending_tasks[i].cb(pending_tasks[i].user);
            free(pending_tasks);
        }
    }
}

// ---- 公开接口 ----

XrtcEventLoop *xrtc_el_create(void) {
    XrtcEventLoop *loop = NULL;
    loop = (XrtcEventLoop *)calloc(1, sizeof(*loop));
    if (loop == NULL)
        goto fail;
    loop->next_watch_id = 1;
    loop->next_timer_id = 1;
    xrtc_plat_mutex_init(&loop->mu);
    xrtc_plat_cv_init(&loop->watch_cv);
    if (!wakeup_create(loop))
        goto fail;
    loop->accepting = true;
    loop->running = true;
    loop->thread = xrtc_plat_thread_create(io_run, loop);
    if (loop->thread == NULL)
        goto fail;
    return loop;

fail:
    if (loop != NULL) {
        if (loop->thread != NULL) {
            loop->running = false;
            wakeup_signal(loop);
            xrtc_plat_thread_destroy(loop->thread);
        }
        wakeup_close(loop);
        free(loop->tasks);
        free(loop->watches);
        free(loop->timers);
        xrtc_plat_cv_deinit(&loop->watch_cv);
        xrtc_plat_mutex_deinit(&loop->mu);
        free(loop);
    }
    return NULL;
}

void xrtc_el_destroy(XrtcEventLoop *loop) {
    if (loop == NULL)
        return;
    xrtc_plat_mutex_lock(&loop->mu);
    loop->accepting = false;
    loop->running = false;
    xrtc_plat_mutex_unlock(&loop->mu);
    wakeup_signal(loop);
    xrtc_plat_thread_destroy(loop->thread);
    wakeup_close(loop);
    xrtc_plat_cv_deinit(&loop->watch_cv);
    xrtc_plat_mutex_deinit(&loop->mu);
    free(loop->tasks);
    free(loop->watches);
    free(loop->timers);
    free(loop);
}

bool xrtc_el_post(XrtcEventLoop *loop, XrtcElCb cb, void *user) {
    bool ok;
    xrtc_plat_mutex_lock(&loop->mu);
    ok = loop->accepting && push_task(loop, cb, user);
    xrtc_plat_mutex_unlock(&loop->mu);
    if (ok)
        wakeup_signal(loop);
    return ok;
}

typedef struct RunWaitCtx {
    XrtcElCb cb;
    void *user;
    XrtcPlatMutex *mu;
    XrtcPlatCondVar *cv;
    bool done;
} RunWaitCtx;

static void run_wait_trampoline(void *user) {
    RunWaitCtx *ctx = (RunWaitCtx *)user;
    ctx->cb(ctx->user);
    xrtc_plat_mutex_lock(ctx->mu);
    ctx->done = true;
    xrtc_plat_cv_signal(ctx->cv);
    xrtc_plat_mutex_unlock(ctx->mu);
}

bool xrtc_el_run_wait(XrtcEventLoop *loop, XrtcElCb cb, void *user) {
    if (xrtc_el_in_io_thread(loop)) {
        XRTC_LOGE("xrtc_el_run_wait called from IO thread (deadlock)");
        return false;
    }
    XrtcPlatMutex mu;
    XrtcPlatCondVar cv;
    xrtc_plat_mutex_init(&mu);
    xrtc_plat_cv_init(&cv);
    RunWaitCtx ctx = {cb, user, &mu, &cv, false};
    if (!xrtc_el_post(loop, run_wait_trampoline, &ctx)) {
        xrtc_plat_cv_deinit(&cv);
        xrtc_plat_mutex_deinit(&mu);
        return false;
    }
    xrtc_plat_mutex_lock(&mu);
    while (!ctx.done)
        xrtc_plat_cv_wait(&cv, &mu);
    xrtc_plat_mutex_unlock(&mu);
    xrtc_plat_cv_deinit(&cv);
    xrtc_plat_mutex_deinit(&mu);
    return true;
}

XrtcElWatchId xrtc_el_add_read_watch(XrtcEventLoop *loop, XrtcSocketFd fd,
                                     XrtcElCb cb, void *user) {
    XrtcElWatchId id = 0;
    ElWatch w;
    memset(&w, 0, sizeof(w));
    xrtc_plat_mutex_lock(&loop->mu);
    if (loop->accepting) {
        w.id = loop->next_watch_id++;
        w.fd = fd;
        w.cb = cb;
        w.user = user;
        w.removed = false;
        if (push_watch(loop, w))
            id = w.id;
    }
    xrtc_plat_mutex_unlock(&loop->mu);
    if (id != 0)
        wakeup_signal(loop);
    return id;
}

void xrtc_el_remove_read_watch(XrtcEventLoop *loop, XrtcElWatchId id) {
    if (id == 0)
        return;
    xrtc_plat_mutex_lock(&loop->mu);
    for (size_t i = 0; i < loop->watch_count; ++i) {
        if (loop->watches[i].id == id) {
            loop->watches[i].removed = true;
            break;
        }
    }
    const bool in_io = loop->io_thread_ready && xrtc_plat_thread_id_equal(
        xrtc_plat_thread_self_id(), loop->io_thread_id);
    while (!in_io && loop->active_watch_id == id)
        xrtc_plat_cv_wait(&loop->watch_cv, &loop->mu);
    xrtc_plat_mutex_unlock(&loop->mu);
    wakeup_signal(loop);
}

XrtcElTimerId xrtc_el_add_timer(XrtcEventLoop *loop, uint64_t delay_ms,
                                uint64_t interval_ms, XrtcElCb cb, void *user) {
    XrtcElTimerId id = 0;
    ElTimer t;
    memset(&t, 0, sizeof(t));
    xrtc_plat_mutex_lock(&loop->mu);
    if (loop->accepting) {
        t.id = loop->next_timer_id++;
        t.deadline_ms = xrtc_plat_time_ms() + delay_ms;
        t.interval_ms = interval_ms;
        t.cb = cb;
        t.user = user;
        t.canceled = false;
        if (push_timer(loop, t))
            id = t.id;
    }
    xrtc_plat_mutex_unlock(&loop->mu);
    if (id != 0)
        wakeup_signal(loop);
    return id;
}

bool xrtc_el_cancel_timer(XrtcEventLoop *loop, XrtcElTimerId id) {
    bool found = false;
    xrtc_plat_mutex_lock(&loop->mu);
    for (size_t i = 0; i < loop->timer_count; ++i) {
        if (loop->timers[i].id == id && !loop->timers[i].canceled) {
            loop->timers[i].canceled = true;
            found = true;
            break;
        }
    }
    xrtc_plat_mutex_unlock(&loop->mu);
    if (found)
        wakeup_signal(loop);
    return found;
}

bool xrtc_el_in_io_thread(XrtcEventLoop *loop) {
    if (loop == NULL)
        return false;
    xrtc_plat_mutex_lock(&loop->mu);
    const bool in_io = loop->io_thread_ready && xrtc_plat_thread_id_equal(
        xrtc_plat_thread_self_id(), loop->io_thread_id);
    xrtc_plat_mutex_unlock(&loop->mu);
    return in_io;
}
