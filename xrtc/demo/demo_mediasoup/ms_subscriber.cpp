#include "ms_subscriber.h"

#include <chrono>
#include <cstdio>
#include <utility>

#include "media/media_grid.h"
#include "ms_signaling.h"
#include "ms_subscribe_session.h"

#include "cjson_util.h"

namespace ms {

SubscriberManager::SubscriberManager(SignalingClient& sig, Options options,
                                     demo::MediaGrid* grid)
    : sig_(sig), options_(std::move(options)), grid_(grid) {}

SubscriberManager::~SubscriberManager() {
    Stop();
}

bool SubscriberManager::Start(std::string* error) {
    // 注册通知回调（读线程）：newProducer 入队，producerClosed 回收会话。
    sig_.SetNotificationHandler([this](const Notification& n) { OnNotification(n); });

    // 拉取房间内已有 producer 一次性入目录并按 watch 过滤入队。
    std::string resp;
    if (!sig_.Request("getProducers", "{}", &resp, error)) {
        return false;
    }
    auto d = xrtc_json::Parse(resp);
    const cJSON* producers = xrtc_json::GetArray(d.get(), "producers");
    if (producers == nullptr) {
        if (error) {
            *error = "getProducers response malformed";
        }
        return false;
    }
    const cJSON* p = nullptr;
    cJSON_ArrayForEach(p, producers) {
        RemoteProducer rp;
        if (!xrtc_json::GetString(p, "producerId", &rp.producer_id) ||
            !xrtc_json::GetString(p, "kind", &rp.kind)) {
            continue;
        }
        rp.peer_id = xrtc_json::GetStringOr(p, "peerId");
        rp.name = xrtc_json::GetStringOr(p, "name");
        xrtc_json::GetInt(p, "layers", &rp.spatial_layers);
        if (rp.peer_id == options_.self_peer_id ||
            (!options_.self_name.empty() && rp.name == options_.self_name)) {
            continue;  // 永远跳过自己
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            directory_[rp.producer_id] = rp;
            if (!WatchedLocked(rp.name)) {
                continue;
            }
        }
        Enqueue(std::move(rp));
    }

    // 同步拉取房间内已有的 dataProducers 并按 watch 过滤入队订阅。
    const cJSON* data_producers = xrtc_json::GetArray(d.get(), "dataProducers");
    if (data_producers != nullptr) {
        const cJSON* dp = nullptr;
        cJSON_ArrayForEach(dp, data_producers) {
            RemoteDataProducer rdp;
            if (!xrtc_json::GetString(dp, "dataProducerId", &rdp.data_producer_id)) {
                continue;
            }
            rdp.peer_id = xrtc_json::GetStringOr(dp, "peerId");
            rdp.name = xrtc_json::GetStringOr(dp, "name");
            rdp.label = xrtc_json::GetStringOr(dp, "label");
            rdp.protocol = xrtc_json::GetStringOr(dp, "protocol");
            if (rdp.peer_id == options_.self_peer_id ||
                (!options_.self_name.empty() && rdp.name == options_.self_name)) {
                continue;
            }
            {
                std::lock_guard<std::mutex> lk(mu_);
                data_directory_[rdp.data_producer_id] = rdp;
                if (!WatchedLocked(rdp.name)) {
                    continue;
                }
            }
            EnqueueData(std::move(rdp));
        }
    }

    worker_ = std::thread([this] { WorkerLoop(); });
    return true;
}

void SubscriberManager::Stop() {
    // 先注销信令通知回调并等待在途回调返回：ReadLoop 持的是回调副本、
    // 在 mu_ 外执行，若不同步就在下面的 reset/析构后调回已释放的 this
    // （DoLeave 里本对象随即被销毁），造成 UAF 崩溃。
    sig_.ClearNotificationHandler();
    worker_stop_.store(true);
    pending_cv_.notify_one();
    if (worker_.joinable()) {
        worker_.join();
    }
    std::vector<std::string> grid_ids;
    std::vector<std::shared_ptr<xrtc::DataChannel>> dc_to_close;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& [pid, s] : sessions_) {
            closed_sessions_frames_ += s->frames.load();
        }
        sessions_.clear();
        sessions_by_mid_.clear();
        for (auto& [dpid, ds] : data_sessions_) {
            closed_data_messages_ += ds->messages.load();
            if (ds->channel) {
                dc_to_close.push_back(ds->channel);
            }
        }
        data_sessions_.clear();
        data_inflight_.clear();
        for (const auto& [peer_id, n] : grid_refcount_) {
            if (n > 0) {
                grid_ids.push_back(peer_id);
            }
        }
        grid_refcount_.clear();
        inflight_.clear();
    }
    for (auto& dc : dc_to_close) {
        dc->Close();
    }
    if (grid_) {
        for (const auto& id : grid_ids) {
            grid_->RemoveSource(id);
        }
    }
    receive_session_.reset();
}

void SubscriberManager::Watch(const std::string& name) {
    std::vector<RemoteProducer> to_sub;
    std::vector<RemoteDataProducer> to_sub_data;
    {
        std::lock_guard<std::mutex> lk(mu_);
        watch_.insert(name);
        // 补订：目录里已存在但当时被过滤掉的 producer / dataProducer。
        for (const auto& [pid, rp] : directory_) {
            if (rp.name == name && !sessions_.count(pid) && !inflight_.count(pid)) {
                to_sub.push_back(rp);
            }
        }
        for (const auto& [dpid, rdp] : data_directory_) {
            if (rdp.name == name && !data_sessions_.count(dpid) && !data_inflight_.count(dpid)) {
                to_sub_data.push_back(rdp);
            }
        }
    }
    for (auto& rp : to_sub) {
        Enqueue(std::move(rp));
    }
    for (auto& rdp : to_sub_data) {
        EnqueueData(std::move(rdp));
    }
}

void SubscriberManager::Unwatch(const std::string& name) {
    std::vector<std::string> to_drop;
    std::vector<std::string> to_drop_data;
    {
        std::lock_guard<std::mutex> lk(mu_);
        watch_.erase(name);
        for (const auto& [pid, s] : sessions_) {
            auto it = directory_.find(pid);
            if (it != directory_.end() && it->second.name == name) {
                to_drop.push_back(pid);
            }
        }
        for (const auto& [dpid, ds] : data_sessions_) {
            if (ds->name == name) {
                to_drop_data.push_back(dpid);
            }
        }
    }
    for (const auto& pid : to_drop) {
        DropSession(pid, true);
    }
    for (const auto& dpid : to_drop_data) {
        DropDataSession(dpid, true);
    }
}

std::vector<std::string> SubscriberManager::WatchList() const {
    std::lock_guard<std::mutex> lk(mu_);
    return {watch_.begin(), watch_.end()};
}

void SubscriberManager::SetStreamType(const std::string& type) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        stream_type_ = type;
    }
    // Request 会等待读线程投递响应，先取 consumerId，避免持锁请求造成死锁。
    std::vector<std::pair<std::string, std::string>> video_consumers;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& [pid, s] : sessions_) {
            if (s->kind == "video") {
                video_consumers.emplace_back(pid, s->consumer_id);
            }
        }
    }
    for (const auto& [pid, cid] : video_consumers) {
        std::string err;
        const std::string data = "{\"consumerId\":\"" + cid +
                                 "\",\"streamType\":\"" + type + "\"}";
        if (!sig_.Request("setStreamType", data, nullptr, &err, 10000)) {
            std::fprintf(stderr, "[sub] setStreamType failed for %s: %s\n",
                         pid.c_str(), err.c_str());
        } else {
            std::fprintf(stderr, "[sub] streamType=%s applied to %s\n", type.c_str(),
                        pid.c_str());
        }
    }
}

void SubscriberManager::SetMemberStreamType(const std::string& name,
                                            const std::string& type) {
    if (type != "auto" && type != "0" && type != "1" && type != "2") {
        return;
    }
    // 先收集 consumerId，避免持 mu_ 期间阻塞读线程。
    std::vector<std::pair<std::string, std::string>> video_consumers;
    {
        std::lock_guard<std::mutex> lk(mu_);
        member_stream_type_[name] = type;
        for (const auto& [pid, rp] : directory_) {
            if (rp.name == name && rp.kind == "video" &&
                sessions_.count(pid) != 0) {
                video_consumers.emplace_back(pid, sessions_.at(pid)->consumer_id);
            }
        }
    }
    for (const auto& [pid, cid] : video_consumers) {
        std::string err;
        const std::string data = "{\"consumerId\":\"" + cid +
                                 "\",\"streamType\":\"" + type + "\"}";
        if (!sig_.Request("setStreamType", data, nullptr, &err, 10000)) {
            std::fprintf(stderr, "[sub] setStreamType(%s) failed for %s: %s\n",
                         type.c_str(), pid.c_str(), err.c_str());
        } else {
            std::fprintf(stderr, "[sub] streamType=%s applied to %s (%s)\n",
                        type.c_str(), pid.c_str(), name.c_str());
        }
    }
}

std::string SubscriberManager::StreamType() const {
    std::lock_guard<std::mutex> lk(mu_);
    return stream_type_;
}

std::uint64_t SubscriberManager::TotalFramesReceived() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::uint64_t total = closed_sessions_frames_;
    for (const auto& [pid, s] : sessions_) {
        total += s->frames.load();
    }
    return total;
}

std::size_t SubscriberManager::ActiveSessionCount() const {
    std::lock_guard<std::mutex> lk(mu_);
    return sessions_.size();
}

std::uint64_t SubscriberManager::TotalDataMessagesReceived() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::uint64_t total = closed_data_messages_;
    for (const auto& [dpid, ds] : data_sessions_) {
        total += ds->messages.load();
    }
    return total;
}

std::size_t SubscriberManager::ActiveDataSessionCount() const {
    std::lock_guard<std::mutex> lk(mu_);
    return data_sessions_.size();
}

void SubscriberManager::SetOnDataMessageCallback(OnDataMessageCallback cb) {
    std::lock_guard<std::mutex> lk(mu_);
    on_data_message_ = std::move(cb);
}

void SubscriberManager::PrintStats() const {
    std::lock_guard<std::mutex> lk(mu_);
    if (receive_session_ && receive_session_->NativePeer()) {
        std::fprintf(stderr, "[sub] shared receive transceivers=%zu active=%zu data=%zu\n",
                     receive_session_->NativePeer()->GetTransceivers().size(),
                     sessions_.size(), data_sessions_.size());
    }
    std::size_t i = 0;
    for (const auto& [pid, s] : sessions_) {
        auto it = directory_.find(pid);
        const char* name = it != directory_.end() ? it->second.name.c_str() : "?";
        std::fprintf(stderr, "[sub] #%zu producer=%s name=%s state=%d frames=%llu bytes=%llu\n",
                    i++, pid.c_str(), name,
                    static_cast<int>(receive_session_ ? receive_session_->ConnectionState()
                                             : xrtc::PeerConnectionState::kClosed),
                    static_cast<unsigned long long>(s->frames.load()),
                    static_cast<unsigned long long>(s->bytes.load()));
    }
    for (const auto& [dpid, ds] : data_sessions_) {
        std::fprintf(stderr, "[sub-dc] dataProducer=%s name=%s label=%s sid=%u msgs=%llu bytes=%llu\n",
                     dpid.c_str(), ds->name.c_str(), ds->label.c_str(),
                     static_cast<unsigned>(ds->stream_id),
                     static_cast<unsigned long long>(ds->messages.load()),
                     static_cast<unsigned long long>(ds->bytes.load()));
    }
    std::fflush(stdout);
}

SubscriberManager::Snapshot SubscriberManager::GetSnapshot() const {
    Snapshot snap;
    std::lock_guard<std::mutex> lk(mu_);
    snap.producers.reserve(directory_.size());
    for (const auto& [pid, rp] : directory_) {
        ProducerInfo info;
        info.producer_id = rp.producer_id;
        info.peer_id = rp.peer_id;
        info.name = rp.name;
        info.kind = rp.kind;
        info.spatial_layers = rp.spatial_layers;
        auto it = sessions_.find(pid);
        if (it != sessions_.end()) {
            info.active = true;
            info.conn_state = static_cast<int>(receive_session_ ? receive_session_->ConnectionState()
                                              : xrtc::PeerConnectionState::kClosed);
            info.frames = it->second->frames.load();
            info.bytes = it->second->bytes.load();
        }
        snap.producers.push_back(std::move(info));
    }
    snap.watch.assign(watch_.begin(), watch_.end());
    snap.stream_type = stream_type_;
    snap.member_stream_types = member_stream_type_;
    snap.active_sessions = sessions_.size();
    snap.receive_peer_connections = receive_session_ ? 1 : 0;
    snap.receive_transceivers = receive_session_ && receive_session_->NativePeer()
        ? receive_session_->NativePeer()->GetTransceivers().size() : 0;
    snap.total_frames = closed_sessions_frames_;
    for (const auto& [pid, s] : sessions_) {
        snap.total_frames += s->frames.load();
    }
    return snap;
}

bool SubscriberManager::WatchedLocked(const std::string& name) const {
    if (!options_.subscribe_all) {
        // 按需订阅模式：只看 watch 集，空集=谁都不订。
        return watch_.count(name) != 0;
    }
    return watch_.empty() || watch_.count(name) != 0;
}

bool SubscriberManager::PeerHasVideoLocked(const std::string& peer_id) const {
    for (const auto& [pid, rp] : directory_) {
        if (rp.peer_id == peer_id && rp.kind == "video") {
            return true;
        }
    }
    return false;
}

// 从 directory_ 移除指定 producer 并同步回收 UI 渲染源（当其 peer 已无
// 其他 producer 时）。不持有 mu_，调用方需自行加锁。用于 producerClosed
// 在 session 尚未建立时、以及订阅失败时的目录残留清理，避免幽灵成员
// 永远 pending 并反复重试订阅。
void SubscriberManager::EraseDirectoryEntry(const std::string& producer_id) {
    std::string peer_id;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = directory_.find(producer_id);
        if (it == directory_.end()) {
            return;
        }
        peer_id = it->second.peer_id;
        directory_.erase(it);
        if (PeerHasVideoLocked(peer_id)) {
            return;
        }
        auto rc = grid_refcount_.find(peer_id);
        if (rc != grid_refcount_.end() && --rc->second <= 0) {
            grid_refcount_.erase(rc);
        } else {
            peer_id.clear();
        }
    }
    if (!peer_id.empty() && grid_) {
        grid_->RemoveSource(peer_id);
    }
}

// 渲染源按 peer 建：视频会话必建；纯音频 peer（无已知视频 producer）也建，
// 让其 PCM 进混音；有视频 producer 的 peer 的音频会话不单独建源，
// 等视频会话建源后音频帧进同一源混音（音频不占独立格子）。
void SubscriberManager::MaybeAddGridSource(const RemoteProducer& rp) {
    if (!grid_) {
        return;
    }
    bool need = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        need = rp.kind == "video" || !PeerHasVideoLocked(rp.peer_id);
        if (need) {
            grid_refcount_[rp.peer_id] += 1;
        }
    }
    if (need) {
        grid_->AddSource(rp.peer_id, rp.name);
    }
}

void SubscriberManager::Enqueue(RemoteProducer rp) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (sessions_.count(rp.producer_id) || inflight_.count(rp.producer_id)) {
            return;  // 已订阅或已入队
        }
        inflight_.insert(rp.producer_id);
    }
    {
        std::lock_guard<std::mutex> lk(pending_mu_);
        ReceiveTask task;
        task.type = ReceiveTask::Type::kSubscribe;
        task.producer = std::move(rp);
        pending_.push(std::move(task));
    }
    pending_cv_.notify_one();
}

void SubscriberManager::EnqueueData(RemoteDataProducer rdp) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (data_sessions_.count(rdp.data_producer_id) ||
            data_inflight_.count(rdp.data_producer_id)) {
            return;
        }
        data_inflight_.insert(rdp.data_producer_id);
    }
    {
        std::lock_guard<std::mutex> lk(pending_mu_);
        ReceiveTask task;
        task.type = ReceiveTask::Type::kSubscribeData;
        task.data_producer = std::move(rdp);
        pending_.push(std::move(task));
    }
    pending_cv_.notify_one();
}

void SubscriberManager::EnqueueResetReceive() {
    ReceiveTask task;
    task.type = ReceiveTask::Type::kResetReceive;
    task.epoch = receive_epoch_;
    {
        std::lock_guard<std::mutex> lk(pending_mu_);
        pending_.push(std::move(task));
    }
    pending_cv_.notify_one();
}

void SubscriberManager::EnqueueRenegotiation(const std::string& json) {
    auto d = xrtc_json::Parse(json);
    if (!d || !cJSON_IsObject(d.get())) return;
    ReceiveTask task;
    task.epoch = receive_epoch_;
    if (xrtc_json::GetBoolOr(d.get(), "resetReceive", false)) {
        task.type = ReceiveTask::Type::kResetReceive;
    } else {
        if (!xrtc_json::GetString(d.get(), "sessionId", &task.session_id) ||
            !xrtc_json::GetString(d.get(), "sdpOffer", &task.sdp_offer)) {
            return;
        }
        task.type = ReceiveTask::Type::kRenegotiate;
    }
    {
        std::lock_guard<std::mutex> lk(pending_mu_);
        pending_.push(std::move(task));
    }
    pending_cv_.notify_one();
}

void SubscriberManager::EnqueueRecovery() {
    ReceiveTask task;
    task.type = ReceiveTask::Type::kRecoverReceive;
    {
        std::lock_guard<std::mutex> lk(pending_mu_);
        pending_.push(std::move(task));
    }
    pending_cv_.notify_one();
}

void SubscriberManager::OnNotification(const Notification& n) {
    // 诊断日志：先无条件打一条，确认通知是否到达本回调（便于排查静默丢失）。
    std::fprintf(stderr, "[sub] notify event=%s raw=%s\n", n.event.c_str(),
                n.raw_data.c_str());
    auto d = xrtc_json::Parse(n.raw_data);
    if (!d || !cJSON_IsObject(d.get())) {
        return;
    }
    if (n.event == "renegotiate") {
        EnqueueRenegotiation(n.raw_data);
        return;
    }
    if (n.event == "newDataProducer") {
        RemoteDataProducer rdp;
        if (!xrtc_json::GetString(d.get(), "dataProducerId", &rdp.data_producer_id)) {
            return;
        }
        rdp.peer_id = xrtc_json::GetStringOr(d.get(), "peerId");
        rdp.name = xrtc_json::GetStringOr(d.get(), "name");
        rdp.label = xrtc_json::GetStringOr(d.get(), "label");
        rdp.protocol = xrtc_json::GetStringOr(d.get(), "protocol");
        if (rdp.peer_id == options_.self_peer_id ||
            (!options_.self_name.empty() && rdp.name == options_.self_name)) {
            return;
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            data_directory_[rdp.data_producer_id] = rdp;
            if (!WatchedLocked(rdp.name)) {
                return;
            }
        }
        std::fprintf(stderr, "[sub-dc] newDataProducer %s label=%s name=%s, subscribing\n",
                     rdp.data_producer_id.c_str(), rdp.label.c_str(), rdp.name.c_str());
        EnqueueData(std::move(rdp));
        return;
    }
    if (n.event == "dataProducerClosed") {
        std::string dpid;
        if (!xrtc_json::GetString(d.get(), "dataProducerId", &dpid)) {
            return;
        }
        std::shared_ptr<xrtc::DataChannel> dc_to_close;
        {
            std::lock_guard<std::mutex> lk(mu_);
            data_directory_.erase(dpid);
            data_inflight_.erase(dpid);
            auto it = data_sessions_.find(dpid);
            if (it != data_sessions_.end()) {
                closed_data_messages_ += it->second->messages.load();
                dc_to_close = it->second->channel;
                data_sessions_.erase(it);
            }
        }
        if (dc_to_close) {
            dc_to_close->Close();
        }
        if (xrtc_json::GetBoolOr(d.get(), "resetReceive", false)) {
            EnqueueRenegotiation(n.raw_data);
        }
        return;
    }
    std::string producer_id;
    if (!xrtc_json::GetString(d.get(), "producerId", &producer_id)) {
        return;
    }

    if (n.event == "newProducer") {
        RemoteProducer rp;
        rp.producer_id = producer_id;
        rp.kind = xrtc_json::GetStringOr(d.get(), "kind", "video");
        rp.peer_id = xrtc_json::GetStringOr(d.get(), "peerId");
        rp.name = xrtc_json::GetStringOr(d.get(), "name");
        xrtc_json::GetInt(d.get(), "layers", &rp.spatial_layers);
        if (rp.peer_id == options_.self_peer_id ||
            (!options_.self_name.empty() && rp.name == options_.self_name)) {
            return;
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            directory_[rp.producer_id] = rp;
            if (!WatchedLocked(rp.name)) {
                std::fprintf(stderr, "[sub] newProducer %s (%s) filtered by watch\n",
                            rp.producer_id.c_str(), rp.name.c_str());
                return;
            }
        }
        std::fprintf(stderr, "[sub] newProducer %s kind=%s name=%s, subscribing\n",
                    rp.producer_id.c_str(), rp.kind.c_str(), rp.name.c_str());
        Enqueue(std::move(rp));
        return;
    }

    if (n.event == "layersChange") {
        // simulcast 当前档位变化（含砍层导致的被动降档，§4.4）：信令读线程
        // 上触发，只做轻量 UI 更新（格子标题叠加当前档位），不发请求。
        const int spatial = xrtc_json::GetIntOr(d.get(), "spatialLayer", -1);
        std::string peer_id, name;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = directory_.find(producer_id);
            if (it != directory_.end()) {
                peer_id = it->second.peer_id;
                name = it->second.name;
            }
        }
        const char* label = "无流";
        switch (spatial) {
            case 0:  label = "180p"; break;
            case 1:  label = "360p"; break;
            case 2:  label = "720p"; break;
            default: break;
        }
        std::fprintf(stderr, "[sub] layersChange producer=%s name=%s → %s\n",
                    producer_id.c_str(), name.c_str(), label);
        if (grid_ && !peer_id.empty()) {
            grid_->SetSourceTitle(peer_id,
                                  name + " [" + label + "]");
        }
        return;
    }

    if (n.event == "producerClosed") {
        {
            std::lock_guard<std::mutex> lk(mu_);
            directory_.erase(producer_id);
            // DropSession 需要同一把 mu_，这里直接内联回收，避免重入死锁。
            auto it = sessions_.find(producer_id);
            if (it == sessions_.end()) {
                // session 尚未建立（还在 pending/inflight）：清目录残留，
                // 否则该 producer 会一直留在列表里反复重试订阅。
                std::fprintf(stderr, "[sub] producerClosed %s (no session yet), dropped from directory\n",
                            producer_id.c_str());
                inflight_.erase(producer_id);
            } else {
                closed_sessions_frames_ += it->second->frames.load();
                const std::string peer_id = it->second->peer_id;
                std::fprintf(stderr, "[sub] producer closed, releasing session producer=%s frames=%llu\n",
                            producer_id.c_str(),
                            static_cast<unsigned long long>(it->second->frames.load()));
                sessions_by_mid_.erase(it->second->mid);
                sessions_.erase(it);
                inflight_.erase(producer_id);
                auto rc = grid_refcount_.find(peer_id);
                if (rc != grid_refcount_.end() && --rc->second <= 0) {
                    grid_refcount_.erase(rc);
                    if (grid_) {
                        grid_->RemoveSource(peer_id);
                    }
                }
            }
            // 配对日志：删除后打印目录剩余，便于核对 newProducer/producerClosed 是否配对。
            std::fprintf(stderr, "[sub] directory now has %zu producer(s):", directory_.size());
            for (const auto& kv : directory_) {
                std::printf(" %s(%s)", kv.first.c_str(), kv.second.name.c_str());
            }
            std::printf("\n");
        }
        if (cJSON_GetObjectItemCaseSensitive(d.get(), "resetReceive") != nullptr ||
            cJSON_GetObjectItemCaseSensitive(d.get(), "sessionId") != nullptr) {
            EnqueueRenegotiation(n.raw_data);
        }
    }
}

void SubscriberManager::DropSession(const std::string& producer_id,
                                    bool notify_server) {
    std::string peer_id;
    std::string consumer_id;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = sessions_.find(producer_id);
        if (it == sessions_.end()) {
            inflight_.erase(producer_id);
            return;
        }
        closed_sessions_frames_ += it->second->frames.load();
        peer_id = it->second->peer_id;
        consumer_id = it->second->consumer_id;
        sessions_by_mid_.erase(it->second->mid);
        sessions_.erase(it);
        inflight_.erase(producer_id);
        auto rc = grid_refcount_.find(peer_id);
        if (rc != grid_refcount_.end() && --rc->second <= 0) {
            grid_refcount_.erase(rc);
        } else {
            peer_id.clear();
        }
    }
    if (notify_server && !consumer_id.empty()) {
        const std::string data = "{\"consumerId\":\"" + consumer_id + "\"}";
        std::string err;
        std::string resp;
        {
            std::lock_guard<std::mutex> op_lk(receive_op_mu_);
            if (!sig_.Request("closeConsumer", data, &resp, &err, 10000)) {
                std::fprintf(stderr, "[sub] closeConsumer failed: %s\n", err.c_str());
            }
        }
        if (!resp.empty()) {
            EnqueueRenegotiation(resp);
        }
    }
    if (grid_ && !peer_id.empty()) {
        grid_->RemoveSource(peer_id);
    }
}

void SubscriberManager::DropDataSession(const std::string& data_producer_id,
                                        bool notify_server) {
    std::string data_consumer_id;
    std::shared_ptr<xrtc::DataChannel> dc;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = data_sessions_.find(data_producer_id);
        if (it == data_sessions_.end()) {
            data_inflight_.erase(data_producer_id);
            return;
        }
        closed_data_messages_ += it->second->messages.load();
        data_consumer_id = it->second->data_consumer_id;
        dc = it->second->channel;
        data_sessions_.erase(it);
        data_inflight_.erase(data_producer_id);
    }
    if (dc) {
        dc->Close();
    }
    if (notify_server && !data_consumer_id.empty()) {
        bool reset_receive = false;
        std::string err;
        {
            std::lock_guard<std::mutex> op_lk(receive_op_mu_);
            if (!sig_.CloseDataConsumer(data_consumer_id, &reset_receive, &err, 10000)) {
                std::fprintf(stderr, "[sub-dc] closeDataConsumer failed: %s\n", err.c_str());
            }
        }
        if (reset_receive) {
            EnqueueResetReceive();
        }
    }
}

void SubscriberManager::WorkerLoop() {
    while (true) {
        ReceiveTask task;
        {
            std::unique_lock<std::mutex> lk(pending_mu_);
            pending_cv_.wait(lk, [&] {
                return !pending_.empty() || worker_stop_.load();
            });
            if (worker_stop_.load() && pending_.empty()) {
                return;
            }
            task = std::move(pending_.front());
            pending_.pop();
        }
        if (task.type == ReceiveTask::Type::kRecoverReceive) {
            RecoverReceive();
            continue;
        }
        if (task.type == ReceiveTask::Type::kSubscribeData) {
            RemoteDataProducer rdp = std::move(task.data_producer);
            if (!StartDataSession(rdp)) {
                std::lock_guard<std::mutex> lk(mu_);
                data_inflight_.erase(rdp.data_producer_id);
            }
            continue;
        }
        if (task.type != ReceiveTask::Type::kSubscribe) {
            if (!CompleteRenegotiation(task)) {
                RecoverReceive();
            }
            continue;
        }
        RemoteProducer rp = std::move(task.producer);
        if (!StartSession(rp)) {
            EraseDirectoryEntry(rp.producer_id);
            std::lock_guard<std::mutex> lk(mu_);
            inflight_.erase(rp.producer_id);
        }
    }
}

bool SubscriberManager::CompleteRenegotiation(const ReceiveTask& task) {
    std::lock_guard<std::mutex> op_lk(receive_op_mu_);
    if (task.epoch != receive_epoch_) {
        std::fprintf(stderr, "[sub] discard stale receive task\n");
        return true;
    }
    if (task.type == ReceiveTask::Type::kResetReceive) {
        receive_epoch_ += 1;
        receive_session_.reset();
        return true;
    }
    if (!receive_session_) return false;
    std::string answer;
    std::string err;
    if (!receive_session_->SetRemoteOfferAndCreateAnswer(
            task.sdp_offer, &answer, &err)) {
        std::fprintf(stderr, "[sub] renegotiation answer failed: %s\n", err.c_str());
        return false;
    }
    auto req = xrtc_json::CreateObject();
    cJSON_AddStringToObject(req.get(), "sessionId", task.session_id.c_str());
    cJSON_AddStringToObject(req.get(), "sdpAnswer", answer.c_str());
    if (!sig_.Request("subscribeAnswer", xrtc_json::Print(req.get()), nullptr, &err, 30000)) {
        std::fprintf(stderr, "[sub] renegotiation subscribeAnswer failed: %s\n", err.c_str());
        return false;
    }
    return true;
}

bool SubscriberManager::RecoverReceive() {
    std::lock_guard<std::mutex> op_lk(receive_op_mu_);
    std::string err;
    if (!sig_.Request("resetReceive", "{}", nullptr, &err, 10000)) {
        std::fprintf(stderr, "[sub] resetReceive failed: %s\n", err.c_str());
        return false;
    }
    receive_epoch_ += 1;
    receive_session_.reset();
    std::vector<std::string> grid_ids;
    std::vector<RemoteProducer> to_sub;
    std::vector<RemoteDataProducer> to_sub_data;
    std::vector<std::shared_ptr<xrtc::DataChannel>> dc_to_close;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& [pid, session] : sessions_) {
            closed_sessions_frames_ += session->frames.load();
        }
        sessions_.clear();
        sessions_by_mid_.clear();
        inflight_.clear();
        for (const auto& [dpid, ds] : data_sessions_) {
            closed_data_messages_ += ds->messages.load();
            if (ds->channel) dc_to_close.push_back(ds->channel);
        }
        data_sessions_.clear();
        data_inflight_.clear();
        for (const auto& [peer_id, count] : grid_refcount_) {
            if (count > 0) grid_ids.push_back(peer_id);
        }
        grid_refcount_.clear();
        for (const auto& [pid, rp] : directory_) {
            if (WatchedLocked(rp.name)) to_sub.push_back(rp);
        }
        for (const auto& [dpid, rdp] : data_directory_) {
            if (WatchedLocked(rdp.name)) to_sub_data.push_back(rdp);
        }
    }
    for (auto& dc : dc_to_close) dc->Close();
    if (grid_) {
        for (const auto& id : grid_ids) grid_->RemoveSource(id);
    }
    for (auto& rp : to_sub) Enqueue(std::move(rp));
    for (auto& rdp : to_sub_data) EnqueueData(std::move(rdp));
    std::fprintf(stderr, "[sub] receive recovery restarted %zu av + %zu data subscriptions\n",
                 to_sub.size(), to_sub_data.size());
    return true;
}

void SubscriberManager::EnsureReceiveSessionLocked() {
    if (receive_session_) return;
    receive_session_ = std::make_unique<ms::SubscribeSession>();
    receive_session_->SetConnectionStateHandler(
        [this](xrtc::PeerConnectionState state) {
            if (state == xrtc::PeerConnectionState::kFailed) {
                EnqueueRecovery();
            }
        });
    receive_session_->SetOnTrackCallback(
        [this](const std::string& track_mid,
               std::shared_ptr<xrtc::RtpTransceiver> tx) {
            OnRemoteTrack(track_mid, std::move(tx));
        });
}

bool SubscriberManager::StartDataSession(const RemoteDataProducer& rdp) {
    std::lock_guard<std::mutex> op_lk(receive_op_mu_);
    std::string err;
    SubscribeDataResult res;
    bool ok = false;
    for (int attempt = 0; attempt < 20 && !ok; ++attempt) {
        if (sig_.SubscribeData(rdp.data_producer_id, &res, &err, 30000)) {
            ok = true;
            break;
        }
        if (err.find("another subscription is being negotiated") == std::string::npos) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (!ok) {
        std::fprintf(stderr, "[sub-dc] subscribeData failed for %s: %s\n",
                     rdp.data_producer_id.c_str(), err.c_str());
        return false;
    }

    EnsureReceiveSessionLocked();

    std::string sdp_answer;
    if (!res.sdp_offer.empty()) {
        if (!receive_session_->SetRemoteOfferAndCreateAnswer(
                res.sdp_offer, &sdp_answer, &err)) {
            std::fprintf(stderr, "[sub-dc] answer failed: %s\n", err.c_str());
            return false;
        }
    }

    if (!receive_session_->NativePeer()) {
        std::fprintf(stderr, "[sub-dc] receive peer not initialized\n");
        return false;
    }

    xrtc::DataChannelInit dc_init;
    dc_init.negotiated = true;
    dc_init.id = res.stream_id;
    dc_init.ordered = res.ordered;
    auto dc = receive_session_->NativePeer()->CreateDataChannel(res.label, dc_init);
    if (!dc) {
        std::fprintf(stderr, "[sub-dc] CreateDataChannel failed label=%s sid=%u\n",
                     res.label.c_str(), static_cast<unsigned>(res.stream_id));
        return false;
    }

    auto ds = std::make_shared<DataSession>();
    ds->data_producer_id = rdp.data_producer_id;
    ds->data_consumer_id = res.data_consumer_id;
    ds->peer_id = rdp.peer_id;
    ds->name = rdp.name;
    ds->label = res.label;
    ds->protocol = res.protocol;
    ds->stream_id = res.stream_id;
    ds->channel = dc;

    dc->SetOnOpen([ds]() {
        std::fprintf(stderr, "[sub-dc] open from=%s label=%s sid=%u\n",
                     ds->name.c_str(), ds->label.c_str(),
                     static_cast<unsigned>(ds->stream_id));
        std::printf("[sub-dc] open from=%s label=%s sid=%u\n",
                    ds->name.c_str(), ds->label.c_str(),
                    static_cast<unsigned>(ds->stream_id));
        std::fflush(stdout);
    });
    dc->SetOnMessage([this, ds](const xrtc::DataChannelMessage& msg) {
        ds->messages.fetch_add(1, std::memory_order_relaxed);
        ds->bytes.fetch_add(msg.size, std::memory_order_relaxed);
        std::string payload;
        if (msg.data != nullptr && msg.size > 0) {
            payload.assign(reinterpret_cast<const char*>(msg.data), msg.size);
        }
        if (msg.binary) {
            std::printf("[sub-dc] msg from=%s label=%s binary=%uB\n",
                        ds->name.c_str(), ds->label.c_str(), msg.size);
        } else {
            std::printf("[sub-dc] msg from=%s label=%s text=%s\n",
                        ds->name.c_str(), ds->label.c_str(), payload.c_str());
        }
        std::fflush(stdout);
        OnDataMessageCallback cb;
        {
            std::lock_guard<std::mutex> lk(mu_);
            cb = on_data_message_;
        }
        if (cb) {
            cb(ds->name, ds->label, payload, msg.binary);
        }
    });
    dc->SetOnClose([ds]() {
        std::fprintf(stderr, "[sub-dc] closed from=%s label=%s sid=%u\n",
                     ds->name.c_str(), ds->label.c_str(),
                     static_cast<unsigned>(ds->stream_id));
    });

    {
        std::lock_guard<std::mutex> lk(mu_);
        data_sessions_[rdp.data_producer_id] = ds;
    }

    if (!res.sdp_offer.empty()) {
        auto req = xrtc_json::CreateObject();
        cJSON_AddStringToObject(req.get(), "sessionId", res.session_id.c_str());
        cJSON_AddStringToObject(req.get(), "sdpAnswer", sdp_answer.c_str());
        if (!sig_.Request("subscribeAnswer", xrtc_json::Print(req.get()), nullptr, &err, 30000)) {
            std::fprintf(stderr, "[sub-dc] subscribeAnswer failed: %s\n", err.c_str());
            DropDataSession(rdp.data_producer_id, false);
            return false;
        }
    }

    std::fprintf(stderr, "[sub-dc] subscribed dataProducer=%s name=%s label=%s sid=%u sdp=%s\n",
                 rdp.data_producer_id.c_str(), rdp.name.c_str(), res.label.c_str(),
                 static_cast<unsigned>(res.stream_id),
                 res.sdp_offer.empty() ? "no" : "yes");
    return true;
}

void SubscriberManager::OnRemoteTrack(
    const std::string& mid,
    std::shared_ptr<xrtc::RtpTransceiver> transceiver) {
    std::shared_ptr<ProducerSession> session;
    {
        std::lock_guard<std::mutex> lk(mu_);
        const auto it = sessions_by_mid_.find(mid);
        if (it != sessions_by_mid_.end()) {
            session = it->second;
        }
    }
    if (!session || !transceiver || !transceiver->RemoteTrack()) {
        return;
    }
    transceiver->RemoteTrack()->SetOnFrame(
        [this, session](const xrtc::Frame& f) {
            session->frames.fetch_add(1, std::memory_order_relaxed);
            session->bytes.fetch_add(f.size, std::memory_order_relaxed);
            if (!grid_) return;
            if (f.kind == xrtc::MediaTrackKind::kVideo) {
                grid_->PushVideoFrame(session->peer_id, f.data, f.size,
                                      static_cast<std::int64_t>(f.timestamp));
            } else {
                grid_->PushAudioFrame(session->peer_id, f.data, f.size,
                                      static_cast<std::int64_t>(f.timestamp));
            }
        });
}

bool SubscriberManager::StartSession(const RemoteProducer& rp) {
    std::lock_guard<std::mutex> op_lk(receive_op_mu_);
    std::string err;
    std::string stream_type;
    {
        std::lock_guard<std::mutex> lk(mu_);
        stream_type = stream_type_;
        const auto it = member_stream_type_.find(rp.name);
        if (it != member_stream_type_.end()) {
            stream_type = it->second;
        }
    }
    auto sub_req = xrtc_json::CreateObject();
    cJSON_AddStringToObject(sub_req.get(), "producerId", rp.producer_id.c_str());
    if (rp.kind == "video") {
        cJSON_AddStringToObject(sub_req.get(), "streamType", stream_type.c_str());
    }
    const std::string sub_json = xrtc_json::Print(sub_req.get());
    std::string sub_resp;
    bool subscribed = false;
    for (int attempt = 0; attempt < 20 && !subscribed; ++attempt) {
        if (sig_.Request("subscribe", sub_json, &sub_resp, &err, 30000)) {
            subscribed = true;
            break;
        }
        if (err.find("another subscription is being negotiated") == std::string::npos) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (!subscribed) {
        std::fprintf(stderr, "[sub] subscribe failed for %s: %s\n",
                     rp.producer_id.c_str(), err.c_str());
        return false;
    }

    std::string session_id, sdp_offer, mid;
    auto sub_doc = xrtc_json::Parse(sub_resp);
    if (sub_doc && cJSON_IsObject(sub_doc.get())) {
        xrtc_json::GetString(sub_doc.get(), "sessionId", &session_id);
        xrtc_json::GetString(sub_doc.get(), "sdpOffer", &sdp_offer);
        xrtc_json::GetString(sub_doc.get(), "mid", &mid);
    }
    if (session_id.empty() || sdp_offer.empty() || mid.empty()) {
        std::fprintf(stderr, "[sub] subscribe response missing fields\n");
        return false;
    }

    auto session = std::make_shared<ProducerSession>();
    session->producer_id = rp.producer_id;
    session->peer_id = rp.peer_id;
    session->kind = rp.kind;
    session->mid = mid;
    MaybeAddGridSource(rp);
    {
        std::lock_guard<std::mutex> lk(mu_);
        sessions_[rp.producer_id] = session;
        sessions_by_mid_[mid] = session;
    }
    auto fail = [&] {
        DropSession(rp.producer_id);
        return false;
    };

    EnsureReceiveSessionLocked();
    std::string sdp_answer;
    if (!receive_session_->SetRemoteOfferAndCreateAnswer(sdp_offer, &sdp_answer, &err)) {
        std::fprintf(stderr, "[sub] answer failed: %s\n", err.c_str());
        return fail();
    }
    auto ans_req = xrtc_json::CreateObject();
    cJSON_AddStringToObject(ans_req.get(), "sessionId", session_id.c_str());
    cJSON_AddStringToObject(ans_req.get(), "sdpAnswer", sdp_answer.c_str());
    std::string ans_resp;
    if (!sig_.Request("subscribeAnswer", xrtc_json::Print(ans_req.get()), &ans_resp, &err, 30000)) {
        std::fprintf(stderr, "[sub] subscribeAnswer failed: %s\n", err.c_str());
        return fail();
    }
    auto answer_doc = xrtc_json::Parse(ans_resp);
    if (!answer_doc ||
        !xrtc_json::GetString(answer_doc.get(), "consumerId", &session->consumer_id)) {
        std::fprintf(stderr, "[sub] subscribeAnswer missing consumerId\n");
        return fail();
    }
    std::fprintf(stderr, "[sub] subscribed %s producer=%s name=%s mid=%s\n",
                rp.kind.c_str(), rp.producer_id.c_str(), rp.name.c_str(), mid.c_str());
    return true;
}

}  // namespace ms
