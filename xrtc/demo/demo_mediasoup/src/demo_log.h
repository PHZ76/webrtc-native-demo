#ifndef XRTC_DEMO_LOG_H_
#define XRTC_DEMO_LOG_H_

// demo 统一日志：与 xrtc 库日志（net/logger）使用同一时间戳格式
// "YYYY-MM-DD HH:MM:SS.mmm "，保证落盘后单文件内所有行格式一致、可排序。

#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <chrono>

namespace demo {

inline void LogVa(const char* fmt, std::va_list args) {
    const std::time_t secs = std::time(nullptr);
    std::tm tm_buf{};
#if defined(_WIN32)
    localtime_s(&tm_buf, &secs);
#else
    localtime_r(&secs, &tm_buf);
#endif
    // 毫秒部分：time() 只有秒精度，用 system_clock 取小数。
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count() % 1000;
    std::fprintf(stderr, "%04d-%02d-%02d %02d:%02d:%02d.%03d ",
                 tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday,
                 tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec,
                 static_cast<int>(ms));
    std::vfprintf(stderr, fmt, args);
    std::fflush(stderr);
}

inline void Logf(const char* fmt, ...) {
    std::va_list args;
    va_start(args, fmt);
    LogVa(fmt, args);
    va_end(args);
}

}  // namespace demo

#endif  // XRTC_DEMO_LOG_H_
