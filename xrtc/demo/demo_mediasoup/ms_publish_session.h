#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "rtc/xrtc_api.h"

namespace demo {
class MediaCapture;
}  // namespace demo

namespace ms {

// 发布会话：一个 xrtc PeerConnection（音视频双 sendonly 轨）+ 一个 MediaCapture。
//
// 生命周期：
//   CreateOffer() 建 PC/轨并产出 offer SDP；
//   SetAnswer()  喂入服务端 recvonly answer，启动 ICE/DTLS；
//   StartCapture() 启动 FFmpeg 采集并把编码帧写入本地轨；
//   Close() 停采集、关 PC。
//
// 线程：采集回调在 MediaCapture 线程，直接调 MediaTrack::WriteFrame（API 允许）；
// xrtc 回调在内部任务队列，PLI 经 OnKeyFrameRequested 转发给采集器。
class PublishSession {
public:
    struct Options {
        bool send_video = true;
        bool send_audio = true;
        // 可选本地文件（mp4）推流；空则走摄像头/测试源回退。
        std::string input_file;
        // 桌面屏幕共享推流（Windows gdigrab 抓全屏）；为 true 时忽略 input_file。
        bool screen_capture = false;
        // 摄像头与抓屏同时推流：两路视频独立采集、独立 track，音频只取摄像头实例。
        bool camera_and_screen = false;
        // simulcast 三档推流（180p/360p/720p 固定码率）；仅对视频生效。
        bool simulcast = false;
        // ---- 单流模式编码实验参数（验证关键帧突发/服务器下行带宽假设）----
        // 视频目标码率（kbps）；同时收紧 GCC 总上限（+音频 64k）。
        std::uint32_t video_bitrate_kbps = 800;
        // GOP 长度（秒）：越小关键帧越频繁。
        int gop_seconds = 5;
        // VBV 缓冲时长（毫秒，按目标码率折算）：直接决定关键帧最大突发体积。
        // 调大可模拟海思平台 150~200KB 超大关键帧，调小则码流更平滑。
        std::uint32_t vbv_buffer_ms = 1000;
        // x264 intra-refresh：消除大 IDR 突发（对照组）。
        bool intra_refresh = false;
        // x264 ratetol（百分数）：1 = 0.01 严格 CBR（默认）；复现大关键帧
        // 突发需放宽到 100（=1.0），否则码控把关键帧压到 ~3 倍平均帧。
        int ratetol_x100 = 1;
        // CRF（质量优先）模式（-1 = 关闭）：模拟海思硬编——关键帧按画质
        // 产出大尺寸，突发上限 = VBV 缓冲，平均码率被 vbv-maxrate 钳制。
        int crf = -1;
        // x264 ipratio（x10；0 = x264 默认 1.4）：加大后关键帧显著变大
        // （ipratio=50 即 5.0 时 1080p 噪点素材关键帧 150~200KB），同时
        // 关闭 scenecut，关键帧严格按 GOP 周期出现。
        int ipratio_x10 = 0;
        // GCC 码率联动开关：false 时忽略 GCC 下发的编码目标，保持固定码率
        // （排除码率浮动对实验的干扰）。
        bool gcc_adapt = true;
        // 按需推流（方案 2）：默认开启，publish 后待机不喂帧，收到服务端
        // producerDemand(active=true) 才开始发流并立即请求关键帧。
        bool on_demand = true;
    };

    struct ProducerBinding {
        std::string id;
        std::string mid;
        std::string kind;
    };

    explicit PublishSession(Options options);
    ~PublishSession();

    PublishSession(const PublishSession&) = delete;
    PublishSession& operator=(const PublishSession&) = delete;

    // 建 PC、本地轨，生成并 SetLocalDescription(offer)，返回 offer SDP。
    bool CreateOffer(std::string* out_offer, std::string* error);
    // 应用服务端 answer；成功后 ICE/DTLS 开始连通。
    bool SetAnswer(const std::string& answer_sdp, std::string* error);
    std::shared_ptr<xrtc::RtpTransceiver> AddTrack(xrtc::MediaTrackKind kind,
                                                   const std::string& stream_id);
    bool RemoveTrack(xrtc::MediaTrackKind kind);
    bool ReplaceTrack(const std::string& mid,
                      std::shared_ptr<xrtc::MediaTrack> track);
    // 启动采集与喂帧（须在 SetAnswer 之后；先启动也可，帧在连通后发出）。
    bool StartCapture(std::string* error);
    void StopCapture();

    // 本端视频每档分辨率标签（JSON 数组字符串，如 '["180p","360p","720p"]"）；
    // 随 publish 请求带给服务端，用于其他端选档 UI 按实际档位标注。空串=
    // 未提供（服务端退回按码率估算，xrtc 无 maxBitrate 概念会误标 180p）。
    // simulcast=固定三档；单流文件输入=探测素材分辨率；单流无文件输入=
    // 测试源 640x480（480p）；屏幕共享取决于桌面分辨率，不提供。
    std::string VideoLayerLabelsJson() const;

    // 按 mid 标注各发送轨的语义类型（JSON 对象字符串，如
    // '{"0":"camera","1":"screen","2":"mic"}'），随 publish 请求上报给服务端，
    // 供 Web/其他订阅端自动识别屏幕共享并切入主舞台。空串=无活跃轨。
    std::string TrackMetaJson() const;

    // 连接状态变化（xrtc 用户队列线程）。
    void SetConnectionStateHandler(
        std::function<void(xrtc::PeerConnectionState)> handler) {
        conn_state_handler_ = std::move(handler);
    }
    // 远端 PLI/FIR 关键帧请求（xrtc 用户队列线程）。
    void SetKeyFrameHandler(std::function<void()> handler) {
        keyframe_handler_ = std::move(handler);
    }

    xrtc::PeerConnection* NativePeer() const { return pc_.get(); }
    xrtc::PeerConnectionState ConnectionState() const {
        return pc_ ? pc_->GetConnectionState() : xrtc::PeerConnectionState::kClosed;
    }
    bool IsCapturing() const { return capturing_.load(); }
    bool HasVideo() const { return options_.send_video; }
    bool HasAudio() const { return options_.send_audio; }

    // 绑定服务端 publish 返回的 producerId <-> mid/kind，用于按需推流事件路由。
    void BindProducers(const std::vector<ProducerBinding>& bindings);
    // 响应服务端 producerDemand 通知（信令读线程调用）：启停对应轨的发流，
    // 视频轨从待机恢复时立即请求关键帧。
    void OnProducerDemand(const std::string& producer_id, bool active);

    // 响应远端 PLI/FIR：让采集器下一帧强制输出 IDR（无采集时为空操作）。
    void RequestKeyFrame();

    // ---- 发布侧 DataChannel（DC_FORWARD §6.2）----
    struct PublishedDataChannel {
        std::string data_producer_id;
        std::string label;
        std::uint16_t stream_id = 0;
        std::shared_ptr<xrtc::DataChannel> channel;
    };

    bool HasDataChannelSdp() const { return has_data_channel_sdp_; }
    void MarkDataChannelSdpNegotiated() { has_data_channel_sdp_ = true; }
    // 使用服务端 publishData 分配的 streamId 建 negotiated DataChannel。
    std::shared_ptr<xrtc::DataChannel> CreateDataChannel(
        const std::string& data_producer_id,
        const std::string& label,
        std::uint16_t stream_id,
        bool ordered = true);
    // 按 label 发送文本消息（通道需处于 kOpen）。
    bool SendDataText(const std::string& label, const std::string& text);
    // 关闭并移除指定 label 对应的本地 DataChannel，返回其 dataProducerId（未找到返回空串）。
    std::string CloseDataChannelByLabel(const std::string& label);
    // 关闭并清空全部本地发布 DataChannel（resetPublish / 退出清理用）。
    void CloseAllDataChannels();
    std::vector<PublishedDataChannel> DataChannels() const;
    std::uint64_t TotalDataMessagesSent() const;

private:
    void OnVideoFrame(std::uint32_t layer,
                      std::shared_ptr<std::vector<std::uint8_t>> annex_b,
                      bool keyframe, std::uint64_t pts_ms);
    void OnScreenVideoFrame(std::uint32_t layer,
                            std::shared_ptr<std::vector<std::uint8_t>> annex_b,
                            bool keyframe, std::uint64_t pts_ms);
    void OnAudioFrame(std::shared_ptr<std::vector<std::uint8_t>> opus,
                      std::uint64_t pts_ms, std::uint64_t duration_ms);
    void OnEncoderBitrate(std::uint32_t bitrate_bps);
    void OnSimulcastLayers(
        const std::vector<xrtc::SimulcastLayerUpdate>& updates);

    enum class DemandSlot { kVideo, kScreen, kAudio };
    void ApplyDemandSlot(DemandSlot slot, bool active);

    Options options_;
    std::shared_ptr<xrtc::PeerConnection> pc_;
    std::shared_ptr<xrtc::RtpTransceiver> v_tx_;
    std::shared_ptr<xrtc::RtpTransceiver> a_tx_;
    std::shared_ptr<xrtc::MediaTrack> v_track_;
    std::shared_ptr<xrtc::MediaTrack> a_track_;
    std::shared_ptr<xrtc::RtpTransceiver> screen_tx_;
    std::shared_ptr<xrtc::MediaTrack> screen_track_;
    std::unique_ptr<demo::MediaCapture> capture_;
    std::unique_ptr<demo::MediaCapture> screen_capture_;
    std::atomic<bool> capturing_{false};

    // 按需推流状态（方案 2）：原子位供采集线程无锁快速判定，映射表由 demand_mu_ 保护。
    std::mutex demand_mu_;
    std::map<std::string, DemandSlot> producer_slots_;
    std::map<std::string, bool> pending_demand_;
    std::atomic<bool> video_demanded_{false};
    std::atomic<bool> screen_demanded_{false};
    std::atomic<bool> audio_demanded_{false};

    std::function<void(xrtc::PeerConnectionState)> conn_state_handler_;
    std::function<void()> keyframe_handler_;

    // 发布侧 DataChannel（mu 保护，支持 stdin / 主线程并发访问）。
    mutable std::mutex dc_mu_;
    std::vector<PublishedDataChannel> data_channels_;
    bool has_data_channel_sdp_ = false;

    // 编码器码率调整节流：testsrc 等静态源下 GCC 估计会频繁波动，
    // 限制两次 reopen 的最小间隔，避免编码器反复重建（不影响 PLI 的即时 IDR）。
    std::chrono::steady_clock::time_point last_bitrate_change_{};
};

}  // namespace ms
