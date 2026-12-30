// random.h — 线程本地伪随机工具。
//
// 用途：SSRC、序列号、ICE tie-breaker、STUN transaction ID、ufrag/pwd。
// 警告：不提供密码学安全性；密钥/证书随机请走 PSA。

#ifndef XRTC_UTIL_RANDOM_H_
#define XRTC_UTIL_RANDOM_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/// @brief 线程本地伪随机 32/64 位值（xoshiro 风格轻量 PRNG）。
uint32_t xrtc_random_u32(void);
uint64_t xrtc_random_u64(void);

/// @brief 线程本地伪随机 16 位值。
static inline uint16_t xrtc_random_u16(void) {
    return (uint16_t)(xrtc_random_u32() & 0xFFFFu);
}

/// @brief 生成 [A-Za-z0-9] 字母数字串写入 out（不写 NUL）；返回写入长度。
uint32_t xrtc_random_alphanum(char *out, uint32_t length);

#ifdef __cplusplus
}
#endif

#endif // XRTC_UTIL_RANDOM_H_
