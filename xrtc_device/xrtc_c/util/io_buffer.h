// io_buffer.h — 可增长线性字节缓冲与非对齐大端读写工具。
//
// 用途：DTLS BIO 接收缓冲、协议报文读写。非线程安全。
// 语义：Read 消耗已写数据；全部读完后自动 Reset（容量保留）。

#ifndef XRTC_UTIL_IO_BUFFER_H_
#define XRTC_UTIL_IO_BUFFER_H_

#include <stdbool.h>
#include <stdint.h>

// ---- 非对齐大端读写 ----

static inline uint16_t xrtc_read_u16be(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] << 8 | (uint16_t)p[1]);
}

static inline uint32_t xrtc_read_u32be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline uint64_t xrtc_read_u64be(const uint8_t *p) {
    return ((uint64_t)p[0] << 56) | ((uint64_t)p[1] << 48) |
           ((uint64_t)p[2] << 40) | ((uint64_t)p[3] << 32) |
           ((uint64_t)p[4] << 24) | ((uint64_t)p[5] << 16) |
           ((uint64_t)p[6] << 8) | (uint64_t)p[7];
}

static inline void xrtc_write_u16be(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)((v >> 8) & 0xFF);
    p[1] = (uint8_t)(v & 0xFF);
}

static inline void xrtc_write_u32be(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xFF);
    p[1] = (uint8_t)((v >> 16) & 0xFF);
    p[2] = (uint8_t)((v >> 8) & 0xFF);
    p[3] = (uint8_t)(v & 0xFF);
}

static inline void xrtc_write_u64be(uint8_t *p, uint64_t v) {
    p[0] = (uint8_t)((v >> 56) & 0xFF);
    p[1] = (uint8_t)((v >> 48) & 0xFF);
    p[2] = (uint8_t)((v >> 40) & 0xFF);
    p[3] = (uint8_t)((v >> 32) & 0xFF);
    p[4] = (uint8_t)((v >> 24) & 0xFF);
    p[5] = (uint8_t)((v >> 16) & 0xFF);
    p[6] = (uint8_t)((v >> 8) & 0xFF);
    p[7] = (uint8_t)(v & 0xFF);
}

// ---- 可增长线性字节缓冲 ----

typedef struct XrtcIoBuffer {
    uint8_t *raw;     // owned：realloc 增长
    uint32_t off;
    uint32_t len;
    uint32_t cap;
} XrtcIoBuffer;

/// @brief 初始化；initial_cap 为 0 时延迟到首次 Write 分配。
void xrtc_iobuf_init(XrtcIoBuffer *buf, uint32_t initial_cap);

/// @brief 追加到尾部；data 为空或分配失败返回 false。
bool xrtc_iobuf_write(XrtcIoBuffer *buf, const uint8_t *data, uint32_t len);

/// @brief 从读位置复制至多 buffer_len 字节并推进；out_len 不能为空。
bool xrtc_iobuf_read(XrtcIoBuffer *buf, uint8_t *out, uint32_t buffer_len,
                     uint32_t *out_len);

/// @brief 丢弃内容但保留容量。
void xrtc_iobuf_reset(XrtcIoBuffer *buf);

/// @brief 释放内存（内容清空）。
void xrtc_iobuf_deinit(XrtcIoBuffer *buf);

#define xrtc_iobuf_off(b) ((b)->off)
#define xrtc_iobuf_len(b) ((b)->len)
#define xrtc_iobuf_cap(b) ((b)->cap)

#endif // XRTC_UTIL_IO_BUFFER_H_
