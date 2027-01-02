#include "ui/conference_controller.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <utility>

#include "rtc/xrtc_api.h"

#include "cjson_util.h"

namespace ui {
namespace {

bool JsonGetString(const std::string& json, const char* key, std::string* out) {
    auto d = xrtc_json::Parse(json);
    return d && xrtc_json::GetString(d.get(), key, out);
}

const char* ConnStateName(xrtc::PeerConnectionState s) {
    switch (s) {
        case xrtc::PeerConnectionState::kNew:          return "new";
        case xrtc::PeerConnectionState::kConnecting:  return "connecting";
        case xrtc::PeerConnectionState::kConnected:   return "connected";
        case xrtc::PeerConnectionState::kDisconnected:return "disconnected";
        case xrtc::PeerConnectionState::kFailed:      return "failed";
        case xrtc::PeerConnectionState::kClosed:      return "closed";
        default:                                       return "?";
    }
}

}  // namespace

ConferenceController::ConferenceController() = default;

ConferenceController::~ConferenceController() {
    Shutdown();
}

void ConferenceController::Start() {
    if (worker_.joinable()) {
        return;
    }
    // 媒体宿主只建一次、常驻：UI 线程在整个 Run() 期间经 Grid() 安全读取，
    // 不随 join/leave 重建，避免跨线程 unique_ptr 重赋值造成的 UAF。
    if (!grid_) {
        grid_ = std::make_unique<demo::MediaGrid>();
    }
    stop_ = false;
    worker_ = std::thread([this] { WorkerLoop(); });
}

void ConferenceController::Shutdown() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!worker_.joinable()) {
            return;
        }
        // 标记关闭：DoLeave 据此跳过媒体握手等待（UI 帧循环已退出，无人 ACK），
        // 避免关窗时白等 3 秒。
        closing_ = true;
        stop_ = true;
        queue_.clear();
        queue_.push_back(Command{CmdType::kQuit, {}, {}, {}, false});
    }
    cv_.notify_one();
    worker_.join();
}

void ConferenceController::PostJoin(JoinConfig cfg) {
    Command c;
    c.type = CmdType::kJoin;
    c.join = std::move(cfg);
    {
        std::lock_guard<std::mutex> lk(mu_);
        queue_.push_back(std::move(c));
    }
    cv_.notify_one();
}

void ConferenceController::PostLeave() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        queue_.push_back(Command{CmdType::kLeave, {}, {}, {}, false});
    }
    cv_.notify_one();
}

void ConferenceController::PostWatch(const std::string& name) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        queue_.push_back(Command{CmdType::kWatch, {}, name, {}, false});
    }
    cv_.notify_one();
}

void ConferenceController::PostUnwatch(const std::string& name) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        queue_.push_back(Command{CmdType::kUnwatch, {}, name, {}, false});
    }
    cv_.notify_one();
}

void ConferenceController::PostSetMemberStreamType(const std::string& name,
                                                   const std::string& type) {
    if (name.empty() ||
        (type != "auto" && type != "0" && type != "1" && type != "2")) {
        return;
    }
    Command c;
    c.type = CmdType::kSetMemberStream;
    c.text = name;
    c.text2 = type;
    {
        std::lock_guard<std::mutex> lk(mu_);
        queue_.push_back(std::move(c));
    }
    cv_.notify_one();
}

void ConferenceController::PostSetMuted(bool muted) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        queue_.push_back(Command{CmdType::kSetMuted, {}, {}, {}, muted});
    }
    cv_.notify_one();
}

UiSnapshot ConferenceController::Snapshot() const {
    UiSnapshot snap;
    // 会话指针可能被 worker 的 DoLeave reset：整段读取（含 GetSnapshot/GetStats
    // 解引用）必须持有 state_mu_，与 DoLeave 的"锁内摘指针"互斥，避免 UAF。
    std::lock_guard<std::mutex> lk(state_mu_);
    snap = state_;  // 拷贝 POD/string/vector
    if (submgr_) {
        snap.sub = submgr_->GetSnapshot();
    }
    if (publisher_) {
        snap.publish.active = true;
        snap.publish.conn_state =
            static_cast<int>(publisher_->ConnectionState());
        snap.publish.capturing = publisher_->IsCapturing();
        std::uint64_t pkts = 0, bytes = 0;
        if (auto* peer = publisher_->NativePeer()) {
            for (const auto& s : peer->GetStats()) {
                pkts += s.packets_sent;
                bytes += s.bytes_sent;
            }
        }
        snap.publish.packets = pkts;
        snap.publish.bytes = bytes;
    }
    return snap;
}

void ConferenceController::SetError(const std::string& msg) {
    std::printf("[ui-controller] error: %s\n", msg.c_str());
    std::lock_guard<std::mutex> lk(state_mu_);
    state_.last_error = msg;
    state_.phase = in_room_ ? "joined" : "idle";
}

bool ConferenceController::MediaDetachRequested() const {
    std::lock_guard<std::mutex> lk(detach_mu_);
    return detach_requested_;
}

void ConferenceController::AcknowledgeMediaDetached() {
    {
        std::lock_guard<std::mutex> lk(detach_mu_);
        detach_acknowledged_ = true;
    }
    detach_cv_.notify_all();
}

void ConferenceController::SetToast(const std::string& text, bool ok) {
    std::lock_guard<std::mutex> lk(state_mu_);
    state_.toast_seq += 1;
    state_.toast_text = text;
    state_.toast_ok = ok;
}

void ConferenceController::RefreshPublishLocked() {
    // 状态在 UiSnapshot() 里实时取，这里只更新阶段文案。
    std::lock_guard<std::mutex> lk(state_mu_);
    if (publisher_) {
        state_.phase = std::string("joined (pub ") +
                       ConnStateName(publisher_->ConnectionState()) + ")";
    } else {
        state_.phase = "joined (recv only)";
    }
}

void ConferenceController::PostRecoverPublish() {
    if (publish_recovering_.exchange(true)) return;
    {
        std::lock_guard<std::mutex> lk(mu_);
        queue_.push_back(Command{CmdType::kRecoverPublish, {}, {}, {}, false});
    }
    cv_.notify_one();
}

bool ConferenceController::StartPublishing() {
    if (!cfg_.publish) return true;
    ms::PublishSession::Options popt;
    popt.send_video = cfg_.send_video;
    popt.send_audio = cfg_.send_audio;
    popt.input_file = cfg_.input_file;
    popt.screen_capture = cfg_.screen_capture;
    popt.camera_and_screen = cfg_.camera_and_screen;
    popt.simulcast = cfg_.simulcast;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        publisher_ = std::make_unique<ms::PublishSession>(popt);
    }
    auto* session = publisher_.get();
    sig_->SetPublishNotificationHandler([session](const ms::Notification& n) {
        if (n.event != "producerDemand") {
            return;
        }
        auto d = xrtc_json::Parse(n.raw_data);
        std::string producer_id;
        bool active = false;
        if (!d || !xrtc_json::GetString(d.get(), "producerId", &producer_id) ||
            !xrtc_json::GetBool(d.get(), "active", &active)) {
            return;
        }
        session->OnProducerDemand(producer_id, active);
    });
    publisher_->SetConnectionStateHandler(
        [this](xrtc::PeerConnectionState state) {
            if (state == xrtc::PeerConnectionState::kFailed) PostRecoverPublish();
        });
    std::string err, offer;
    if (!publisher_->CreateOffer(&offer, &err)) {
        SetError("create offer failed: " + err);
        return false;
    }
    auto req = xrtc_json::CreateObject();
    cJSON_AddStringToObject(req.get(), "sdpOffer", offer.c_str());
    const std::string labels = publisher_->VideoLayerLabelsJson();
    if (!labels.empty()) {
        cJSON_AddRawToObject(req.get(), "videoLayers", labels.c_str());
    }
    std::string pub_resp;
    if (!sig_->Request("publish", xrtc_json::Print(req.get()), &pub_resp, &err, 30000)) {
        SetError("publish failed: " + err);
        return false;
    }
    std::string answer;
    if (!JsonGetString(pub_resp, "sdpAnswer", &answer)) {
        SetError("publish response missing sdpAnswer");
        return false;
    }
    if (!publisher_->SetAnswer(answer, &err)) {
        SetError("set answer failed: " + err);
        return false;
    }
    std::vector<ms::PublishSession::ProducerBinding> bindings;
    auto d = xrtc_json::Parse(pub_resp);
    const cJSON* producers = xrtc_json::GetArray(d.get(), "producers");
    if (producers != nullptr) {
        const cJSON* p = nullptr;
        cJSON_ArrayForEach(p, producers) {
            std::string id, kind;
            if (xrtc_json::GetString(p, "id", &id) &&
                xrtc_json::GetString(p, "kind", &kind)) {
                const std::string mid = xrtc_json::GetStringOr(p, "mid");
                producers_.emplace_back(id, kind);
                bindings.push_back({id, mid, kind});
            }
        }
    }
    session->BindProducers(bindings);
    publisher_->SetKeyFrameHandler(
        [session] { session->RequestKeyFrame(); });
    if (!publisher_->StartCapture(&err)) {
        SetError("start capture failed: " + err);
        return false;
    }
    return true;
}

void ConferenceController::DoRecoverPublish() {
    std::string resp, err;
    if (!sig_->Request("resetPublish", "{}", &resp, &err, 10000)) {
        SetToast("publish reset failed: " + err, false);
        publish_recovering_.store(false);
        return;
    }
    if (sig_) {
        sig_->ClearPublishNotificationHandler();
    }
    if (publisher_) {
        publisher_->StopCapture();
        publisher_.reset();
    }
    producers_.clear();
    if (!StartPublishing()) {
        SetToast("publish recovery failed", false);
    } else {
        SetToast("publish recovered", true);
    }
    publish_recovering_.store(false);
    RefreshPublishLocked();
}

void ConferenceController::DoJoin(const JoinConfig& cfg) {
    if (in_room_) {
        SetError("already in a room; leave first");
        return;
    }
    cfg_ = cfg;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        state_ = UiSnapshot{};
        state_.phase = "connecting";
        state_.room = cfg.room;
        state_.name = cfg.name;
        state_.muted = true;
    }

    // 媒体宿主 grid_ 由 Start() 常驻创建，这里不重建（避免 UI 线程悬垂指针）。
    sig_ = std::make_unique<ms::SignalingClient>(cfg.server);
    std::string err;
    if (!sig_->Connect(&err)) {
        SetError("connect failed: " + err);
        sig_.reset();
        return;
    }

    // join 携带鉴权 token（服务端启用鉴权时必填；未启用时服务端忽略）。
    // token 为 base64url 字符集 + '.'，直接拼 JSON 安全。
    std::string join_data =
        "{\"roomId\":\"" + cfg.room +
        "\",\"displayName\":\"" + cfg.name + "\"";
    if (!cfg.token.empty()) {
        join_data += ",\"token\":\"" + cfg.token + "\"";
    }
    join_data += "}";
    std::string join_resp;
    if (!sig_->Request("join", join_data, &join_resp, &err)) {
        SetError("join failed: " + err);
        sig_->Close();
        sig_.reset();
        return;
    }
    JsonGetString(join_resp, "peerId", &self_peer_id_);
    in_room_ = true;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        state_.sig_open = true;
        state_.self_peer_id = self_peer_id_;
        state_.phase = "joined";
        state_.last_error.clear();
    }

    if (cfg.publish && !StartPublishing()) {
        DoLeave();
        return;
    }

    // 订阅。
    if (cfg.subscribe) {
        ms::SubscriberManager::Options sopt;
        sopt.self_peer_id = self_peer_id_;
        sopt.self_name = cfg.name;
        sopt.subscribe_all = false;  // UI 按需订阅：进房默认不订任何人
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            // SubscriberManager 默认下行选档即 auto，无需额外 SetStreamType。
            submgr_ = std::make_unique<ms::SubscriberManager>(*sig_, sopt,
                                                               grid_.get());
        }
        if (!submgr_->Start(&err)) {
            SetError("subscriber start failed: " + err);
            DoLeave();
            return;
        }
    }

    RefreshPublishLocked();
    std::printf("[ui-controller] joined room=%s peer=%s pub=%d sub=%d\n",
                cfg.room.c_str(), self_peer_id_.c_str(),
                cfg.publish ? 1 : 0, cfg.subscribe ? 1 : 0);
}

void ConferenceController::DoLeave() {
    if (!in_room_ && !sig_) {
        return;
    }

    // 第一步：请求 UI 线程脱离媒体宿主并等待确认。UI 线程的 PumpHost 是唯一
    // 在 SDL_Renderer 上解码/更新纹理的路径，必须先停掉，下面 worker 线程
    // 销毁订阅/发布会话（会停回调线程、RemoveSource）才不会与渲染并发，
    // 从根上消除 Leave 时的快速失败(0xC0000409)崩溃。
    // 关窗(closing_)时帧循环已退出、无人响应握手，直接跳过以免白等 3 秒。
    if (!closing_) {
        {
            std::lock_guard<std::mutex> lk(detach_mu_);
            detach_requested_ = true;
            detach_acknowledged_ = false;
        }
        std::unique_lock<std::mutex> lk(detach_mu_);
        detach_cv_.wait_for(lk, std::chrono::seconds(3),
                            [this] { return detach_acknowledged_; });
        detach_requested_ = false;
        detach_acknowledged_ = false;
    }

    // 锁内把会话指针摘到局部变量：此后 UI 线程的 Snapshot() 立即看不到它们，
    // 杜绝与下方 Stop/析构并发解引用的 UAF。阻塞慢操作全部移到锁外执行。
    std::unique_ptr<ms::SubscriberManager> local_sub;
    std::unique_ptr<ms::PublishSession> local_pub;
    std::vector<std::pair<std::string, std::string>> producers;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        state_.phase = "leaving";
        local_sub = std::move(submgr_);
        local_pub = std::move(publisher_);
        producers = std::move(producers_);
    }

    // 顺序与 main.cpp 退出路径一致：订阅 → 发布 → 信令。grid_ 常驻不销毁，
    // 其渲染源由 SubscriberManager::Stop() 内部 RemoveSource 清干净。
    if (local_sub) {
        local_sub->Stop();   // 阻塞：销毁各订阅 PC
        local_sub.reset();
    }
    if (sig_) {
        sig_->ClearPublishNotificationHandler();
    }
    if (local_pub) {
        local_pub->StopCapture();
        std::string err;
        for (const auto& [id, kind] : producers) {
            const std::string data = "{\"producerId\":\"" + id + "\"}";
            std::string resp;
            if (sig_ && !sig_->Request("closeProducer", data, &resp, &err)) {
                std::fprintf(stderr,
                             "[ui-controller] closeProducer failed %s: %s\n",
                             id.c_str(), err.c_str());
            }
        }
        local_pub.reset();   // 析构发布会话 PC
    }
    if (sig_) {
        sig_->Close();
        sig_.reset();
    }

    in_room_ = false;
    self_peer_id_.clear();
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        const bool muted = state_.muted;  // 静音偏好跨 join 保留
        state_ = UiSnapshot{};
        state_.phase = "idle";
        state_.muted = muted;
    }
    std::printf("[ui-controller] left room\n");
}

void ConferenceController::WorkerLoop() {
    while (true) {
        Command cmd;
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [this] { return stop_ || !queue_.empty(); });
            if (stop_ && queue_.empty()) {
                return;
            }
            cmd = std::move(queue_.front());
            queue_.pop_front();
        }

        switch (cmd.type) {
            case CmdType::kRecoverPublish:
                DoRecoverPublish();
                break;
            case CmdType::kQuit:
                DoLeave();
                return;
            case CmdType::kJoin:
                DoJoin(cmd.join);
                break;
            case CmdType::kLeave:
                DoLeave();
                break;
            case CmdType::kWatch:
                if (submgr_) submgr_->Watch(cmd.text);
                break;
            case CmdType::kUnwatch:
                if (submgr_) submgr_->Unwatch(cmd.text);
                break;
            case CmdType::kSetMemberStream: {
                if (submgr_) {
                    submgr_->SetMemberStreamType(cmd.text, cmd.text2);
                    // 档位号显示为分辨率（0/1/2 → 180p/360p/720p）。
                    std::string label = cmd.text2;
                    if (label != "auto") {
                        static const char* kLayerLabels[] = {"180p", "360p", "720p"};
                        const int idx = std::atoi(label.c_str());
                        if (idx >= 0 && idx <= 2) {
                            label = kLayerLabels[idx];
                        }
                    }
                    SetToast(cmd.text + ": stream " + label, true);
                } else {
                    SetToast("Set stream failed: not joined", false);
                }
                break;
            }
            case CmdType::kSetMuted:
                if (grid_) grid_->SetMuted(cmd.flag);
                {
                    std::lock_guard<std::mutex> lk(state_mu_);
                    state_.muted = cmd.flag;
                }
                break;
        }
    }
}

}  // namespace ui
