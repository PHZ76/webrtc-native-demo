// xrtc GoogCC 内核时钟源：由外部调用方在驱动算法前注入单调时间，
// 算法内核不直接访问操作系统时钟，便于确定性测试与跨平台移植。

#ifndef XRTC_RTC_CC_GOOG_CC_COMPAT_CC_CLOCK_H_
#define XRTC_RTC_CC_GOOG_CC_COMPAT_CC_CLOCK_H_

#include <cstdint>

namespace xrtc {
namespace cc {

class Clock {
 public:
    static void SetCurrentTimeMs(std::uint64_t ms) {
        current_time_ms_ = ms;
        current_time_us_ = 0;
    }

    static void SetCurrentTimeUs(std::uint64_t us) {
        current_time_ms_ = us / 1000u;
        current_time_us_ = us;
    }

    static std::uint64_t GetTimeMs() { return current_time_ms_; }

    static std::uint64_t GetTimeUs() {
        return current_time_us_ != 0u ? current_time_us_
                                      : current_time_ms_ * 1000u;
    }

    static std::uint64_t GetTimeNs() { return GetTimeUs() * 1000u; }

    static std::int64_t GetTimeMsInt64() {
        return static_cast<std::int64_t>(current_time_ms_);
    }

    static std::int64_t GetTimeUsInt64() {
        return static_cast<std::int64_t>(GetTimeUs());
    }

 private:
    inline static thread_local std::uint64_t current_time_ms_{0};
    inline static thread_local std::uint64_t current_time_us_{0};
};

}  // namespace cc
}  // namespace xrtc

#endif  // XRTC_RTC_CC_GOOG_CC_COMPAT_CC_CLOCK_H_
