#pragma once

#include <algorithm>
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
    // Simulcast 视频层配置；下标即 spatial layer（0 = 最低档）。
    struct VideoLayerConfig {
        std::uint32_t width = 0;       // 编码分辨率（自动取偶）
        std::uint32_t height = 0;
        std::uint32_t bitrate_bps = 0;     // 该层常态目标码率
        // 该层码率下限（砍层线）：层间分配（simulcast-design.md §3.3）分不到
        // min 时库内暂停该层发送流并下发 active=false，这里同步停编码。
        std::uint32_t min_bitrate_bps = 0;
    };

    // simulcast 单层运行状态（库内层间分配器下发；索引 = spatial layer）。
    struct LayerStatus {
        bool active = true;
        // 编码器目标码率；0 = 保持当前值。库内下发时恒为存活层的目标值。
        std::uint32_t bitrate_bps = 0;
    };

    // layer：simulcast 层下标（单流模式恒为 0）。
    using EncodedVideoFn =
        std::function<void(std::uint32_t layer,
                           std::shared_ptr<std::vector<std::uint8_t>> annexB,
                           bool keyframe, std::uint64_t pts_ms)>;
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

    // 探测媒体文件的视频分辨率（不启动采集，独立打开/关闭）。失败返回 false。
    static bool ProbeFileVideoSize(const std::string& path,
                                   std::uint32_t* width, std::uint32_t* height);

    // 禁用本实例的音频采集，供纯视频的第二采集源使用。
    void SetAudioEnabled(bool enabled) { audio_enabled_ = enabled; }

    // 桌面屏幕共享（Windows gdigrab 抓全屏），须在 Start 之前设置。
    // 优先级：input_file_ > screen_capture_ > 摄像头/虚拟源回退；打开失败
    // 自动回退后续源。抓屏天然实时出帧（30fps），不做媒体时钟回放；
    // 音频不受影响（仍走麦克风/静音源）。
    void SetScreenCapture(bool enabled) { screen_capture_ = enabled; }

    // Simulcast 发送层（≥2 层生效），须在 Start 之前设置。设置后视频线程
    // 对同一采集帧逐层缩放并各用一个 x264 实例编码，层 GOP 2s；码率与
    // 存活由库内层间分配器经 SetLayerStatus 运行时下发。
    void SetVideoLayers(std::vector<VideoLayerConfig> layers) {
        video_layers_ = std::move(layers);
    }
    std::size_t VideoLayerCount() const { return video_layers_.size(); }

    // simulcast 层间分配结果下发（xrtc SetOnSimulcastLayerCallback）：暂停
    // 层停喂帧（编码器不耗 CPU），恢复层/码率变化层重建编码器并按新码率
    // 编码（重建后首帧必为 IDR）。单流模式忽略。可在运行中调用。
    void SetLayerStatus(std::vector<LayerStatus> status);

    bool HasVideo() const { return has_video_.load(); }
    bool HasAudio() const { return has_audio_.load(); }

    // GCC 拥塞控制码率联动：请求调整视频编码目标码率（bps，内部钳制到
    // [50k, 8M]）。视频线程在下一帧编码前重建编码器生效（重建后首帧为 IDR）。
    // 仅单流模式生效；simulcast 模式各层码率经 SetLayerStatus 下发。
    void SetVideoBitrateBps(std::uint32_t bps);
    std::uint32_t VideoBitrateBps() const { return video_bitrate_bps_.load(); }

    // 远端关键帧请求（xrtc OnKeyFrameRequested，源自 PLI/FIR）：视频线程在
    // 下一帧编码前把该帧强制为 IDR，无需重建编码器。
    void RequestKeyFrame() { key_frame_requested_.store(true); }

    // ---- 实验性编码参数（须在 Start 之前设置，验证关键帧突发/带宽假设用）----

    // 初始视频码率（单流模式）；与 SetVideoBitrateBps 不同，直接改初始值，
    // 不经过 pending 重建。
    void SetInitialVideoBitrateBps(std::uint32_t bps) {
        video_bitrate_bps_.store(std::clamp<std::uint32_t>(bps, 50 * 1000, 8 * 1000 * 1000));
    }
    // GOP 长度（秒）；仅单流模式（simulcast 固定 2s）。
    void SetGopSeconds(int sec) { gop_seconds_ = sec > 0 ? sec : 5; }
    // VBV 缓冲时长（毫秒，按目标码率折算成 vbv-bufsize）：决定单帧（关键帧）
    // 允许的最大突发体积。越小码流越平滑、关键帧越小，但画质波动更大。
    void SetVbvBufferMs(std::uint32_t ms) { vbv_buffer_ms_ = ms; }
    // x264 intra-refresh：周期刷新改为分散的 I 条带，消除大 IDR 突发。
    // 远端 PLI/FIR 仍可按需强制真 IDR（新订阅者入组不受影响）。
    void SetIntraRefresh(bool enabled) { intra_refresh_ = enabled; }
    // x264 ratetol（百分数，1 = 0.01 = 严格 CBR）：平均码率容差。严格 CBR 下
    // 关键帧无法借用 VBV 缓冲（实测被压到 ~3 倍平均帧），要复现大关键帧
    // 突发需放宽到 100（=1.0）。
    void SetRateTolX100(int x100) { ratetol_x100_ = x100 > 0 ? x100 : 1; }
    // CRF（质量优先）模式（-1 = 关闭，默认走 ABR 码控）：模拟海思硬编行为
    // ——关键帧按画质产出大尺寸，VBV 缓冲决定突发上限，平均码率被
    // vbv-maxrate 钳制。开启后 bit_rate/ratetol 不再生效。
    void SetCrf(int crf) { crf_ = crf; }
    // x264 ipratio（I/P 帧 QP 比，x10；0 = 用 x264 默认 1.4）：加大后 I 帧
    // QP 远低于 P 帧，关键帧显著变大（实测 ipratio=5.0 时 1080p 噪点素材
    // 关键帧达 150~200KB），用于模拟海思硬编的固定 GOP 大关键帧。
    // 设置后同时关闭 scenecut，关键帧严格按 GOP 周期出现。
    void SetIpratioX10(int x10) { ipratio_x10_ = x10; }

private:
    void RunVideoThread();
    void RunAudioThread();

    std::atomic<bool> run_{false};
    std::thread video_thread_;
    std::thread audio_thread_;
    std::atomic<bool> has_video_{false};
    std::atomic<bool> has_audio_{false};
    bool audio_enabled_ = true;
    // Start 前设置的本地文件源；空表示走 摄像头/虚拟源 回退。
    std::string input_file_;
    // Start 前设置的屏幕共享开关（桌面抓屏）；优先级低于 input_file_。
    bool screen_capture_ = false;
    // Start 前设置的 simulcast 层；空 = 单流。
    std::vector<VideoLayerConfig> video_layers_;
    // simulcast 各层运行状态（SetLayerStatus 写入，视频线程逐帧读取）。
    std::mutex layer_mu_;
    std::vector<LayerStatus> layer_status_;
    EncodedVideoFn on_video_;
    EncodedAudioFn on_audio_;
    std::mutex cb_mu_;
    // 当前生效的视频码率与待应用的新码率（0 表示无待应用值）。
    std::atomic<std::uint32_t> video_bitrate_bps_{800 * 1000};
    std::atomic<std::uint32_t> pending_video_bitrate_bps_{0};
    // 待生效的强制 IDR 请求（PLI/FIR 响应）；编码线程逐帧取走。
    std::atomic<bool> key_frame_requested_{false};
    // 实验性编码参数（Start 前设置；见对应 setter 注释）。
    int gop_seconds_ = 5;
    std::uint32_t vbv_buffer_ms_ = 1000;
    bool intra_refresh_ = false;
    int ratetol_x100_ = 1;
    int crf_ = -1;
    int ipratio_x10_ = 0;
};

} // namespace demo
