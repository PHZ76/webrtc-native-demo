// timer_queue.c — 通用单线程定时器队列实现（见 timer_queue.h）。
//
// 数组按 next_fire_ms 升序排列；调度线程通过条件变量超时等待至最近到期时刻，
// 到期后先解锁再执行回调；周期定时器在回调执行前重排下一触发时刻。

#include "net/timer_queue.h"

#include <stdlib.h>

#include "platform/plat_thread.h"
#include "platform/plat_time.h"

typedef struct TqEntry {
    XrtcTimerId id;
    uint64_t next_fire_ms; // 单调毫秒
    uint64_t interval_ms;  // 0 = 一次性
    XrtcTimerCb cb;
    void *user;
    bool canceled;
} TqEntry;

struct XrtcTimerQueue {
    XrtcPlatMutex mu;
    XrtcPlatCondVar cv;
    XrtcPlatThread *thread;
    TqEntry *entries; // owned：按 next_fire_ms 升序的动态数组
    size_t count;
    size_t capacity;
    XrtcTimerId next_id;
    bool running;
};

// 二分查找插入位置（升序），保持 entries 有序。
static size_t find_insert_pos(XrtcTimerQueue *tq, uint64_t next_fire_ms) {
    size_t lo = 0, hi = tq->count;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (tq->entries[mid].next_fire_ms <= next_fire_ms)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static void tq_run(void *user) {
    XrtcTimerQueue *tq = (XrtcTimerQueue *)user;
    for (;;) {
        xrtc_plat_mutex_lock(&tq->mu);
        if (!tq->running) {
            xrtc_plat_mutex_unlock(&tq->mu);
            return;
        }

        uint64_t now = xrtc_plat_time_ms();
        // 收集到期回调（快照后无锁执行）。
        while (tq->count > 0 && tq->entries[0].next_fire_ms <= now) {
            TqEntry entry = tq->entries[0];
            if (tq->count > 1)
                memmove(&tq->entries[0], &tq->entries[1],
                        (tq->count - 1) * sizeof(TqEntry));
            --tq->count;
            if (entry.canceled)
                continue;
            // 周期定时器先重排下一时刻（回调内 cancel 直接命中新条目）。
            if (entry.interval_ms > 0) {
                entry.next_fire_ms = now + entry.interval_ms;
                size_t pos = find_insert_pos(tq, entry.next_fire_ms);
                if (tq->count > pos)
                    memmove(&tq->entries[pos + 1], &tq->entries[pos],
                            (tq->count - pos) * sizeof(TqEntry));
                tq->entries[pos] = entry;
                ++tq->count;
            }
            xrtc_plat_mutex_unlock(&tq->mu);
            entry.cb(entry.user);
            xrtc_plat_mutex_lock(&tq->mu);
            if (!tq->running) {
                xrtc_plat_mutex_unlock(&tq->mu);
                return;
            }
            now = xrtc_plat_time_ms();
        }

        // 等待下一个到期时刻；Add/Cancel/Shutdown 经 cv 唤醒立即生效。
        if (tq->count > 0) {
            uint64_t deadline = tq->entries[0].next_fire_ms;
            uint32_t wait_ms = deadline > now ? (uint32_t)(deadline - now) : 0;
            xrtc_plat_cv_wait_timeout(&tq->cv, &tq->mu, wait_ms);
        } else {
            xrtc_plat_cv_wait(&tq->cv, &tq->mu);
        }
        xrtc_plat_mutex_unlock(&tq->mu);
    }
}

XrtcTimerQueue *xrtc_tq_create(void) {
    XrtcTimerQueue *tq = NULL;
    tq = (XrtcTimerQueue *)calloc(1, sizeof(*tq));
    if (tq == NULL)
        goto fail;
    xrtc_plat_mutex_init(&tq->mu);
    xrtc_plat_cv_init(&tq->cv);
    tq->next_id = 1;
    tq->running = true;
    tq->thread = xrtc_plat_thread_create(tq_run, tq);
    if (tq->thread == NULL)
        goto fail;
    return tq;

fail:
    free(tq);
    return NULL;
}

XrtcTimerId xrtc_tq_add(XrtcTimerQueue *tq, uint64_t delay_ms,
                        uint64_t interval_ms, XrtcTimerCb cb, void *user) {
    if (tq == NULL || cb == NULL)
        return 0;
    xrtc_plat_mutex_lock(&tq->mu);
    if (!tq->running) {
        xrtc_plat_mutex_unlock(&tq->mu);
        return 0;
    }
    if (tq->count == tq->capacity) {
        size_t new_cap = tq->capacity == 0 ? 16 : tq->capacity * 2;
        TqEntry *p = (TqEntry *)realloc(tq->entries, new_cap * sizeof(TqEntry));
        if (p == NULL) {
            xrtc_plat_mutex_unlock(&tq->mu);
            return 0;
        }
        tq->entries = p;
        tq->capacity = new_cap;
    }
    TqEntry entry;
    entry.id = tq->next_id++;
    entry.next_fire_ms = xrtc_plat_time_ms() + delay_ms;
    entry.interval_ms = interval_ms;
    entry.cb = cb;
    entry.user = user;
    entry.canceled = false;
    size_t pos = find_insert_pos(tq, entry.next_fire_ms);
    if (tq->count > pos)
        memmove(&tq->entries[pos + 1], &tq->entries[pos],
                (tq->count - pos) * sizeof(TqEntry));
    tq->entries[pos] = entry;
    ++tq->count;
    XrtcTimerId id = entry.id;
    if (pos == 0)
        xrtc_plat_cv_signal(&tq->cv); // 最早到期变更，唤醒重算等待时长
    xrtc_plat_mutex_unlock(&tq->mu);
    return id;
}

bool xrtc_tq_cancel(XrtcTimerQueue *tq, XrtcTimerId id) {
    bool found = false;
    xrtc_plat_mutex_lock(&tq->mu);
    for (size_t i = 0; i < tq->count; ++i) {
        if (tq->entries[i].id == id && !tq->entries[i].canceled) {
            tq->entries[i].canceled = true;
            found = true;
            break;
        }
    }
    xrtc_plat_mutex_unlock(&tq->mu);
    return found;
}

void xrtc_tq_shutdown(XrtcTimerQueue *tq) {
    if (tq == NULL)
        return;
    xrtc_plat_mutex_lock(&tq->mu);
    tq->running = false;
    xrtc_plat_cv_signal(&tq->cv);
    xrtc_plat_mutex_unlock(&tq->mu);
    xrtc_plat_thread_destroy(tq->thread);
    tq->thread = NULL;
}

void xrtc_tq_destroy(XrtcTimerQueue *tq) {
    if (tq == NULL)
        return;
    if (tq->thread != NULL)
        xrtc_tq_shutdown(tq);
    xrtc_plat_cv_deinit(&tq->cv);
    xrtc_plat_mutex_deinit(&tq->mu);
    free(tq->entries);
    free(tq);
}
