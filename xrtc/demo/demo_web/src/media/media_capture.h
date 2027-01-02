#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace demo {

// 媒体采集 + 编码（内部使用 FFmpeg C API）。视频、音频各自独立线程，一路失败不影响另一路。
// 无麦克风时音频回退 lavfi anullsrc（静音）；无摄像头时视频回退 lavfi testsrc（测试图）。
// 回调时间戳单位毫秒：视频取编码器 PTS 或 steady_clock；音频 PTS 按帧时长累进。
class MediaCapture {
public:
    using EncodedVideoFn =
        std::function<void(std::shared_ptr<std::vector<std::uint8_t>> annexB, bool keyframe, std::uint64_t pts_ms)>;
    using EncodedAudioFn = std::function<void(std::shared_ptr<std::vector<std::uint8_t>> opus,
                                              std::uint64_t pts_ms, std::uint64_t duration_ms)>;

    MediaCapture() = default;
    MediaCapture(const MediaCapture&) = delete;
    MediaCapture& operator=(const MediaCapture&) = delete;

    void Start(EncodedVideoFn on_video, EncodedAudioFn on_audio);
    void Stop();

    // 可选本地媒体文件（mp4 等）作为输入源，须在 Start 之前设置。
    // 设置后视频/音频线程各自打开该文件、取对应类型流，按媒体时钟回放并
    // 循环；为空则保持原有 摄像头/虚拟源 回退行为。
    void SetInputFile(std::string path) { input_file_ = std::move(path); }

    bool HasVideo() const { return has_video_.load(); }
    bool HasAudio() const { return has_audio_.load(); }

    // GCC 拥塞控制码率联动：请求调整视频编码目标码率（bps，内部钳制到
    // [50k, 8M]）。视频线程在下一帧编码前重建编码器生效（重建后首帧为 IDR）。
    void SetVideoBitrateBps(std::uint32_t bps);
    std::uint32_t VideoBitrateBps() const { return video_bitrate_bps_.load(); }

    // 远端关键帧请求（xrtc OnKeyFrameRequested，源自 PLI/FIR）：视频线程在
    // 下一帧编码前把该帧强制为 IDR，无需重建编码器。
    void RequestKeyFrame() { key_frame_requested_.store(true); }

private:
    void RunVideoThread();
    void RunAudioThread();

    std::atomic<bool> run_{false};
    std::thread video_thread_;
    std::thread audio_thread_;
    std::atomic<bool> has_video_{false};
    std::atomic<bool> has_audio_{false};
    // Start 前设置的本地文件源；空表示走 摄像头/虚拟源 回退。
    std::string input_file_;
    EncodedVideoFn on_video_;
    EncodedAudioFn on_audio_;
    std::mutex cb_mu_;
    // 当前生效的视频码率与待应用的新码率（0 表示无待应用值）。
    std::atomic<std::uint32_t> video_bitrate_bps_{800 * 1000};
    std::atomic<std::uint32_t> pending_video_bitrate_bps_{0};
    // 待生效的强制 IDR 请求（PLI/FIR 响应）；编码线程逐帧取走。
    std::atomic<bool> key_frame_requested_{false};
};

} // namespace demo
