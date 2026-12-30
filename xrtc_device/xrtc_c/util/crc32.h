// crc32.h — IEEE 802.3 CRC-32 计算工具。
//
// 内部使用 256 项查找表，在首次调用时惰性初始化，此后只读。

#ifndef XRTC_UTIL_CRC32_H_
#define XRTC_UTIL_CRC32_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/// @brief 按 IEEE 802.3 计算增量 CRC-32。
/// @param prev_crc 上一段计算结果；首段传 0。
uint32_t xrtc_crc32_update(uint32_t prev_crc, const uint8_t *data,
                           uint32_t len);

/// @brief 计算一段数据的 CRC-32。
static inline uint32_t xrtc_crc32(const uint8_t *data, uint32_t len) {
    return xrtc_crc32_update(0, data, len);
}

#ifdef __cplusplus
}
#endif

#endif // XRTC_UTIL_CRC32_H_
