// 视频编码器重建节流。调用方在 pending_mu 内取走可执行的目标。
#ifndef RTC_BITRATE_H_
#define RTC_BITRATE_H_

#include <stdbool.h>
#include <stdint.h>

#define RTC_CAPTURE_VIDEO_BITRATE_BPS 800000u
#define RTC_CAPTURE_AUDIO_BITRATE_BPS 64000u
#define RTC_VIDEO_MIN_BPS 30000u

// 初始总预算、下限和运行时分配使用同一份协议及音频预留。
static inline uint32_t rtc_bitrate_reserve(bool audio) {
    return 6400u + (audio ? RTC_CAPTURE_AUDIO_BITRATE_BPS : 0u);
}

static inline uint32_t rtc_video_budget(uint32_t total, bool audio) {
    const uint32_t reserve = rtc_bitrate_reserve(audio);
    return total > reserve + RTC_VIDEO_MIN_BPS ? total - reserve : RTC_VIDEO_MIN_BPS;
}

// 失败时仅在重建期间没有更新请求的情况下放回旧目标，避免覆盖新值。
static inline void rtc_retry_bitrate(uint32_t *pending, uint32_t failed,
                                     uint64_t *retry_ms, uint64_t now_ms) {
    if (*pending == 0)
        *pending = failed;
    *retry_ms = now_ms + 500u;
}

static inline uint32_t rtc_take_bitrate(uint32_t *pending, uint32_t applied,
                                       uint64_t elapsed_ms) {
    const uint32_t target = *pending;
    if (target == 0)
        return 0;
    const uint64_t delta = target > applied ? target - applied : applied - target;
    if (delta * 10 < applied) { // 变化不足 10%，等待下次目标变化
        *pending = 0;
        return 0;
    }
    // 降幅达到 30% 立即执行，其余目标保留到 2 秒节流期结束。
    if (elapsed_ms < 2000 && !(target < applied && delta * 10 >= 3ULL * applied))
        return 0;
    *pending = 0;
    return target;
}

#endif
