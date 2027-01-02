#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "rtc/xrtc_api.h"

namespace demo {

// 单个观看端（浏览器）会话：基于 xrtc C++20 API 的 H.264/Opus 双向媒体与 DataChannel 验证端。
// 本端为 offerer，ICE 走 trickle（候选经信令逐个送达）。
class XRtcSession {
public:
    struct Options {
        std::string stun_url = "stun:stun.l.google.com:19302";
        bool send_video = true;
        bool send_audio = true;
        bool enable_data_channel = true;
    };

    using LocalIceJsonFn = std::function<void(const char* candidate_json_or_null)>;

    explicit XRtcSession(Options options);
    ~XRtcSession();

    XRtcSession(const XRtcSession&) = delete;
    XRtcSession& operator=(const XRtcSession&) = delete;
    XRtcSession(XRtcSession&&) = delete;
    XRtcSession& operator=(XRtcSession&&) = delete;

    void SetLocalIceHandler(LocalIceJsonFn fn);

    // 浏览器上行媒体帧（组帧完成后的 H.264/Opus 编码帧）订阅。
    // 回调在 xrtc 内部线程执行，必须快进快出（如 MediaPlayer::Push*Frame）。
    void SetOnInboundFrame(xrtc::OnFrameCallback cb);

    // 连接状态变化订阅（在 XRtcSession 自身日志之后触发，xrtc 内部线程）。
    // 供 XRtcManager 在 disconnected/failed/closed 时清理会话：WS 断开不一定
    // 能被及时检测到（浏览器刷新场景），以 RTC 侧状态为准。
    void SetOnConnectionStateChange(std::function<void(xrtc::PeerConnectionState)> cb);

    // GCC 码率联动：applier 应用新的视频编码码率（bps），query 返回当前码率。
    void SetVideoBitrateApplier(std::function<void(std::uint32_t)> fn) {
        video_bitrate_applier_ = std::move(fn);
    }
    void SetVideoBitrateQuery(std::function<std::uint32_t()> fn) {
        video_bitrate_query_ = std::move(fn);
    }

    bool CreateOffer(std::string* out_sdp, std::string* error_message);
    bool ApplyRemoteAnswer(const std::string& sdp, std::string* error_message);
    void AddRemoteIce(const std::string& ice_candidate_line);

    // 给 XRtcManager 用于推流 fan-out。
    xrtc::MediaTrack* VideoTrack() const { return v_track_.get(); }
    xrtc::MediaTrack* AudioTrack() const { return a_track_.get(); }
    xrtc::PeerConnection* NativePeer() const { return pc_.get(); }

private:
    static std::string StripCandidatePrefix(const std::string& line);
    void OnLocalIce(const xrtc::IceCandidate& cand);
    void OnConnectionStateChange(xrtc::PeerConnectionState state);
    void OnInboundFrame(const xrtc::Frame& frame);
    // 视频轨「编码器就绪」码率（内部 BitrateAllocator 输出）：5% 滞回后应用。
    void OnVideoEncoderBitrate(std::uint32_t bitrate_bps);
    void MaybeLogInboundStats();
    void StartInboundStatsLogger();
    void StopInboundStatsLogger();

    Options opts_;
    std::shared_ptr<xrtc::PeerConnection> pc_;
    std::shared_ptr<xrtc::RtpTransceiver> v_tx_;
    std::shared_ptr<xrtc::RtpTransceiver> a_tx_;
    std::shared_ptr<xrtc::MediaTrack> v_track_;
    std::shared_ptr<xrtc::MediaTrack> a_track_;
    std::shared_ptr<xrtc::DataChannel> dc_;
    LocalIceJsonFn ice_fn_;
    xrtc::OnFrameCallback inbound_frame_cb_;
    std::function<void(xrtc::PeerConnectionState)> conn_state_cb_;
    std::function<void(std::uint32_t)> video_bitrate_applier_;
    std::function<std::uint32_t()> video_bitrate_query_;
    bool answer_applied_ = false;
    std::mutex remote_ice_mu_;
    std::vector<std::string> pending_remote_ice_;

    // 浏览器上行媒体在 PeerConnection 组帧后的统计，用于观察接收/JitterBuffer 路径。
    std::atomic<std::uint64_t> inbound_video_frames_{0};
    std::atomic<std::uint64_t> inbound_audio_frames_{0};
    std::atomic<std::uint64_t> inbound_video_bytes_{0};
    std::atomic<std::uint64_t> inbound_audio_bytes_{0};
    std::atomic<std::uint64_t> inbound_video_frames_total_{0};
    std::atomic<std::uint64_t> inbound_audio_frames_total_{0};
    std::atomic<std::uint64_t> inbound_video_bytes_total_{0};
    std::atomic<std::uint64_t> inbound_audio_bytes_total_{0};
    std::mutex inbound_stats_wait_mu_;
    std::condition_variable_any inbound_stats_wait_cv_;
    std::jthread inbound_stats_thread_;
};

} // namespace demo
