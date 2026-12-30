// plat_time.c — 单调时钟薄封装（见 plat_time.h）。

#include "platform/plat_time.h"

#include "platform/plat_thread.h"

#ifdef _WIN32

uint64_t xrtc_plat_time_ms(void) {
    static LARGE_INTEGER freq;
    static bool freq_ready = false;
    if (!freq_ready) {
        QueryPerformanceFrequency(&freq);
        freq_ready = true;
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (uint64_t)(now.QuadPart * 1000 / freq.QuadPart);
}

uint64_t xrtc_plat_time_us(void) {
    static LARGE_INTEGER freq;
    static bool freq_ready = false;
    if (!freq_ready) {
        QueryPerformanceFrequency(&freq);
        freq_ready = true;
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    // 先除后乘避免 64 位溢出；QPC 频率通常为 10MHz 量级。
    return (uint64_t)(now.QuadPart / freq.QuadPart * 1000000 +
                      now.QuadPart % freq.QuadPart * 1000000 / freq.QuadPart);
}

uint64_t xrtc_plat_time_wall_ms(void) {
    // GetSystemTimePreciseAsFileTime：100ns 单位，1601 纪元，转 Unix 毫秒。
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return (t - 116444736000000000ULL) / 10000ULL;
}

void xrtc_plat_sleep_ms(uint32_t ms) {
    Sleep(ms);
}

#else

#include <time.h>

uint64_t xrtc_plat_time_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

uint64_t xrtc_plat_time_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000;
}

uint64_t xrtc_plat_time_wall_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

void xrtc_plat_sleep_ms(uint32_t ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

#endif
