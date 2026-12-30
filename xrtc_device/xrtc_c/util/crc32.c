// crc32.c — 表驱动 IEEE 802.3 CRC-32 实现。
//
// 按多项式 0xEDB88320 在首次调用时惰性生成查找表，此后只读。

#include "util/crc32.h"

#include <stdbool.h>

#define XRTC_CRC32_POLY 0xEDB88320u

static uint32_t g_table[256];
static bool g_table_ready = false;

static void build_table(void) {
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int j = 0; j < 8; ++j) {
            c = (c & 1u) ? (XRTC_CRC32_POLY ^ (c >> 1)) : (c >> 1);
        }
        g_table[i] = c;
    }
    g_table_ready = true;
}

uint32_t xrtc_crc32_update(uint32_t prev_crc, const uint8_t *data,
                           uint32_t len) {
    if (!g_table_ready)
        build_table();
    uint32_t c = prev_crc ^ 0xFFFFFFFFu;
    for (uint32_t i = 0; i < len; ++i) {
        c = g_table[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}
