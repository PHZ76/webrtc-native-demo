// task_ref.c — 会话控制块实现（见 task_ref.h）。

#include "util/task_ref.h"

#include <stdlib.h>

#include "platform/plat_thread.h"

struct XrtcTaskRef {
    XrtcPlatMutex mu;
    unsigned int refs;
    bool alive;
    void *payload;
    XrtcTaskRefDestroyFn destroy;
};

XrtcTaskRef *xrtc_task_ref_create(void *payload, XrtcTaskRefDestroyFn destroy) {
    XrtcTaskRef *tref = (XrtcTaskRef *)calloc(1, sizeof(*tref));
    if (tref == NULL)
        return NULL;
    xrtc_plat_mutex_init(&tref->mu);
    tref->refs = 1;
    tref->alive = true;
    tref->payload = payload;
    tref->destroy = destroy;
    return tref;
}

void xrtc_task_ref_grab(XrtcTaskRef *tref) {
    xrtc_plat_mutex_lock(&tref->mu);
    ++tref->refs;
    xrtc_plat_mutex_unlock(&tref->mu);
}

void xrtc_task_ref_release(XrtcTaskRef *tref) {
    bool last = false;
    xrtc_plat_mutex_lock(&tref->mu);
    if (--tref->refs == 0)
        last = true;
    xrtc_plat_mutex_unlock(&tref->mu);
    if (last) {
        if (tref->destroy != NULL)
            tref->destroy(tref->payload);
        xrtc_plat_mutex_deinit(&tref->mu);
        free(tref);
    }
}

void xrtc_task_ref_kill(XrtcTaskRef *tref) {
    xrtc_plat_mutex_lock(&tref->mu);
    tref->alive = false;
    xrtc_plat_mutex_unlock(&tref->mu);
}

bool xrtc_task_ref_alive(XrtcTaskRef *tref) {
    bool alive;
    xrtc_plat_mutex_lock(&tref->mu);
    alive = tref->alive;
    xrtc_plat_mutex_unlock(&tref->mu);
    return alive;
}

void *xrtc_task_ref_payload(XrtcTaskRef *tref) {
    return tref->payload;
}
