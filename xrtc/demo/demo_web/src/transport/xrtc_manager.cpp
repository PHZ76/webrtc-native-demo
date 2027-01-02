#include "demo_log.h"
#include "transport/xrtc_manager.h"

#include "media/media_capture.h"
#include "media/media_grid.h"
#include "transport/xrtc_session.h"

#include "rtc/xrtc_api.h"

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>

namespace demo {

struct XRtcManager::Impl {
    struct BroadcastSlot {
        xrtc::PeerConnection* pc;
        xrtc::MediaTrack* v_track;
        xrtc::MediaTrack* a_track;
    };

    MediaCapture& media;
    // 所有 viewer 的上行流共用同一个网格播放器（无 SDL2 时 Start 失败，仅关闭播放）。
    std::shared_ptr<MediaGrid> grid;
    std::mutex bc_mu;
    std::vector<BroadcastSlot> broadcast;
    std::mutex viewers_mu;
    std::unordered_map<std::string, std::unique_ptr<XRtcSession>> viewers;
    std::atomic<std::uint64_t> viewer_seq{1};

    // RTC 状态驱动的延迟移除：连接状态回调跑在 xrtc 内部线程，不能在回调里
    // 直接析构会话本身，统一投递到专用线程执行 RemoveViewer。
    std::function<void(const std::string&)> remover;
    std::mutex rm_mu;
    std::condition_variable rm_cv;
    std::deque<std::string> pending_remove;
    std::thread rm_thread;
    std::atomic<bool> rm_running{true};

    explicit Impl(MediaCapture& m) : media(m)
    {
        grid = std::make_shared<MediaGrid>();
        grid->Start();
        rm_thread = std::thread([this] {
            std::unique_lock<std::mutex> lk(rm_mu);
            while (true) {
                rm_cv.wait(lk, [this] { return !rm_running.load() || !pending_remove.empty(); });
                if (!rm_running.load()) {
                    return;
                }
                const std::string vid = std::move(pending_remove.front());
                pending_remove.pop_front();
                lk.unlock();
                if (remover) {
                    remover(vid);
                }
                lk.lock();
            }
        });
    }

    ~Impl()
    {
        rm_running = false;
        rm_cv.notify_all();
        if (rm_thread.joinable()) {
            rm_thread.join();
        }
    }

    void QueueRemove(const std::string& vid)
    {
        {
            std::lock_guard<std::mutex> lk(rm_mu);
            pending_remove.push_back(vid);
        }
        rm_cv.notify_one();
    }

    void RegisterBroadcast(XRtcSession* peer)
    {
        if (peer == nullptr) {
            return;
        }
        std::lock_guard<std::mutex> lk(bc_mu);
        broadcast.push_back(BroadcastSlot{peer->NativePeer(), peer->VideoTrack(), peer->AudioTrack()});
    }

    void UnregisterBroadcast(xrtc::PeerConnection* pc)
    {
        std::lock_guard<std::mutex> lk(bc_mu);
        std::vector<BroadcastSlot> next;
        next.reserve(broadcast.size());
        for (auto& b : broadcast) {
            if (b.pc != pc) {
                next.push_back(b);
            }
        }
        broadcast.swap(next);
    }

    std::vector<BroadcastSlot> BroadcastSnapshot()
    {
        std::lock_guard<std::mutex> lk(bc_mu);
        return broadcast;
    }
};

XRtcManager::XRtcManager(MediaCapture& media) : impl_(new Impl(media))
{
    impl_->remover = [this](const std::string& vid) { RemoveViewer(vid); };
}

XRtcManager::~XRtcManager() = default;

std::string XRtcManager::AddViewer(IceJsonFn ice_handler, std::string* out_offer_sdp, std::string* error_message)
{
    XRtcSession::Options opt;
    opt.send_video = impl_->media.HasVideo();
    opt.send_audio = impl_->media.HasAudio();
    if (!opt.send_video && !opt.send_audio) {
        if (error_message) {
            *error_message = "no media available";
        }
        demo::Logf( "[XRtcManager] no media; reject viewer\n");
        return "";
    }

    auto peer = std::make_unique<XRtcSession>(opt);
    // GCC 码率联动：会话的码率回调（含 5% 滞回）最终调到采集侧重建编码器。
    peer->SetVideoBitrateApplier(
        [media = &impl_->media](std::uint32_t bps) { media->SetVideoBitrateBps(bps); });
    peer->SetVideoBitrateQuery(
        [media = &impl_->media]() { return media->VideoBitrateBps(); });
    const std::string vid =
        std::to_string(static_cast<unsigned long long>(impl_->viewer_seq.fetch_add(1)));
    if (ice_handler) {
        peer->SetLocalIceHandler([vid, fn = std::move(ice_handler)](const char* cand_json) {
            fn(vid, cand_json);
        });
    }
    // RTC 侧掉线清理：浏览器刷新/关页时 WS 断开不一定能被及时检测，
    // 以 PeerConnection 状态为准。注意 kDisconnected 现在是可自愈的瞬态
    // （15s 无入站包降级，心跳恢复即回 Connected），不能据此移除；仅当
    // 终态 kFailed（继续静默 15s 仍未恢复）或本地 kClosed 时才移除观众。
    peer->SetOnConnectionStateChange([this, vid](xrtc::PeerConnectionState s) {
        if (s == xrtc::PeerConnectionState::kFailed ||
            s == xrtc::PeerConnectionState::kClosed) {
            impl_->QueueRemove(vid);
        }
    });

    std::string sdp;
    std::string err;
    if (!peer->CreateOffer(&sdp, &err)) {
        if (error_message) {
            *error_message = err;
        }
        return "";
    }

    // 远端 PLI/FIR（浏览器或 SFU 转发）：驱动采集侧下一帧强制 IDR。
    // 不接线时晚入房的观看端会长期花屏/黑屏。
    // 注意：pc_ 在 CreateOffer 内才创建，NativePeer() 之前为空，必须在此之后接线。
    peer->NativePeer()->SetOnKeyFrameRequestedCallback(
        [media = &impl_->media](xrtc::MediaTrackKind kind, std::uint32_t /*media_ssrc*/) {
            if (kind == xrtc::MediaTrackKind::kVideo) {
                media->RequestKeyFrame();
            }
        });

    impl_->RegisterBroadcast(peer.get());

    // 上行解码渲染：统一汇入网格播放器。Push*Frame 只做拷贝入队，
    // 可安全挂在 xrtc 回调线程上；按值捕获 grid 保活，vid 标识格子。
    if (impl_->grid) {
        impl_->grid->AddSource(vid, "viewer " + vid);
        auto grid = impl_->grid;
        peer->SetOnInboundFrame([grid, vid](const xrtc::Frame& f) {
            if (f.kind == xrtc::MediaTrackKind::kVideo) {
                grid->PushVideoFrame(vid, f.data, f.size, f.timestamp);
            } else if (f.kind == xrtc::MediaTrackKind::kAudio) {
                grid->PushAudioFrame(vid, f.data, f.size, f.timestamp);
            }
        });
    }

    {
        std::lock_guard<std::mutex> lk(impl_->viewers_mu);
        impl_->viewers[vid] = std::move(peer);
    }
    demo::Logf( "[XRtcManager] viewer %s added\n", vid.c_str());
    if (out_offer_sdp) {
        *out_offer_sdp = std::move(sdp);
    }
    return vid;
}

bool XRtcManager::SetAnswer(const std::string& viewer_id, const std::string& sdp, std::string* error_message)
{
    std::lock_guard<std::mutex> lk(impl_->viewers_mu);
    auto it = impl_->viewers.find(viewer_id);
    if (it == impl_->viewers.end() || !it->second) {
        if (error_message) {
            *error_message = "unknown viewer";
        }
        return false;
    }
    return it->second->ApplyRemoteAnswer(sdp, error_message);
}

void XRtcManager::AddIceCandidate(const std::string& viewer_id, const std::string& ice_candidate_line)
{
    std::lock_guard<std::mutex> lk(impl_->viewers_mu);
    auto it = impl_->viewers.find(viewer_id);
    if (it == impl_->viewers.end() || !it->second) {
        return;
    }
    it->second->AddRemoteIce(ice_candidate_line);
}

void XRtcManager::RemoveViewer(const std::string& viewer_id)
{
    std::unique_ptr<XRtcSession> peer;
    {
        std::lock_guard<std::mutex> lk(impl_->viewers_mu);
        auto it = impl_->viewers.find(viewer_id);
        if (it == impl_->viewers.end()) {
            return;
        }
        peer = std::move(it->second);
        impl_->viewers.erase(it);
    }
    if (peer) {
        impl_->UnregisterBroadcast(peer->NativePeer());
    }
    if (impl_->grid) {
        impl_->grid->RemoveSource(viewer_id);
    }
    // peer 在锁外析构。
    peer.reset();
    demo::Logf( "[XRtcManager] viewer %s removed\n", viewer_id.c_str());
}

void XRtcManager::PushVideoFrame(std::shared_ptr<std::vector<std::uint8_t>> annexB, bool keyframe,
                               std::uint64_t /*pts_ms*/)
{
    if (!annexB || annexB->empty()) {
        return;
    }
    const auto snapshot = impl_->BroadcastSnapshot();
    xrtc::Frame f{};
    f.data = annexB->data();
    f.size = static_cast<std::uint32_t>(annexB->size());
    f.is_keyframe = keyframe;
    for (auto& s : snapshot) {
        if (s.v_track) {
            s.v_track->WriteFrame(f);
        }
    }
}

void XRtcManager::PushAudioFrame(std::shared_ptr<std::vector<std::uint8_t>> opus, std::uint64_t /*pts_ms*/,
                               std::uint64_t duration_ms)
{
    if (!opus || opus->empty()) {
        return;
    }
    const auto snapshot = impl_->BroadcastSnapshot();
    xrtc::Frame f{};
    f.duration = duration_ms;
    f.data = opus->data();
    f.size = static_cast<std::uint32_t>(opus->size());
    for (auto& s : snapshot) {
        if (s.a_track) {
            s.a_track->WriteFrame(f);
        }
    }
}

} // namespace demo
