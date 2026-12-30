// mem_track.c — 内存统计实现（见 mem_track.h）。
//
// 每块前置 32 字节头 {magic, size, base, reserved}，通过 magic 校验区分
// 非拦截分配的异域指针；统计路径仅调用 __real_* 与 memcpy，避免递归。

#include "util/mem_track.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(XRTC_MEM_TRACK) && defined(__GNUC__)
#define XRTC_MEM_TRACK_WRAP 1
#include <pthread.h>
#endif

#define XRTC_MT_MAGIC 0x4D454D54524B0001ULL // "MEMTRK\0\1"
#define XRTC_MT_HDR 32

typedef struct AllocHeader {
    uint64_t magic;
    uint64_t size;
    void *base;
    uint64_t reserved;
} AllocHeader;

typedef struct MemTrackCounters {
    uint64_t live;
    uint64_t peak;
    uint64_t allocs;
    uint64_t frees;
} MemTrackCounters;

#ifdef XRTC_MEM_TRACK_WRAP

void *__real_malloc(size_t);
void *__real_realloc(void *, size_t);
void __real_free(void *);

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static MemTrackCounters g_c;

static void add_bytes(uint64_t n) {
    pthread_mutex_lock(&g_mu);
    g_c.live += n;
    if (g_c.live > g_c.peak)
        g_c.peak = g_c.live;
    ++g_c.allocs;
    pthread_mutex_unlock(&g_mu);
}

static void sub_bytes(uint64_t n) {
    pthread_mutex_lock(&g_mu);
    g_c.live -= n;
    ++g_c.frees;
    pthread_mutex_unlock(&g_mu);
}

static void *track_alloc(size_t n) {
    void *raw = __real_malloc(n + XRTC_MT_HDR);
    if (raw == NULL)
        return NULL;
    AllocHeader *hdr = (AllocHeader *)raw;
    hdr->magic = XRTC_MT_MAGIC;
    hdr->size = n;
    hdr->base = raw;
    hdr->reserved = 0;
    add_bytes(n);
    return (char *)raw + XRTC_MT_HDR;
}

void *__wrap_malloc(size_t n) {
    return track_alloc(n);
}

void *__wrap_calloc(size_t nelem, size_t size) {
    if (size != 0 && nelem > (size_t)-1 / size)
        return NULL;
    return track_alloc(nelem * size);
}

void *__wrap_realloc(void *user, size_t n) {
    if (user == NULL)
        return track_alloc(n);
    AllocHeader *hdr = (AllocHeader *)((char *)user - XRTC_MT_HDR);
    if (hdr->magic != XRTC_MT_MAGIC)
        return __real_realloc(user, n);
    uint64_t old_size = hdr->size;
    void *base = hdr->base;
    void *np = track_alloc(n);
    if (np == NULL)
        return NULL;
    memcpy(np, user, old_size < n ? (size_t)old_size : n);
    sub_bytes(old_size);
    __real_free(base);
    return np;
}

void __wrap_free(void *user) {
    if (user == NULL)
        return;
    AllocHeader *hdr = (AllocHeader *)((char *)user - XRTC_MT_HDR);
    if (hdr->magic != XRTC_MT_MAGIC) {
        __real_free(user);
        return;
    }
    uint64_t size = hdr->size;
    void *base = hdr->base;
    sub_bytes(size);
    __real_free(base);
}

#endif // XRTC_MEM_TRACK_WRAP

XrtcMemStats xrtc_mem_track_snapshot(void) {
    XrtcMemStats s;
    memset(&s, 0, sizeof(s));
#ifdef XRTC_MEM_TRACK_WRAP
    s.enabled = true;
    pthread_mutex_lock(&g_mu);
    s.c_live = g_c.live;
    s.c_peak = g_c.peak;
    s.c_allocs = g_c.allocs;
    s.c_frees = g_c.frees;
    pthread_mutex_unlock(&g_mu);
#else
    s.enabled = false;
#endif
    return s;
}
