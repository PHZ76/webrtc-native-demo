#ifndef XRTC_RTC_RTP_AUDIO_JITTER_BUFFER_H_
#define XRTC_RTC_RTP_AUDIO_JITTER_BUFFER_H_

#include <cstdint>

#include "rtc/rtp/jitter_buffer.h"

namespace xrtc {

/// @brief 音频（Opus）抖动缓冲：一包即一帧，head 连续即出帧。
/// @details 窗口/过期/抖动逻辑在 JitterBufferBase；此处仅实现音频出帧。
/// 输出为单帧 Opus 裸数据。
class AudioJitterBuffer final : public JitterBufferBase {
 public:
    /// @brief 创建音频抖动缓冲；max_latency_ms 为 0 时使用默认 200ms。
    AudioJitterBuffer(std::uint32_t clock_rate, std::uint64_t max_latency_ms);
    ~AudioJitterBuffer() override = default;

    AudioJitterBuffer(const AudioJitterBuffer&) = delete;
    AudioJitterBuffer& operator=(const AudioJitterBuffer&) = delete;

 protected:
    // head 处有包即按 seq 连续出帧（Opus 每包即帧，直拷 payload）。
    void DrainFrames() override;
};

}  // namespace xrtc

#endif  // XRTC_RTC_RTP_AUDIO_JITTER_BUFFER_H_
