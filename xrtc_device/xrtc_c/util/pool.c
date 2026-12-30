// pool.c — 固定大小对象池实现（见 pool.h）。
//
// 实现：整块 malloc 的 arena + 空闲链表（链头存在块内前 sizeof(void*) 字节）。
// 线程安全：alloc/free/destroy 全部经内部互斥锁串行化；热路径锁竞争由
// 上层保证同一时刻单线程使用（jitter buffer 在 IO 线程， sender 在 API 线程）。

#include "util/pool.h"

#include <stdlib.h>
#include <string.h>

#include "platform/plat_thread.h"
#include "util/log.h"

struct XrtcPool {
    uint8_t *arena;      // owned：整块分配的池内存
    size_t block_size;
    size_t capacity;
    void *free_head;     // 空闲链表头（borrowed：指向 arena 内部）
    size_t free_count;
    XrtcPlatMutex mu;
};

XrtcPool *xrtc_pool_create(size_t block_size, size_t capacity) {
    XrtcPool *pool = NULL;
    if (capacity == 0)
        return NULL;
    if (block_size < sizeof(void *))
        block_size = sizeof(void *);

    pool = (XrtcPool *)calloc(1, sizeof(*pool));
    if (pool == NULL)
        goto fail;
    pool->arena = (uint8_t *)malloc(block_size * capacity);
    if (pool->arena == NULL)
        goto fail;

    pool->block_size = block_size;
    pool->capacity = capacity;
    pool->free_count = capacity;
    xrtc_plat_mutex_init(&pool->mu);

    // 初始化空闲链表：块 i 的前 sizeof(void*) 字节存块 i+1 地址。
    for (size_t i = 0; i < capacity; ++i) {
        void *block = pool->arena + i * block_size;
        void *next = (i + 1 < capacity) ? (void *)(pool->arena + (i + 1) * block_size) : NULL;
        memcpy(block, &next, sizeof(next));
    }
    pool->free_head = pool->arena;
    return pool;

fail:
    if (pool != NULL)
        free(pool->arena);
    free(pool);
    return NULL;
}

void *xrtc_pool_alloc(XrtcPool *pool) {
    void *block = NULL;
    xrtc_plat_mutex_lock(&pool->mu);
    if (pool->free_head != NULL) {
        block = pool->free_head;
        memcpy(&pool->free_head, block, sizeof(void *));
        --pool->free_count;
    }
    xrtc_plat_mutex_unlock(&pool->mu);
    return block;
}

void xrtc_pool_free(XrtcPool *pool, void *block) {
    if (block == NULL)
        return;
    xrtc_plat_mutex_lock(&pool->mu);
    memcpy(block, &pool->free_head, sizeof(void *));
    pool->free_head = block;
    ++pool->free_count;
    xrtc_plat_mutex_unlock(&pool->mu);
}

void xrtc_pool_destroy(XrtcPool *pool) {
    if (pool == NULL)
        return;
    if (pool->free_count != pool->capacity) {
        XRTC_LOGW("pool destroyed with %zu blocks still checked out",
                  pool->capacity - pool->free_count);
    }
    xrtc_plat_mutex_deinit(&pool->mu);
    free(pool->arena);
    free(pool);
}

size_t xrtc_pool_free_count(XrtcPool *pool) {
    size_t n;
    xrtc_plat_mutex_lock(&pool->mu);
    n = pool->free_count;
    xrtc_plat_mutex_unlock(&pool->mu);
    return n;
}
