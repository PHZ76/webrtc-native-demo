#ifndef XRTC_RTC_RTP_VIDEO_JITTER_BUFFER_H_
#define XRTC_RTC_RTP_VIDEO_JITTER_BUFFER_H_

#include <cstdint>
#include <memory>
#include <vector>

#include "rtc/rtp/jitter_buffer.h"

namespace xrtc {

/// @brief 视频（H.264）抖动缓冲：乱序重排后按 marker bit 组帧，输出 Annex-B。
/// @details 窗口/过期/抖动逻辑在 JitterBufferBase；此处仅实现视频组帧，
/// NAL 拼装委托给 H264Depayloader。不调用解码器。
/// 完整性校验（RFC 6184 §5.8）：帧首包为 FU 且 S=0（首分片不可恢复）、
/// 或帧结束时仍有未闭合的 FU-A（尾分片丢失），整帧立即丢弃并上报
/// OnFrameDropped，而不是输出残帧。
class VideoJitterBuffer final : public JitterBufferBase {
 public:
    /// @brief 创建视频抖动缓冲；max_latency_ms 为 0 时使用默认 1 秒。
    VideoJitterBuffer(std::uint32_t clock_rate, std::uint64_t max_latency_ms);
    ~VideoJitterBuffer() override = default;

    VideoJitterBuffer(const VideoJitterBuffer&) = delete;
    VideoJitterBuffer& operator=(const VideoJitterBuffer&) = delete;

 protected:
    // 检查 head..tail 是否构成完整帧；构成则触发 OnFrameReady 并移除包。
    void DrainFrames() override;

 private:
    // 窗口重置时续扫位置一并失效。
    void OnWindowReset() override { resume_valid_ = false; }

    // 组帧暂存复用：4K 单帧数千分片，避免每帧重新分配。
    std::vector<std::shared_ptr<RtpPacket>> frame_pkts_;

    // 出帧统计：约每秒一行（INFO），定位"越播越卡"时帧消失在哪一环。
    // 计数在 DrainFrames（持锁）内维护，与现有日志路径一致。
    void MaybeLogStats();
    std::uint64_t stat_frames_ = 0;          // 本周期出帧数
    std::uint64_t stat_dropped_ = 0;         // 本周期丢帧数（不完整帧）
    std::uint64_t stat_holes_ = 0;           // 本周期新出现的序号空洞数（首传丢失）
    std::uint64_t stat_bytes_ = 0;           // 本周期出帧字节数
    std::uint32_t stat_last_ts_ = 0;         // 最近出帧的 RTP ts
    bool          stat_has_ts_ = false;
    std::uint64_t stat_window_start_ms_ = 0;

    // 增量扫描状态：上次组帧因 seq 空洞返回时记录洞位置（resume_seq_）与
    // 当时的 head（resume_head_）。仅当 head 未变（未出帧/丢帧/过期/重置）
    // 时有效，洞未填上则直接返回，避免每包重复扫描整帧。
    std::uint16_t resume_seq_ = 0;
    std::uint16_t resume_head_ = 0;
    bool          resume_valid_ = false;
};

}  // namespace xrtc

#endif  // XRTC_RTC_RTP_VIDEO_JITTER_BUFFER_H_
