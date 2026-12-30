// work_queue.c — TaskRef 感知的串行任务队列实现（见 work_queue.h）。
//
// 实现：动态数组队列 + 互斥锁/条件变量；pop 后无锁执行任务，执行前查
// TaskRef alive，执行后 release。排空语义：shutdown 时拒绝新任务、执行完剩余
// 任务（含 alive=false 的跳过）后线程退出。

#include "net/work_queue.h"

#include <stdlib.h>

#include "platform/plat_thread.h"
#include "util/log.h"

typedef struct WorkQueueTask {
    XrtcWorkQueueTaskFn fn;
    void *arg;
    XrtcTaskRef *tref; // borrowed；入队时 grab，执行/跳过后 release
} WorkQueueTask;

struct XrtcWorkQueue {
    XrtcPlatMutex mu;
    XrtcPlatCondVar cv;
    XrtcPlatThread *thread;
    WorkQueueTask *tasks; // owned：动态数组
    size_t count;
    size_t capacity;
    bool stopping;
};

static void work_queue_run(void *user) {
    XrtcWorkQueue *q = (XrtcWorkQueue *)user;
    for (;;) {
        xrtc_plat_mutex_lock(&q->mu);
        while (q->count == 0 && !q->stopping)
            xrtc_plat_cv_wait(&q->cv, &q->mu);
        if (q->count == 0 && q->stopping) {
            xrtc_plat_mutex_unlock(&q->mu);
            return; // 排空完成，线程退出
        }
        WorkQueueTask task = q->tasks[0];
        memmove(&q->tasks[0], &q->tasks[1], (q->count - 1) * sizeof(WorkQueueTask));
        --q->count;
        xrtc_plat_mutex_unlock(&q->mu);

        // 执行前查存活：kill 后的 TaskRef 任务直接跳过（防悬垂回调的核心）。
        if (task.tref != NULL && !xrtc_task_ref_alive(task.tref)) {
            xrtc_task_ref_release(task.tref);
            continue;
        }
        task.fn(task.arg);
        if (task.tref != NULL)
            xrtc_task_ref_release(task.tref);
    }
}

XrtcWorkQueue *xrtc_work_queue_create(void) {
    XrtcWorkQueue *q = NULL;
    q = (XrtcWorkQueue *)calloc(1, sizeof(*q));
    if (q == NULL)
        goto fail;
    xrtc_plat_mutex_init(&q->mu);
    xrtc_plat_cv_init(&q->cv);
    q->thread = xrtc_plat_thread_create(work_queue_run, q);
    if (q->thread == NULL)
        goto fail;
    return q;

fail:
    free(q);
    return NULL;
}

bool xrtc_work_queue_post(XrtcWorkQueue *q, XrtcTaskRef *tref, XrtcWorkQueueTaskFn fn, void *arg) {
    bool ok = false;
    if (q == NULL || fn == NULL)
        return false;
    if (tref != NULL)
        xrtc_task_ref_grab(tref);

    xrtc_plat_mutex_lock(&q->mu);
    if (!q->stopping) {
        if (q->count == q->capacity) {
            size_t new_cap = q->capacity == 0 ? 16 : q->capacity * 2;
            WorkQueueTask *p = (WorkQueueTask *)realloc(q->tasks, new_cap * sizeof(WorkQueueTask));
            if (p != NULL) {
                q->tasks = p;
                q->capacity = new_cap;
            }
        }
        if (q->count < q->capacity) {
            q->tasks[q->count].fn = fn;
            q->tasks[q->count].arg = arg;
            q->tasks[q->count].tref = tref;
            ++q->count;
            ok = true;
        }
    }
    if (ok)
        xrtc_plat_cv_signal(&q->cv);
    xrtc_plat_mutex_unlock(&q->mu);

    if (!ok && tref != NULL)
        xrtc_task_ref_release(tref); // 配对释放 post 失败的 ref
    return ok;
}

void xrtc_work_queue_shutdown(XrtcWorkQueue *q) {
    if (q == NULL)
        return;
    xrtc_plat_mutex_lock(&q->mu);
    q->stopping = true;
    xrtc_plat_cv_signal(&q->cv);
    xrtc_plat_mutex_unlock(&q->mu);
    xrtc_plat_thread_destroy(q->thread);
    q->thread = NULL;
    // 队列已排空（线程退出条件），无残留任务需要清理。
}

void xrtc_work_queue_destroy(XrtcWorkQueue *q) {
    if (q == NULL)
        return;
    if (q->thread != NULL)
        xrtc_work_queue_shutdown(q);
    xrtc_plat_cv_deinit(&q->cv);
    xrtc_plat_mutex_deinit(&q->mu);
    free(q->tasks);
    free(q);
}
