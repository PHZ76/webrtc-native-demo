// AudioJitterBuffer 实现。
//
// 出帧：Opus 每包即帧；head 处有包即按 seq 连续出帧，payload 直拷。
//
// 音频不等待整帧，空洞即丢包：短期靠 NACK 重传补，超时后跳过缺口继续，
// 丢掉的帧由上层解码器 PLC 补洞（帧流中表现为 rtp_timestamp 跳变）。

#include "rtc/rtp/audio_jitter_buffer.h"

#include <utility>

#include "net/logger.h"
#include "net/time_utils.h"

namespace xrtc {

namespace {

constexpr std::uint64_t kDefaultAudioJitterBufferLatencyMs = 200;

}  // namespace

AudioJitterBuffer::AudioJitterBuffer(std::uint32_t clock_rate,
                                     std::uint64_t max_latency_ms)
    : JitterBufferBase(clock_rate == 0 ? 48000u : clock_rate,
                       max_latency_ms == 0 ? kDefaultAudioJitterBufferLatencyMs
                                           : max_latency_ms,
                       "audio") {}

void AudioJitterBuffer::DrainFrames() {
    while (started_ && !packets_.empty()) {
        auto it = packets_.find(head_seq_);
        if (it == packets_.end()) {
            XRTC_LOGV("audio jb: wait hole seq=%u", head_seq_);
            return;  // 空洞即丢包，等待重传或超时跳过。
        }
        const auto& pkt = it->second;
        if (pkt->Payload() != nullptr && pkt->PayloadLength() > 0) {
            // 事件入队，由 FlushCallbacks 在锁外派发；引用原包保证载荷有效。
            PendingEvent e;
            e.is_ready = true;
            e.packet = pkt;
            e.rtp_ts = pkt->Header().timestamp;
            pending_events_.push_back(std::move(e));
            XRTC_LOGV("audio jb: frame ready seq=%u ts=%u bytes=%u", head_seq_,
                      e.rtp_ts, pkt->PayloadLength());
        }
        head_seq_ = static_cast<std::uint16_t>(head_seq_ + 1);
        head_arrival_ms_ = NowUptimeMs();
        packets_.erase(it);
    }
}

}  // namespace xrtc
