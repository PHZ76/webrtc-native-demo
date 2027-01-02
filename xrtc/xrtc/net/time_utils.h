#ifndef XRTC_NET_TIME_UTILS_H_
#define XRTC_NET_TIME_UTILS_H_

#include <chrono>
#include <cstdint>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <time.h>
#endif

namespace xrtc {

/// NTP（1900）与 Unix（1970）纪元之间的秒数。
inline constexpr std::uint64_t kNtpEpochOffsetSec = 2'208'988'800ULL;

/// @brief 返回 Unix epoch 起算的系统墙钟毫秒。
/// @note 该值会受 NTP、手动调时和夏令时影响。
inline std::uint64_t NowWallClockMs() {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(
        duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

#if defined(__linux__)
/// @brief 探测单调时钟源：首选 CLOCK_BOOTTIME（计入休眠）；内核 < 2.6.39
/// 不支持时 clock_gettime 返回 EINVAL，探测一次后永久回退 CLOCK_MONOTONIC。
/// @details 嵌入式平台不走 std::chrono（其实现最终也是 clock_gettime，
/// 但多一层库封装），直接系统调用；推流期间系统不休眠时两者等价。
inline clockid_t UptimeClockId() {
    static const clockid_t kClockId = [] {
        timespec probe{};
        return ::clock_gettime(CLOCK_BOOTTIME, &probe) == 0
                   ? CLOCK_BOOTTIME : CLOCK_MONOTONIC;
    }();
    return kClockId;
}
#endif

/// @brief 返回自系统启动起算、不会回退的毫秒计时。
/// @details 适用于超时、RTT、抖动和重传等相对时间；不得写入日志或协议绝对
/// 时间戳。Linux 使用 CLOCK_BOOTTIME，均包含休眠。
/// Windows 必须用 QueryPerformanceCounter：GetTickCount64 默认只有约
/// 15.6ms 粒度（系统时钟中断频率），会把 TWCC 到达时间、RTT、抖动估计
/// 全部量化成阶梯，GCC 延迟估计直接失真（表现为对端误判拥塞、码率崩塌）。
inline std::uint64_t NowUptimeMs() {
#if defined(_WIN32)
    static const std::uint64_t kTicksPerMs = [] {
        LARGE_INTEGER f;
        ::QueryPerformanceFrequency(&f);
        // QPC 频率典型 10MHz，远高于 1kHz；防御性钳到 1 避免除零。
        const std::uint64_t per_ms = static_cast<std::uint64_t>(f.QuadPart) / 1000ULL;
        return per_ms == 0 ? 1ULL : per_ms;
    }();
    LARGE_INTEGER now;
    ::QueryPerformanceCounter(&now);
    return static_cast<std::uint64_t>(now.QuadPart) / kTicksPerMs;
#elif defined(__linux__)
    timespec now{};
    if (::clock_gettime(UptimeClockId(), &now) == 0) {
        return static_cast<std::uint64_t>(now.tv_sec) * 1000ULL +
               static_cast<std::uint64_t>(now.tv_nsec) / 1'000'000ULL;
    }
    return 0;  // clock_gettime 对 MONOTONIC/BOOTTIME 不会失败；防御性兜底
#else
    using namespace std::chrono;
    return static_cast<std::uint64_t>(
        duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
#endif
}

/// @brief 返回自系统启动起算、不会回退的微秒计时。
/// @details TWCC 到达打戳等对端带宽估计敏感的路径必须用 µs：libwebrtc 的
/// remote_estimator_proxy 即为 µs 精度；ms 量化会把子毫秒级的 pacing 间隔
/// 压成 0/1ms 阶梯，污染对端 trendline 估计。
inline std::uint64_t NowUptimeUs() {
#if defined(_WIN32)
    static const double kUsPerTick = [] {
        LARGE_INTEGER f;
        ::QueryPerformanceFrequency(&f);
        return f.QuadPart == 0 ? 1.0 : 1'000'000.0 / static_cast<double>(f.QuadPart);
    }();
    LARGE_INTEGER now;
    ::QueryPerformanceCounter(&now);
    return static_cast<std::uint64_t>(static_cast<double>(now.QuadPart) * kUsPerTick);
#elif defined(__linux__)
    timespec now{};
    if (::clock_gettime(UptimeClockId(), &now) == 0) {
        return static_cast<std::uint64_t>(now.tv_sec) * 1'000'000ULL +
               static_cast<std::uint64_t>(now.tv_nsec) / 1'000ULL;
    }
    return 0;  // 同 NowUptimeMs，防御性兜底
#else
    using namespace std::chrono;
    return static_cast<std::uint64_t>(
        duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
#endif
}

/// @brief 将 Unix 墙钟毫秒转换为 NTP 64 位时间戳，供 RTCP SR 使用。
inline std::uint64_t WallClockMsToNtp64(std::uint64_t wall_ms) {
    const std::uint64_t unix_sec = wall_ms / 1000ULL;
    const std::uint64_t sub_sec  = wall_ms % 1000ULL;
    const std::uint64_t ntp_sec  = unix_sec + kNtpEpochOffsetSec;
    // ntp_frac = sub_sec * 2^32 / 1000
    const std::uint64_t ntp_frac = (sub_sec * (1ULL << 32)) / 1000ULL;
    return (ntp_sec << 32) | ntp_frac;
}

/// @brief 将墙钟毫秒编码为 abs-send-time 的 24 位值。
inline std::uint32_t BuildAbsSendTime24FromMs(std::uint64_t wall_ms) {
    const std::uint64_t sec  = wall_ms / 1000ULL;
    const std::uint64_t frac = wall_ms % 1000ULL;
    const std::uint32_t v = static_cast<std::uint32_t>(((sec & 0x3FULL) << 18)) +
                            static_cast<std::uint32_t>((frac << 18) / 1000ULL);
    return v & 0x00FFFFFFu;
}

}  // namespace xrtc

#endif  // XRTC_NET_TIME_UTILS_H_
