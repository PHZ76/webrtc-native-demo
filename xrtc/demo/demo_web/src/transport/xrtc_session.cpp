#include "demo_log.h"
#include "transport/xrtc_session.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <utility>

#include "net/time_utils.h"

namespace demo {
namespace {

void LogTextBlock(const char* tag, const std::string& value)
{
    demo::Logf( "[XRtcSession] %s (%zu bytes)\n%s\n", tag, value.size(), value.c_str());
}

const char* PeerConnectionStateToString(xrtc::PeerConnectionState s)
{
    switch (s) {
    case xrtc::PeerConnectionState::kNew:           return "new";
    case xrtc::PeerConnectionState::kConnecting:    return "connecting";
    case xrtc::PeerConnectionState::kConnected:     return "connected";
    case xrtc::PeerConnectionState::kDisconnected:  return "disconnected";
    case xrtc::PeerConnectionState::kFailed:        return "failed";
    case xrtc::PeerConnectionState::kClosed:        return "closed";
    }
    return "unknown";
}

// 把 xrtc::IceCandidate 序列化为 RFC8829 JSON：
//   {"candidate":"<line>","sdpMid":"0","sdpMLineIndex":0}
std::string CandidateToJson(const xrtc::IceCandidate& c)
{
    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  "{\"candidate\":\"candidate:%s %u udp %u %s %u typ %s\","
                  "\"sdpMid\":\"%s\",\"sdpMLineIndex\":%u}",
                  c.foundation.c_str(),
                  c.component,
                  c.priority,
                  c.address.c_str(),
                  static_cast<unsigned>(c.port),
                  c.type.c_str(),
                  c.sdp_mid.c_str(),
                  static_cast<unsigned>(c.sdp_mline_index));
    return buf;
}

} // namespace

std::string XRtcSession::StripCandidatePrefix(const std::string& line)
{
    const char* pref = "candidate:";
    if (line.size() >= std::strlen(pref) && line.compare(0, std::strlen(pref), pref) == 0) {
        return line.substr(std::strlen(pref));
    }
    return line;
}

XRtcSession::XRtcSession(Options options) : opts_(std::move(options)) {}

XRtcSession::~XRtcSession()
{
    StopInboundStatsLogger();
    ice_fn_ = nullptr;
    if (pc_) {
        pc_->Close();
    }
    v_tx_.reset();
    a_tx_.reset();
    v_track_.reset();
    a_track_.reset();
    dc_.reset();
    pc_.reset();
}

void XRtcSession::SetLocalIceHandler(LocalIceJsonFn fn)
{
    ice_fn_ = std::move(fn);
}

void XRtcSession::SetOnInboundFrame(xrtc::OnFrameCallback cb)
{
    inbound_frame_cb_ = std::move(cb);
}

void XRtcSession::SetOnConnectionStateChange(std::function<void(xrtc::PeerConnectionState)> cb)
{
    conn_state_cb_ = std::move(cb);
}

void XRtcSession::OnLocalIce(const xrtc::IceCandidate& cand)
{
    const std::string j = CandidateToJson(cand);
    demo::Logf( "[XRtcSession] local ice candidate %s\n", j.c_str());
    if (ice_fn_) {
        ice_fn_(j.c_str());
    }
}

void XRtcSession::OnConnectionStateChange(xrtc::PeerConnectionState state)
{
    demo::Logf( "[XRtcSession] peer connection state changed: %s (%d)\n",
                 PeerConnectionStateToString(state), static_cast<int>(state));
    if (conn_state_cb_) {
        conn_state_cb_(state);
    }
}

void XRtcSession::OnVideoEncoderBitrate(std::uint32_t bitrate_bps)
{
    // 码率已由 xrtc 内部 BitrateAllocator 分配到轨级，可直接喂编码器；
    // 这里只做 5% 滞回，避免 GCC 小幅波动导致编码器频繁重建。
    const std::uint32_t current = video_bitrate_query_ ? video_bitrate_query_() : bitrate_bps;
    const std::uint32_t diff = bitrate_bps > current ? bitrate_bps - current : current - bitrate_bps;
    if (current != 0 && diff * 20 < current) {
        return;
    }
    demo::Logf( "[XRtcSession] encoder bitrate: apply video %u -> %u bps\n",
                 current, bitrate_bps);
    if (video_bitrate_applier_) {
        video_bitrate_applier_(bitrate_bps);
    }
}

void XRtcSession::OnInboundFrame(const xrtc::Frame& frame)
{
    if (frame.kind == xrtc::MediaTrackKind::kVideo) {
        inbound_video_frames_.fetch_add(1, std::memory_order_relaxed);
        inbound_video_bytes_.fetch_add(frame.size, std::memory_order_relaxed);
        inbound_video_frames_total_.fetch_add(1, std::memory_order_relaxed);
        inbound_video_bytes_total_.fetch_add(frame.size, std::memory_order_relaxed);
    } else if (frame.kind == xrtc::MediaTrackKind::kAudio) {
        inbound_audio_frames_.fetch_add(1, std::memory_order_relaxed);
        inbound_audio_bytes_.fetch_add(frame.size, std::memory_order_relaxed);
        inbound_audio_frames_total_.fetch_add(1, std::memory_order_relaxed);
        inbound_audio_bytes_total_.fetch_add(frame.size, std::memory_order_relaxed);
    }
    if (inbound_frame_cb_) {
        inbound_frame_cb_(frame);
    }
}

void XRtcSession::MaybeLogInboundStats()
{
    const auto video_frames = inbound_video_frames_.exchange(0, std::memory_order_relaxed);
    const auto video_bytes = inbound_video_bytes_.exchange(0, std::memory_order_relaxed);
    const auto audio_frames = inbound_audio_frames_.exchange(0, std::memory_order_relaxed);
    const auto audio_bytes = inbound_audio_bytes_.exchange(0, std::memory_order_relaxed);
    demo::Logf(
                 "[XRtcSession] inbound media / last 1s (post-JitterBuffer): "
                 "video +%llu frames, +%llu bytes (total %llu/%llu); "
                 "audio +%llu frames, +%llu bytes (total %llu/%llu)\n",
                 static_cast<unsigned long long>(video_frames),
                 static_cast<unsigned long long>(video_bytes),
                 static_cast<unsigned long long>(inbound_video_frames_total_.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(inbound_video_bytes_total_.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(audio_frames),
                 static_cast<unsigned long long>(audio_bytes),
                 static_cast<unsigned long long>(inbound_audio_frames_total_.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(inbound_audio_bytes_total_.load(std::memory_order_relaxed)));
}

void XRtcSession::StartInboundStatsLogger()
{
    StopInboundStatsLogger();
    inbound_stats_thread_ = std::jthread([this](std::stop_token stop) {
        std::unique_lock<std::mutex> lock(inbound_stats_wait_mu_);
        while (!stop.stop_requested()) {
            inbound_stats_wait_cv_.wait_for(lock, stop, std::chrono::seconds(1), [] {
                return false;
            });
            if (stop.stop_requested()) {
                break;
            }
            lock.unlock();
            MaybeLogInboundStats();
            lock.lock();
        }
    });
}

void XRtcSession::StopInboundStatsLogger()
{
    if (!inbound_stats_thread_.joinable()) {
        return;
    }
    inbound_stats_thread_.request_stop();
    inbound_stats_wait_cv_.notify_all();
    inbound_stats_thread_.join();
}

bool XRtcSession::CreateOffer(std::string* out_sdp, std::string* error_message)
{
    auto fail = [&](const char* msg) -> bool {
        if (error_message != nullptr) {
            *error_message = msg;
        }
        demo::Logf( "[XRtcSession] %s\n", msg);
        v_tx_.reset();
        a_tx_.reset();
        v_track_.reset();
        a_track_.reset();
        if (pc_) {
            pc_->Close();
            pc_.reset();
        }
        return false;
    };

    pc_ = xrtc::PeerConnection::Create();
    xrtc::RtcConfiguration cfg{};
    cfg.ice_transport_policy = xrtc::IceTransportPolicy::kAll;
    if (!opts_.stun_url.empty()) {
        xrtc::IceServer s{};
        s.url = opts_.stun_url;
        cfg.ice_servers.push_back(std::move(s));
    }

    pc_->SetOnIceCandidateCallback(
        [this](const xrtc::IceCandidate& c) { OnLocalIce(c); });
    pc_->SetOnConnectionStateChangeCallback(
        [this](xrtc::PeerConnectionState s) { OnConnectionStateChange(s); });
    pc_->SetOnTrackCallback(
        [this](std::shared_ptr<xrtc::RtpTransceiver> tx) {
            if (!tx) return;
            auto track = tx->RemoteTrack();
            if (!track) return;
            demo::Logf( "[XRtcSession] remote track: kind=%d mid=%s\n",
                         static_cast<int>(track->Kind()), tx->Mid().c_str());
            track->SetOnFrame(
                [this](const xrtc::Frame& f) { OnInboundFrame(f); });
        });
    pc_->SetOnDataChannelCallback(
        [](std::shared_ptr<xrtc::DataChannel> dc) {
            if (!dc) return;
            demo::Logf( "[XRtcSession] remote data channel open: %s id=%u\n",
                         dc->Label().c_str(), static_cast<unsigned>(dc->Id()));
        });
    // 总目标码率仅作诊断日志；编码器码率走轨级 SetOnEncoderBitrateCallback。
    pc_->SetOnTargetBitrateChangeCallback(
        [](std::uint32_t bps) {
        demo::Logf( "[XRtcSession] GCC total target bitrate: %u bps\n", bps);
    });

    if (!pc_->Init(cfg)) {
        return fail("xrtc::PeerConnection::Init failed");
    }

    if (opts_.send_video) {
        v_track_ = pc_->CreateLocalTrack(xrtc::MediaTrackKind::kVideo, "v0");
        if (!v_track_) {
            return fail("CreateLocalTrack(video) failed");
        }
        // addTrack 默认 kSendRecv：本端推流同时接收浏览器回传媒体。
        v_tx_ = pc_->AddTrack(v_track_, "s0");
        if (!v_tx_) {
            return fail("AddTrack(video) failed");
        }
        // GCC 总码率由 xrtc 内部 BitrateAllocator 分配到轨；回调值直接喂编码器。
        v_tx_->SetOnEncoderBitrateCallback(
            [this](std::uint32_t bps) { OnVideoEncoderBitrate(bps); });
    }
    if (opts_.send_audio) {
        a_track_ = pc_->CreateLocalTrack(xrtc::MediaTrackKind::kAudio, "a0");
        if (!a_track_) {
            return fail("CreateLocalTrack(audio) failed");
        }
        a_tx_ = pc_->AddTrack(a_track_, "s0");
        if (!a_tx_) {
            return fail("AddTrack(audio) failed");
        }
        // 音频为固定 64k Opus CBR：min=max，分配时最先保底、不参与伸缩。
        xrtc::RtpBitrateConfig audio_cfg;
        audio_cfg.min_bitrate_bps = 64 * 1000;
        audio_cfg.max_bitrate_bps = 64 * 1000;
        a_tx_->SetBitrateConfig(audio_cfg);
    }

    if (opts_.enable_data_channel) {
        xrtc::DataChannelInit dc_init{};
        dc_init.ordered = true;
        dc_ = pc_->CreateDataChannel("xrtc-control", dc_init);
        if (dc_) {
            dc_->SetOnOpen([dc = dc_]() {
                static constexpr char kHello[] = "hello from xrtc";
                dc->SendText(kHello);
            });
            dc_->SetOnMessage([](const xrtc::DataChannelMessage& msg) {
                const auto preview_size = static_cast<int>(std::min<std::uint32_t>(msg.size, 256));
                demo::Logf(
                             "[XRtcSession] data channel message binary=%d size=%u text=\"%.*s\"\n",
                             static_cast<int>(msg.binary), msg.size, preview_size,
                             msg.binary || msg.data == nullptr ? "" : reinterpret_cast<const char*>(msg.data));
            });
        }
    }

    // 告知 GCC 初始编码器目标码率（视频当前码率 + Opus 64k），供 ALR 判定。
    pc_->SetDesiredSendBitrate(
        (video_bitrate_query_ ? video_bitrate_query_() : 800 * 1000) + 64 * 1000);

    std::string sdp;
    if (!pc_->CreateOffer(&sdp)) {
        return fail("CreateOffer failed");
    }    if (out_sdp != nullptr) {
        *out_sdp = sdp;
    }
    LogTextBlock("offer sdp", sdp);
    if (!pc_->SetLocalDescription(xrtc::SdpType::kOffer, sdp)) {
        return fail("SetLocalDescription failed");
    }
    StartInboundStatsLogger();
    return true;
}

bool XRtcSession::ApplyRemoteAnswer(const std::string& sdp, std::string* error_message)
{
    if (!pc_) {
        if (error_message != nullptr) {
            *error_message = "ApplyRemoteAnswer: no peer connection";
        }
        return false;
    }
    if (!pc_->SetRemoteDescription(xrtc::SdpType::kAnswer, sdp)) {
        if (error_message != nullptr) {
            *error_message = "SetRemoteDescription(answer) failed";
        }
        return false;
    }
    answer_applied_ = true;

    std::vector<std::string> pend;
    {
        std::lock_guard<std::mutex> lk(remote_ice_mu_);
        pend.swap(pending_remote_ice_);
    }
    for (auto& c : pend) {
        AddRemoteIce(c);
    }
    return true;
}

void XRtcSession::AddRemoteIce(const std::string& ice_candidate_line)
{
    std::string line = StripCandidatePrefix(ice_candidate_line);
    if (line.empty()) {
        return;
    }
    if (!answer_applied_) {
        std::lock_guard<std::mutex> lk(remote_ice_mu_);
        pending_remote_ice_.push_back(std::move(line));
        demo::Logf( "[XRtcSession] remote ice candidate queued until answer is applied\n");
        return;
    }
    if (!pc_) {
        return;
    }
    // 候选文本直接透传喂入（WebRTC 风格字符串接口），无需拆字段。
    if (!pc_->AddIceCandidate(line)) {
        demo::Logf( "[XRtcSession] AddIceCandidate failed\n");
    }
}

} // namespace demo
