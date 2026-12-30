// pool.h — 固定大小对象池（热路径零堆分配）。
//
// 语义：create 时一次性分配 capacity 个 block_size 块，alloc/free 通过空闲链表完成（线程安全）。
// 所有权：xrtc_pool_create 返回 owned 指针，与 xrtc_pool_destroy 配对释放；destroy 时要求所有块已归还。

#ifndef XRTC_UTIL_POOL_H_
#define XRTC_UTIL_POOL_H_

#include <stdbool.h>
#include <stddef.h>

typedef struct XrtcPool XrtcPool;

/// @brief 创建对象池。
/// @param block_size 每块字节数（至少能容纳一个指针，内部取 max(block_size, sizeof(void*))）。
/// @param capacity 块数。
/// @return 失败返回 NULL（owned）。
XrtcPool *xrtc_pool_create(size_t block_size, size_t capacity);

/// @brief 取一个块；池空返回 NULL。返回内容未初始化，调用方自行清零。
void *xrtc_pool_alloc(XrtcPool *pool);

/// @brief 归还一个块；重复归还或传入非本池指针为未定义行为。
void xrtc_pool_free(XrtcPool *pool, void *block);

/// @brief 销毁池；未归还块存在时仅记日志并照常释放（不泄漏统计意义）。
void xrtc_pool_destroy(XrtcPool *pool);

/// @brief 当前空闲块数（诊断用）。
size_t xrtc_pool_free_count(XrtcPool *pool);

#endif // XRTC_UTIL_POOL_H_
