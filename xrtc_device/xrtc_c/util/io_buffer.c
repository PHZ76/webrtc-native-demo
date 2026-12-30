// io_buffer.c — 可增长线性字节缓冲实现（见 io_buffer.h）。

#include "util/io_buffer.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

void xrtc_iobuf_init(XrtcIoBuffer *buf, uint32_t initial_cap) {
    memset(buf, 0, sizeof(*buf));
    if (initial_cap > 0) {
        buf->raw = (uint8_t *)malloc(initial_cap);
        if (buf->raw != NULL)
            buf->cap = initial_cap;
    }
}

bool xrtc_iobuf_write(XrtcIoBuffer *buf, const uint8_t *data, uint32_t len) {
    if (data == NULL)
        return false;
    if (len == 0)
        return true;
    const uint32_t free_space = buf->cap - buf->len;
    if (free_space < len) {
        const uint32_t new_cap = buf->len + len;
        uint8_t *new_raw = (uint8_t *)realloc(buf->raw, new_cap);
        if (new_raw == NULL)
            return false;
        buf->raw = new_raw;
        buf->cap = new_cap;
    }
    memcpy(buf->raw + buf->len, data, len);
    buf->len += len;
    return true;
}

bool xrtc_iobuf_read(XrtcIoBuffer *buf, uint8_t *out, uint32_t buffer_len,
                     uint32_t *out_len) {
    if (out_len == NULL)
        return false;
    const uint32_t avail = buf->len - buf->off;
    const uint32_t take = buffer_len < avail ? buffer_len : avail;
    if (take > 0 && out != NULL)
        memcpy(out, buf->raw + buf->off, take);
    buf->off += take;
    if (buf->off == buf->len)
        xrtc_iobuf_reset(buf);
    *out_len = take;
    return true;
}

void xrtc_iobuf_reset(XrtcIoBuffer *buf) {
    buf->off = 0;
    buf->len = 0;
}

void xrtc_iobuf_deinit(XrtcIoBuffer *buf) {
    free(buf->raw);
    memset(buf, 0, sizeof(*buf));
}
