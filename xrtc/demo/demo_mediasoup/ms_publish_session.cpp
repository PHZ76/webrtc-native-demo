#include "ms_publish_session.h"

#include <chrono>
#include <cstdio>
#include <thread>
#include <utility>

#include "media/media_capture.h"

namespace ms {
namespace {

const char* StateName(xrtc::PeerConnectionState s) {
    switch (s) {
        case xrtc::PeerConnectionState::kNew:          return "new";
        case xrtc::PeerConnectionState::kConnecting:   return "connecting";
        case xrtc::PeerConnectionState::kConnected:    return "connected";
        case xrtc::PeerConnectionState::kDisconnected: return "disconnected";
        case xrtc::PeerConnectionState::kFailed:       return "failed";
        case xrtc::PeerConnectionState::kClosed:       return "closed";
    }
    return "unknown";
}

}  // namespace

PublishSession::PublishSession(Options options)
    : options_(std::move(options)),
      video_demanded_(!options_.on_demand),
      screen_demanded_(!options_.on_demand),
      audio_demanded_(!options_.on_demand) {}

PublishSession::~PublishSession() {
    StopCapture();
    CloseAllDataChannels();
    if (pc_) {
        pc_->Close();
    }
    v_tx_.reset();
    a_tx_.reset();
    v_track_.reset();
    a_track_.reset();
    screen_tx_.reset();
    screen_track_.reset();
    pc_.reset();
}

bool PublishSession::CreateOffer(std::string* out_offer, std::string* error) {
    auto fail = [&](const std::string& msg) -> bool {
        if (error) {
            *error = msg;
        }
        std::fprintf(stderr, "[publish] %s\n", msg.c_str());
        return false;
    };

    // 视频目标码率：simulcast 为三档目标之和（180+500+1400k）；单流取
    // options_.video_bitrate_kbps（默认 800k）。
    // 叠加 Opus 64k 后为 GCC 总目标（ALR/探测调度）。
    const std::uint32_t kVideoTarget =
        options_.simulcast ? (180 + 500 + 1400) * 1000
                           : options_.video_bitrate_kbps * 1000;

    if (pc_) {
        std::string sdp;
        if (!pc_->CreateOffer(&sdp)) {
            return fail("CreateOffer failed");
        }
        if (!pc_->SetLocalDescription(xrtc::SdpType::kOffer, sdp)) {
            return fail("SetLocalDescription failed");
        }
        if (out_offer) {
            *out_offer = sdp;
        }
        return true;
    }

    pc_ = xrtc::PeerConnection::Create();
    xrtc::RtcConfiguration cfg{};
    cfg.ice_transport_policy = xrtc::IceTransportPolicy::kAll;
    if (!options_.simulcast && options_.send_video) {
        // 单流把 GCC 上限压到 目标视频+音频：GCC 目标只用于 ALR/探测调度，
        // 不设上限时会按链路估计（数 Mbps）抬升编码目标并发送探测 padding，
        // 打爆服务器 4M 带宽，订阅端大面积丢包组不出帧（表现为「无流」）。
        cfg.send_bitrate_max_bps = kVideoTarget + 64 * 1000;
    }
    if (!pc_->Init(cfg)) {
        return fail("PeerConnection::Init failed");
    }

    pc_->SetOnConnectionStateChangeCallback(
        [this](xrtc::PeerConnectionState state) {
            std::fprintf(stderr, "[publish] pc state: %s\n", StateName(state));
            if (conn_state_handler_) {
                conn_state_handler_(state);
            }
        });

    // 远端（mediasoup 转发的订阅者 PLI/FIR）→ 编码器强制 IDR（方案 §9 闭环）。
    pc_->SetOnKeyFrameRequestedCallback(
        [this](xrtc::MediaTrackKind kind, std::uint32_t ssrc) {
            std::fprintf(stderr,
                         "[publish] keyframe requested kind=%d ssrc=%u\n",
                         static_cast<int>(kind), ssrc);
            if (kind == xrtc::MediaTrackKind::kVideo && keyframe_handler_) {
                keyframe_handler_();
            }
        });

    pc_->SetOnTargetBitrateChangeCallback(
        [](std::uint32_t bps) {
            std::fprintf(stderr, "[publish] GCC total target bitrate: %u bps\n", bps);
        });

    if (options_.send_video) {
        v_track_ = pc_->CreateLocalTrack(xrtc::MediaTrackKind::kVideo, "v0");
        if (!v_track_) {
            return fail("CreateLocalTrack(video) failed");
        }
        if (options_.simulcast) {
            // simulcast 三档（180p/360p/720p）：先建 recvonly transceiver 携带
            // send_layers，AddTrack 复用并升级为 sendrecv 时按层创建发送流。
            xrtc::RtpTransceiverInit init;
            init.direction = xrtc::RtpTransceiverDirection::kRecvOnly;
            // 三档码率按服务器 4Mbps 总带宽压紧：三档同时推的上限
            // 250+700+1800=2.75Mbps，留余量给音频/NACK 重传与多路下行。
            init.send_layers = {
                {.rid = "0", .min_bitrate_bps = 80 * 1000,
                 .max_bitrate_bps = 250 * 1000,
                 .target_bitrate_bps = 180 * 1000,
                 .scale_resolution_down_by = 4.0},
                {.rid = "1", .min_bitrate_bps = 200 * 1000,
                 .max_bitrate_bps = 700 * 1000,
                 .target_bitrate_bps = 500 * 1000,
                 .scale_resolution_down_by = 2.0},
                {.rid = "2", .min_bitrate_bps = 800 * 1000,
                 .max_bitrate_bps = 1800 * 1000,
                 .target_bitrate_bps = 1400 * 1000,
                 .scale_resolution_down_by = 1.0},
            };
            auto tx = pc_->AddTransceiver(xrtc::MediaTrackKind::kVideo, init);
            if (!tx) {
                return fail("AddTransceiver(video simulcast) failed");
            }
        }
        // AddTrack 产生 sendonly transceiver（见 peer_connection.cpp）。
        v_tx_ = pc_->AddTrack(v_track_, "s0");
        if (!v_tx_) {
            return fail("AddTrack(video) failed");
        }
        if (!options_.simulcast) {
            // 单流编码上限 = 目标码率。库默认视频 max 为 0（不限），GCC 会
            // 把编码器抬到链路估计值，与 send_bitrate_max_bps 上限配合，
            // 保证单流总发送不超过 目标码率+64k。
            xrtc::RtpBitrateConfig video_cfg;
            video_cfg.max_bitrate_bps = options_.video_bitrate_kbps * 1000;
            v_tx_->SetBitrateConfig(video_cfg);
        }
        v_tx_->SetOnEncoderBitrateCallback(
            [this](std::uint32_t bps) { OnEncoderBitrate(bps); });
        // simulcast：层间分配结果（砍层/恢复/各层码率）下发给采集器。
        v_tx_->SetOnSimulcastLayerCallback(
            [this](const std::vector<xrtc::SimulcastLayerUpdate>& updates) {
                OnSimulcastLayers(updates);
            });
        if (options_.camera_and_screen) {
            if (options_.simulcast) {
                return fail("camera_and_screen with simulcast is unsupported");
            }
            screen_track_ = pc_->CreateLocalTrack(xrtc::MediaTrackKind::kVideo, "v1");
            if (!screen_track_) {
                return fail("CreateLocalTrack(screen video) failed");
            }
            screen_tx_ = pc_->AddTrack(screen_track_, "s1");
            if (!screen_tx_) {
                return fail("AddTrack(screen video) failed");
            }
            xrtc::RtpBitrateConfig screen_cfg;
            screen_cfg.max_bitrate_bps = options_.video_bitrate_kbps * 1000;
            screen_tx_->SetBitrateConfig(screen_cfg);
        }
    }
    if (options_.send_audio) {
        a_track_ = pc_->CreateLocalTrack(xrtc::MediaTrackKind::kAudio, "a0");
        if (!a_track_) {
            return fail("CreateLocalTrack(audio) failed");
        }
        a_tx_ = pc_->AddTrack(a_track_, "s0");
        if (!a_tx_) {
            return fail("AddTrack(audio) failed");
        }
        // 固定 64k Opus CBR：min=max，分配时保底、不参与伸缩。
        xrtc::RtpBitrateConfig audio_cfg;
        audio_cfg.min_bitrate_bps = 64 * 1000;
        audio_cfg.max_bitrate_bps = 64 * 1000;
        a_tx_->SetBitrateConfig(audio_cfg);
    }

    // 告知 GCC 初始编码器目标码率，供 ALR 判定（目标值见 CreateOffer 开头）。
    pc_->SetDesiredSendBitrate(kVideoTarget + 64 * 1000);

    std::string sdp;
    if (!pc_->CreateOffer(&sdp)) {
        return fail("CreateOffer failed");
    }
    if (!pc_->SetLocalDescription(xrtc::SdpType::kOffer, sdp)) {
        return fail("SetLocalDescription failed");
    }
    if (out_offer) {
        *out_offer = sdp;
    }
    return true;
}

std::shared_ptr<xrtc::RtpTransceiver> PublishSession::AddTrack(
    xrtc::MediaTrackKind kind, const std::string& stream_id) {
    if (!pc_ || (kind == xrtc::MediaTrackKind::kVideo && options_.simulcast)) {
        return nullptr;
    }
    auto track = pc_->CreateLocalTrack(kind, kind == xrtc::MediaTrackKind::kVideo ? "v1" : "a1");
    if (!track) return nullptr;
    auto tx = pc_->AddTrack(track, stream_id);
    if (!tx) return nullptr;
    if (kind == xrtc::MediaTrackKind::kVideo) {
        options_.send_video = true;
        v_track_ = track;
        v_tx_ = tx;
        xrtc::RtpBitrateConfig cfg;
        cfg.max_bitrate_bps = options_.video_bitrate_kbps * 1000;
        tx->SetBitrateConfig(cfg);
        tx->SetOnEncoderBitrateCallback(
            [this](std::uint32_t bps) { OnEncoderBitrate(bps); });
    } else {
        options_.send_audio = true;
        a_track_ = track;
        a_tx_ = tx;
        xrtc::RtpBitrateConfig cfg;
        cfg.min_bitrate_bps = 64 * 1000;
        cfg.max_bitrate_bps = 64 * 1000;
        tx->SetBitrateConfig(cfg);
    }
    return tx;
}

bool PublishSession::RemoveTrack(xrtc::MediaTrackKind kind) {
    if (!pc_) return false;
    auto& tx = kind == xrtc::MediaTrackKind::kVideo ? v_tx_ : a_tx_;
    if (!tx) return true;
    const std::string mid = tx->Mid();
    if (!pc_->RemoveTrack(mid)) return false;
    tx.reset();
    if (kind == xrtc::MediaTrackKind::kVideo) {
        if (screen_tx_) {
            pc_->RemoveTrack(screen_tx_->Mid());
            screen_tx_.reset();
            screen_track_.reset();
        }
        if (screen_capture_) {
            screen_capture_->Stop();
            screen_capture_.reset();
        }
        options_.send_video = false;
        v_track_.reset();
    } else {
        options_.send_audio = false;
        a_track_.reset();
    }
    return true;
}

bool PublishSession::ReplaceTrack(
    const std::string& mid,
    std::shared_ptr<xrtc::MediaTrack> track) {
    if (!pc_ || !track) return false;
    if (!pc_->ReplaceTrack(mid, track)) return false;
    if (track->Kind() == xrtc::MediaTrackKind::kVideo) {
        v_track_ = track;
    } else {
        a_track_ = track;
    }
    return true;
}

bool PublishSession::SetAnswer(const std::string& answer_sdp, std::string* error) {
    if (!pc_) {
        if (error) {
            *error = "SetAnswer: no peer connection";
        }
        return false;
    }
    if (!pc_->SetRemoteDescription(xrtc::SdpType::kAnswer, answer_sdp)) {
        if (error) {
            *error = "SetRemoteDescription(answer) failed";
        }
        return false;
    }
    return true;
}

std::string PublishSession::VideoLayerLabelsJson() const {
    if (!options_.send_video) {
        return "";
    }
    if (options_.simulcast) {
        return "[\"180p\",\"360p\",\"720p\"]";
    }
    if (!options_.input_file.empty()) {
        // 文件源：探测素材分辨率上报（否则服务端按 maxBitrate 兜底会误标 180p）。
        std::uint32_t w = 0, h = 0;
        if (demo::MediaCapture::ProbeFileVideoSize(options_.input_file, &w, &h)) {
            return std::string("[\"") + std::to_string(h) + "p\"]";
        }
        return "";
    }
    if (!options_.screen_capture) {
        // 测试源 640x480（media_capture.cpp testsrc 默认值）。
        return "[\"480p\"]";
    }
    return "";
}

std::string PublishSession::TrackMetaJson() const {
    std::string out;
    auto append = [&out](const std::string& mid, const char* type) {
        if (mid.empty()) {
            return;
        }
        out += out.empty() ? "{" : ",";
        out += "\"";
        out += mid;
        out += "\":\"";
        out += type;
        out += "\"";
    };
    if (v_tx_ && !v_tx_->Mid().empty()) {
        const char* v_type = "camera";
        if (options_.screen_capture && !options_.camera_and_screen) {
            v_type = "screen";
        } else if (!options_.input_file.empty()) {
            v_type = "file";
        }
        append(v_tx_->Mid(), v_type);
    }
    if (screen_tx_ && !screen_tx_->Mid().empty()) {
        append(screen_tx_->Mid(), "screen");
    }
    if (a_tx_ && !a_tx_->Mid().empty()) {
        append(a_tx_->Mid(), "mic");
    }
    if (!out.empty()) {
        out += "}";
    }
    return out;
}

bool PublishSession::StartCapture(std::string* error) {
    if (capturing_.exchange(true)) {
        return true;  // 已在采集
    }
    capture_ = std::make_unique<demo::MediaCapture>();
    if (options_.screen_capture) {
        // 桌面屏幕共享（gdigrab 抓屏）：须在 Start 之前设置；优先于文件源。
        capture_->SetScreenCapture(true);
    } else if (!options_.input_file.empty()) {
        // 本地文件推流（--file）：须在 Start 之前设置。
        capture_->SetInputFile(options_.input_file);
    }
    if (options_.simulcast && options_.send_video) {
        // simulcast 三档固定码率（180p/360p/720p），下标 = spatial layer，
        // 与 InitPeerConnection 中 send_layers 的 rid 一一对应。
        capture_->SetVideoLayers({
            {.width = 320, .height = 180, .bitrate_bps = 180 * 1000,
             .min_bitrate_bps = 80 * 1000},
            {.width = 640, .height = 360, .bitrate_bps = 500 * 1000,
             .min_bitrate_bps = 200 * 1000},
            {.width = 1280, .height = 720, .bitrate_bps = 1400 * 1000,
             .min_bitrate_bps = 800 * 1000},
        });
    } else if (options_.send_video) {
        // 单流编码实验参数（须在 Start 之前设置）。
        capture_->SetInitialVideoBitrateBps(options_.video_bitrate_kbps * 1000);
        capture_->SetGopSeconds(options_.gop_seconds);
        capture_->SetVbvBufferMs(options_.vbv_buffer_ms);
        capture_->SetIntraRefresh(options_.intra_refresh);
        capture_->SetRateTolX100(options_.ratetol_x100);
        capture_->SetCrf(options_.crf);
        capture_->SetIpratioX10(options_.ipratio_x10);
    }
    // 捕获 this 安全：析构先 StopCapture 停线程并 join，再释放成员。
    demo::MediaCapture::EncodedVideoFn on_video =
        [this](std::uint32_t layer,
               std::shared_ptr<std::vector<std::uint8_t>> annex_b,
               bool keyframe, std::uint64_t pts_ms) {
            OnVideoFrame(layer, std::move(annex_b), keyframe, pts_ms);
        };
    demo::MediaCapture::EncodedAudioFn on_audio =
        [this](std::shared_ptr<std::vector<std::uint8_t>> opus,
               std::uint64_t pts_ms, std::uint64_t duration_ms) {
            OnAudioFrame(std::move(opus), pts_ms, duration_ms);
        };
    if (options_.camera_and_screen) {
        if (options_.simulcast) {
            if (error) *error = "camera_and_screen with simulcast is unsupported";
            return false;
        }
        screen_capture_ = std::make_unique<demo::MediaCapture>();
        screen_capture_->SetAudioEnabled(false);
        screen_capture_->SetScreenCapture(true);
        screen_capture_->SetInitialVideoBitrateBps(options_.video_bitrate_kbps * 1000);
        screen_capture_->SetGopSeconds(options_.gop_seconds);
        screen_capture_->SetVbvBufferMs(options_.vbv_buffer_ms);
        screen_capture_->SetIntraRefresh(options_.intra_refresh);
        screen_capture_->SetRateTolX100(options_.ratetol_x100);
        screen_capture_->SetCrf(options_.crf);
        screen_capture_->SetIpratioX10(options_.ipratio_x10);
        demo::MediaCapture::EncodedVideoFn on_screen_video =
            [this](std::uint32_t layer,
                   std::shared_ptr<std::vector<std::uint8_t>> annex_b,
                   bool keyframe, std::uint64_t pts_ms) {
                OnScreenVideoFrame(layer, std::move(annex_b), keyframe, pts_ms);
            };
        screen_capture_->Start(on_screen_video, nullptr);
    }
    capture_->Start(on_video, on_audio);
    if (error) {
        *error = "";
    }
    return true;
}

void PublishSession::StopCapture() {
    if (!capturing_.exchange(false)) {
        return;
    }
    if (screen_capture_) {
        screen_capture_->Stop();
        screen_capture_.reset();
    }
    if (capture_) {
        capture_->Stop();
        capture_.reset();
    }
}

void PublishSession::ApplyDemandSlot(DemandSlot slot, bool active) {
    bool prev = false;
    switch (slot) {
        case DemandSlot::kVideo:
            prev = video_demanded_.exchange(active, std::memory_order_acq_rel);
            if (!prev && active && capture_) {
                capture_->RequestKeyFrame();
            }
            break;
        case DemandSlot::kScreen:
            prev = screen_demanded_.exchange(active, std::memory_order_acq_rel);
            if (!prev && active && screen_capture_) {
                screen_capture_->RequestKeyFrame();
            }
            break;
        case DemandSlot::kAudio:
            prev = audio_demanded_.exchange(active, std::memory_order_acq_rel);
            break;
    }
    if (prev != active) {
        const char* name = slot == DemandSlot::kVideo    ? "video"
                           : slot == DemandSlot::kScreen ? "screen"
                                                         : "audio";
        std::fprintf(stderr, "[publish] demand slot=%s active=%s\n",
                     name, active ? "true" : "false");
    }
}

void PublishSession::BindProducers(const std::vector<ProducerBinding>& bindings) {
    std::vector<std::pair<DemandSlot, bool>> to_apply;
    {
        std::lock_guard<std::mutex> lk(demand_mu_);
        producer_slots_.clear();
        const std::string v_mid = v_tx_ ? v_tx_->Mid() : "";
        const std::string s_mid = screen_tx_ ? screen_tx_->Mid() : "";
        const std::string a_mid = a_tx_ ? a_tx_->Mid() : "";
        for (const auto& b : bindings) {
            DemandSlot slot = DemandSlot::kVideo;
            if (!s_mid.empty() && b.mid == s_mid) {
                slot = DemandSlot::kScreen;
            } else if (!a_mid.empty() && b.mid == a_mid) {
                slot = DemandSlot::kAudio;
            } else if (!v_mid.empty() && b.mid == v_mid) {
                slot = DemandSlot::kVideo;
            } else if (b.kind == "audio") {
                slot = DemandSlot::kAudio;
            } else {
                slot = DemandSlot::kVideo;
            }
            producer_slots_[b.id] = slot;
            auto it = pending_demand_.find(b.id);
            if (it != pending_demand_.end()) {
                to_apply.emplace_back(slot, it->second);
                pending_demand_.erase(it);
            }
        }
    }
    for (const auto& kv : to_apply) {
        ApplyDemandSlot(kv.first, kv.second);
    }
}

void PublishSession::OnProducerDemand(const std::string& producer_id, bool active) {
    if (!options_.on_demand) {
        return;
    }
    DemandSlot slot = DemandSlot::kVideo;
    bool found = false;
    {
        std::lock_guard<std::mutex> lk(demand_mu_);
        auto it = producer_slots_.find(producer_id);
        if (it != producer_slots_.end()) {
            slot = it->second;
            found = true;
        } else {
            pending_demand_[producer_id] = active;
        }
    }
    if (found) {
        ApplyDemandSlot(slot, active);
    }
}

void PublishSession::RequestKeyFrame() {
    if (capture_) {
        capture_->RequestKeyFrame();
    }
    if (screen_capture_) {
        screen_capture_->RequestKeyFrame();
    }
}

std::shared_ptr<xrtc::DataChannel> PublishSession::CreateDataChannel(
    const std::string& data_producer_id,
    const std::string& label,
    std::uint16_t stream_id,
    bool ordered) {
    if (!pc_) {
        return nullptr;
    }
    xrtc::DataChannelInit init;
    init.negotiated = true;
    init.id = stream_id;
    init.ordered = ordered;
    auto dc = pc_->CreateDataChannel(label, init);
    if (!dc) {
        std::fprintf(stderr, "[publish-dc] CreateDataChannel failed label=%s sid=%u\n",
                     label.c_str(), static_cast<unsigned>(stream_id));
        return nullptr;
    }
    dc->SetOnOpen([label, stream_id]() {
        std::fprintf(stderr, "[publish-dc] open label=%s sid=%u\n",
                     label.c_str(), static_cast<unsigned>(stream_id));
        std::printf("[pub-dc] open label=%s sid=%u\n",
                    label.c_str(), static_cast<unsigned>(stream_id));
        std::fflush(stdout);
    });
    dc->SetOnClose([label, stream_id]() {
        std::fprintf(stderr, "[publish-dc] closed label=%s sid=%u\n",
                     label.c_str(), static_cast<unsigned>(stream_id));
    });
    {
        std::lock_guard<std::mutex> lk(dc_mu_);
        data_channels_.push_back(
            PublishedDataChannel{data_producer_id, label, stream_id, dc});
    }
    return dc;
}

bool PublishSession::SendDataText(const std::string& label,
                                  const std::string& text) {
    std::shared_ptr<xrtc::DataChannel> dc;
    {
        std::lock_guard<std::mutex> lk(dc_mu_);
        for (const auto& entry : data_channels_) {
            if (entry.label == label && entry.channel) {
                dc = entry.channel;
                break;
            }
        }
    }
    if (!dc) {
        return false;
    }
    return dc->SendText(text);
}

std::string PublishSession::CloseDataChannelByLabel(const std::string& label) {
    std::string id;
    std::shared_ptr<xrtc::DataChannel> dc;
    {
        std::lock_guard<std::mutex> lk(dc_mu_);
        for (auto it = data_channels_.begin(); it != data_channels_.end(); ++it) {
            if (it->label == label) {
                id = it->data_producer_id;
                dc = std::move(it->channel);
                data_channels_.erase(it);
                break;
            }
        }
    }
    if (dc) {
        dc->Close();
    }
    return id;
}

void PublishSession::CloseAllDataChannels() {
    std::vector<PublishedDataChannel> local;
    {
        std::lock_guard<std::mutex> lk(dc_mu_);
        local.swap(data_channels_);
        has_data_channel_sdp_ = false;
    }
    for (auto& entry : local) {
        if (entry.channel) {
            entry.channel->Close();
        }
    }
}

std::vector<PublishSession::PublishedDataChannel> PublishSession::DataChannels() const {
    std::lock_guard<std::mutex> lk(dc_mu_);
    return data_channels_;
}

std::uint64_t PublishSession::TotalDataMessagesSent() const {
    std::lock_guard<std::mutex> lk(dc_mu_);
    std::uint64_t total = 0;
    for (const auto& entry : data_channels_) {
        if (entry.channel) {
            total += entry.channel->MessagesSent();
        }
    }
    return total;
}

void PublishSession::OnVideoFrame(
    std::uint32_t layer,
    std::shared_ptr<std::vector<std::uint8_t>> annex_b,
    bool keyframe, std::uint64_t /*pts_ms*/) {
    if (!annex_b || annex_b->empty() || !v_track_) {
        return;
    }
    if (!video_demanded_.load(std::memory_order_acquire)) {
        return;
    }
    // 编码帧大小统计（仅采集线程触达，无需加锁）：关键帧逐个打印大小，
    // 每 5s 汇总 平均帧/最大帧/折算码率，便于与 web 端掉帧时刻对齐，
    // 验证「超大关键帧突发 → 下行丢包」假设。
    if (layer == 0) {
        static std::uint64_t win_frames = 0, win_bytes = 0, win_max = 0;
        static std::uint64_t win_kf_count = 0, win_kf_max = 0;
        static auto win_start = std::chrono::steady_clock::now();
        const std::uint64_t sz = annex_b->size();
        ++win_frames;
        win_bytes += sz;
        if (sz > win_max) {
            win_max = sz;
        }
        if (keyframe) {
            ++win_kf_count;
            if (sz > win_kf_max) {
                win_kf_max = sz;
            }
            std::fprintf(stderr, "[publish] KEYFRAME size=%zu bytes\n",
                         annex_b->size());
        }
        const auto now = std::chrono::steady_clock::now();
        const auto win_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                now - win_start)
                                .count();
        if (win_ms >= 5000) {
            std::fprintf(stderr,
                         "[publish] enc stats: frames=%llu avg=%lluB max=%lluB "
                         "bitrate=%llukbps keyframes=%llu max_kf=%lluB\n",
                         static_cast<unsigned long long>(win_frames),
                         static_cast<unsigned long long>(
                             win_frames ? win_bytes / win_frames : 0),
                         static_cast<unsigned long long>(win_max),
                         static_cast<unsigned long long>(
                             win_bytes * 8 / static_cast<std::uint64_t>(win_ms)),
                         static_cast<unsigned long long>(win_kf_count),
                         static_cast<unsigned long long>(win_kf_max));
            win_frames = 0;
            win_bytes = 0;
            win_max = 0;
            win_kf_count = 0;
            win_kf_max = 0;
            win_start = now;
        }
    }
    xrtc::Frame f{};
    f.kind = xrtc::MediaTrackKind::kVideo;
    f.data = annex_b->data();
    f.size = static_cast<std::uint32_t>(annex_b->size());
    f.is_keyframe = keyframe;
    v_track_->WriteFrameToLayer(f, layer);
}

void PublishSession::OnScreenVideoFrame(
    std::uint32_t layer,
    std::shared_ptr<std::vector<std::uint8_t>> annex_b,
    bool keyframe, std::uint64_t /*pts_ms*/) {
    if (!annex_b || annex_b->empty() || !screen_track_) {
        return;
    }
    if (!screen_demanded_.load(std::memory_order_acquire)) {
        return;
    }
    xrtc::Frame f{};
    f.kind = xrtc::MediaTrackKind::kVideo;
    f.data = annex_b->data();
    f.size = static_cast<std::uint32_t>(annex_b->size());
    f.is_keyframe = keyframe;
    screen_track_->WriteFrameToLayer(f, layer);
}

void PublishSession::OnAudioFrame(
    std::shared_ptr<std::vector<std::uint8_t>> opus,
    std::uint64_t /*pts_ms*/, std::uint64_t duration_ms) {
    if (!opus || opus->empty() || !a_track_) {
        return;
    }
    if (!audio_demanded_.load(std::memory_order_acquire)) {
        return;
    }
    xrtc::Frame f{};
    f.kind = xrtc::MediaTrackKind::kAudio;
    f.duration = duration_ms;
    f.data = opus->data();
    f.size = static_cast<std::uint32_t>(opus->size());
    a_track_->WriteFrame(f);
}

void PublishSession::OnSimulcastLayers(
    const std::vector<xrtc::SimulcastLayerUpdate>& updates) {
    if (!capture_ || updates.empty()) {
        return;
    }
    std::vector<demo::MediaCapture::LayerStatus> status;
    status.reserve(updates.size());
    for (std::size_t i = 0; i < updates.size(); ++i) {
        const auto& u = updates[i];
        status.push_back(
            demo::MediaCapture::LayerStatus{u.active, u.bitrate_bps});
        std::fprintf(stderr,
                     "[publish] layer %zu: %s bitrate=%u\n", i,
                     u.active ? "on" : "OFF", u.bitrate_bps);
    }
    capture_->SetLayerStatus(std::move(status));
}

void PublishSession::OnEncoderBitrate(std::uint32_t bitrate_bps) {
    if (!capture_) {
        return;
    }
    // simulcast：各层码率经 SetOnSimulcastLayerCallback → OnSimulcastLayers
    // 下发（层间分配见 simulcast-design.md §3.3），这里不再处理。
    if (options_.simulcast) {
        return;
    }
    // --no-gcc：忽略 GCC 下发的编码目标，保持固定码率（排除码率浮动干扰）。
    if (!options_.gcc_adapt) {
        return;
    }
    // 5% 滞回，避免 GCC 小幅波动导致编码器频繁重建（与 demo 同策略）。
    const std::uint32_t current = capture_->VideoBitrateBps();
    const std::uint32_t diff =
        bitrate_bps > current ? bitrate_bps - current : current - bitrate_bps;
    if (current != 0 && diff * 20 < current) {
        return;
    }
    // 额外的最小调整间隔（5s）：静态测试源下 GCC 估计在探测期持续大幅波动，
    // 仅靠滞回仍会高频触发 reopen；加时间窗把重建频率压到可接受范围。
    // 真实动态摄像头源下码率变化平缓，5% 滞回即足以拦截，此窗基本不触发。
    const auto now = std::chrono::steady_clock::now();
    if (last_bitrate_change_.time_since_epoch().count() != 0 &&
        now - last_bitrate_change_ < std::chrono::seconds(5)) {
        return;
    }
    last_bitrate_change_ = now;
    capture_->SetVideoBitrateBps(bitrate_bps);
    if (screen_capture_) {
        screen_capture_->SetVideoBitrateBps(bitrate_bps);
    }
}

}  // namespace ms
