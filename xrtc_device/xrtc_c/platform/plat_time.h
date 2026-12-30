// plat_time.h — 单调时钟与墙钟薄封装。
//
// 全库时间基准：单调毫秒（不受系统时钟调整影响）。
// 实现：Windows QueryPerformanceCounter，POSIX CLOCK_MONOTONIC。

#ifndef XRTC_PLAT_TIME_H_
#define XRTC_PLAT_TIME_H_

#include <stdint.h>

// 返回单调时钟毫秒；进程启动后的相对值，仅用于差值计算。
uint64_t xrtc_plat_time_ms(void);

// 返回单调时钟微秒；TWCC 到达打戳与发送耗时统计需要 µs 精度。
uint64_t xrtc_plat_time_us(void);

// 返回 wall clock 毫秒（用于证书有效期等需要真实时钟的场景）。
uint64_t xrtc_plat_time_wall_ms(void);

// 挂起当前线程至少 ms 毫秒（测试与退避场景；不占 CPU）。
void xrtc_plat_sleep_ms(uint32_t ms);

#endif // XRTC_PLAT_TIME_H_
