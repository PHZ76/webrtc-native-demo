// DataChannelManager 实现（职责与线程模型见 data_channel_manager.h）。
//
// 本文件全部逻辑自 PeerConnectionImpl 搬移，行为保持不变：
//   EnsureStarted        ← EnsureSctpStarted
//   StartAsync           ← StartSctpAsync
//   OnSctpPacket         ← ProcessSctpPacketAsync
//   OpenPendingChannels  ← OpenPendingDataChannels
//   SetLocalIsDtlsClient ← ApplyDtlsRoleToDataChannelIds

#include "rtc/data/data_channel_manager.h"

#include <chrono>
#include <utility>

#include "net/logger.h"
#include "net/task_queue.h"
#include "net/timer_queue.h"

namespace xrtc {

DataChannelManager::DataChannelManager(TimerQueue* rtc_queue, TaskQueue* user_queue)
    : external_rtc_queue_(rtc_queue),
      external_user_queue_(user_queue),
      sctp_(std::make_shared<SctpSession>()) {
    alive_->self = this;
    sctp_->SetOnDataChannelOpen(
        [this](std::uint16_t sid, const std::string& label, bool ordered) {
        OnRemoteChannelOpen(sid, label, ordered);
    });
    sctp_->SetOnDataChannelAck(
        [this](std::uint16_t sid) { OnLocalChannelAck(sid); });
    sctp_->SetOnStreamReset(
        [this](std::uint16_t sid) { OnRemoteStreamReset(sid); });
    sctp_->SetOnAssociationUp([this]() { OnAssociationUp(); });
    // SCTP 关联丢失（超长中断超过心跳/重传阈值）：把全部通道显式标记 Closed，
    // 与 Close() 的用户态通知路径一致，但保留 SCTP 对象（不主动 shutdown）。
    sctp_->SetOnAssociationDown([this]() { OnAssociationDown(); });
    sctp_->SetOnMessage(
        [this](std::uint16_t sid, bool binary,
            const std::uint8_t* data, std::uint32_t len) {
        OnMessage(sid, binary, data, len);
    });
}

void DataChannelManager::PostToUserQueue(std::function<void()> fn) {
    if (!fn) return;
    if (external_user_queue_ != nullptr) {
        external_user_queue_->Post(std::move(fn));
    } else {
        fn();  // 同步降级：未注入 user_queue 时直接在当前线程执行
    }
}

DataChannelManager::~DataChannelManager() {
    Close();
}

void DataChannelManager::SetOnDataChannel(
    std::function<void(std::shared_ptr<DataChannel>)> cb) {
    std::lock_guard<std::mutex> lk(mu_);
    on_data_channel_ = std::move(cb);
}

void DataChannelManager::PostEnsureStarted() {
    if (external_rtc_queue_ == nullptr) return;
    auto alive = alive_;
    external_rtc_queue_->AddTimer(
        std::chrono::milliseconds(0), std::chrono::milliseconds(0),
        [alive]() {
            std::lock_guard<std::recursive_mutex> lk(alive->mu);
            if (alive->self != nullptr) {
                alive->self->EnsureStarted();
            }
        });
}

void DataChannelManager::PostResetStream(std::uint16_t sid) {
    if (external_rtc_queue_ == nullptr) return;
    auto alive = alive_;
    external_rtc_queue_->AddTimer(
        std::chrono::milliseconds(0), std::chrono::milliseconds(0),
        [alive, sid]() {
        std::lock_guard<std::recursive_mutex> alive_lk(alive->mu);
        DataChannelManager* self = alive->self;
        if (self == nullptr) return;
        std::shared_ptr<SctpSession> sctp;
        {
            std::lock_guard<std::mutex> lk(self->mu_);
            if (self->closed_ || !self->ready_ || !self->association_up_) return;
            sctp = self->sctp_;
        }
        if (sctp != nullptr) {
            sctp->ResetStream(sid);
        }
    });
}

void DataChannelManager::WireChannelCallbacks(
    const std::shared_ptr<DataChannelImpl>& channel) {
    if (!channel) return;
    std::weak_ptr<SctpSession> weak_sctp = sctp_;
    channel->SetPacketSendCallback(
        [weak_sctp](std::uint16_t stream_id, bool binary, bool ordered,
                    const std::uint8_t* data, std::uint32_t len) {
        auto sctp = weak_sctp.lock();
        return sctp != nullptr &&
               sctp->SendDataMessage(stream_id, binary, ordered, data, len);
    });
    std::weak_ptr<DataChannelImpl> weak = channel;
    auto alive = alive_;
    channel->SetCloseCallback([alive, weak](std::uint16_t sid) {
        std::lock_guard<std::recursive_mutex> alive_lk(alive->mu);
        if (alive->self != nullptr) {
            alive->self->OnChannelLocalClose(sid, weak.lock());
        } else if (auto ch = weak.lock()) {
            ch->MarkClosed();
        }
    });
}

std::shared_ptr<DataChannel> DataChannelManager::CreateChannel(
    const std::string& label, const DataChannelInit& init) {
    std::shared_ptr<DataChannelImpl> channel;
    bool ready = false;
    bool need_start = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (closed_) {
            return nullptr;
        }
        registry_.EnsureIdBase(local_is_dtls_client_);
        channel = registry_.CreateLocal(label, init);
        if (channel == nullptr) {
            return nullptr;  // negotiated SID 已被占用
        }
        want_ = true;
        ready = ready_;
        // L1：DTLS 已连通（outbound_ 就绪）后再建 DC，需立即投递 SCTP 启动。
        need_start = !ready_ && static_cast<bool>(outbound_);
    }
    WireChannelCallbacks(channel);
    if (need_start) {
        PostEnsureStarted();
    } else if (ready) {
        OpenPendingChannels();
    }
    return channel;
}

void DataChannelManager::SetWantDataChannel() {
    bool need_start = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        want_ = true;
        // L1：重协商收到远端 m=application 时 DTLS 可能早已连通，补启 SCTP。
        need_start = !ready_ && !closed_ && static_cast<bool>(outbound_);
    }
    if (need_start) {
        PostEnsureStarted();
    }
}

bool DataChannelManager::WantDataChannel() const {
    std::lock_guard<std::mutex> lk(mu_);
    return want_;
}

void DataChannelManager::SetLocalIsDtlsClient(bool is_client) {
    std::lock_guard<std::mutex> lk(mu_);
    local_is_dtls_client_ = is_client;
    // SCTP 已启动后不再重排（奇偶已随首条流固定）。
    if (ready_ || registry_.Empty()) return;
    registry_.ReassignAutoIds(is_client);
}

void DataChannelManager::StartAsync(SctpSession::OutboundFn outbound) {
    if (external_rtc_queue_ == nullptr || !outbound) return;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (closed_) return;
        outbound_ = std::move(outbound);
    }
    // usrsctp_init/connect 可能同步触发内部回调，不能在 ICE IO 的
    // UDP 读回调线程执行。否则该线程在 DTLS 刚完成后被阻塞，后续
    // STUN consent、SRTP 和 ICE 定时器全部停摆，Chrome 约 5 秒后断线。
    PostEnsureStarted();
}

void DataChannelManager::EnsureStarted() {
    SctpSession::OutboundFn outbound;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!want_ || ready_ || closed_ || sctp_ == nullptr || !outbound_) {
            return;
        }
        registry_.EnsureIdBase(local_is_dtls_client_);
        outbound = outbound_;
    }
    if (!sctp_->Init(std::move(outbound))) {
        XRTC_LOGW("data: sctp init failed");
        return;
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (closed_) return;
        ready_ = true;
    }
    OpenPendingChannels();
}

// usrsctp_conninput 会同步触发 OutboundPacket → DTLS 写回，不能在
// ICE IO 的 UDP 读回调线程上执行，否则卡住 ICE 线程，导致
// STUN consent / SRTP / ICE 定时器停摆（Chrome 约 5s 后 disconnected/failed）。
// 与 StartAsync 一致，投递到 TimerQueue 线程执行。
void DataChannelManager::OnSctpPacket(const std::uint8_t* data, std::uint32_t len) {
    if (external_rtc_queue_ == nullptr || data == nullptr || len == 0) return;
    std::vector<std::uint8_t> copy(data, data + len);
    auto alive = alive_;
    external_rtc_queue_->AddTimer(
        std::chrono::milliseconds(0), std::chrono::milliseconds(0),
        [alive, copy = std::move(copy)]() {
        std::shared_ptr<SctpSession> sctp;
        {
            std::lock_guard<std::recursive_mutex> alive_lk(alive->mu);
            if (alive->self == nullptr) return;
            std::lock_guard<std::mutex> lk(alive->self->mu_);
            if (alive->self->closed_) return;
            sctp = alive->self->sctp_;
        }
        // 锁外喂包：usrsctp_conninput 会同步触发 OnAssociationUp / DCEP /
        // OnMessage 回调，这些回调需要再次获取 mu_，持锁调用会死锁。
        if (sctp != nullptr) {
            sctp->ProcessPacket(copy.data(),
                static_cast<std::uint32_t>(copy.size()));
        }
    });
}

void DataChannelManager::OnAssociationUp() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        association_up_ = true;
    }
    OpenPendingChannels();
}

void DataChannelManager::OnAssociationDown() {
    std::vector<std::shared_ptr<DataChannelImpl>> channels;
    {
        std::lock_guard<std::mutex> lk(mu_);
        association_up_ = false;
        // 关联已丢失：重置各通道 DCEP OPEN 发送标记并收集通道，使未来关联
        // 重建后 OpenPendingChannels 能重新开通，同时本轮先上抛 Closed。
        registry_.ForEachMut(
            [&channels](std::uint16_t /*sid*/,
                const std::shared_ptr<DataChannelImpl>& dc,
                DataChannelRegistry::Options& option) {
                if (!dc) return;
                // 重置 DCEP OPEN 标记，使未来关联重建后可重新开通该通道。
                option.dcep_open_sent = false;
                channels.push_back(dc);
            });
    }
    XRTC_LOGW("dcm: SCTP association down, closing %zu data channel(s)",
              channels.size());
    // 用户回调经 PostToUserQueue 投递到 external_user_queue_，与既有 MarkClosed 路径一致。
    for (const auto& channel : channels) {
        PostToUserQueue([channel]() { channel->MarkClosed(); });
    }
}

void DataChannelManager::OpenPendingChannels() {
    struct PendingChannel {
        std::uint16_t sid;
        std::shared_ptr<DataChannelImpl> channel;
        bool ordered;
    };
    std::vector<PendingChannel> opens;
    std::vector<std::shared_ptr<DataChannelImpl>> negotiated;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!ready_ || !association_up_) return;
        registry_.ForEachMut(
            [&negotiated, &opens](std::uint16_t sid,
                const std::shared_ptr<DataChannelImpl>& channel,
                DataChannelRegistry::Options& option) {
            if (!channel) return;
            if (option.negotiated) {
                negotiated.push_back(channel);
            } else if (!option.dcep_open_sent) {
                option.dcep_open_sent = true;
                opens.push_back(PendingChannel{sid, channel, option.ordered});
            }
        });
    }
    for (const auto& channel : negotiated) {
        PostToUserQueue([channel]() { channel->MarkOpen(); });
    }
    for (const auto& pending : opens) {
        if (sctp_ == nullptr ||
            !sctp_->SendDcep(pending.sid, pending.channel->Label(), pending.ordered)) {
            std::lock_guard<std::mutex> lk(mu_);
            registry_.ClearDcepOpenSent(pending.sid);
        }
    }
}

void DataChannelManager::OnChannelLocalClose(
    std::uint16_t sid, const std::shared_ptr<DataChannelImpl>& channel) {
    bool send_reset = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        registry_.Remove(sid, channel.get());
        send_reset = ready_ && association_up_ && !closed_;
    }
    if (send_reset) {
        PostResetStream(sid);
    }
    if (channel) {
        PostToUserQueue([channel]() { channel->MarkClosed(); });
    }
}

void DataChannelManager::OnRemoteStreamReset(std::uint16_t sid) {
    std::shared_ptr<DataChannelImpl> channel;
    bool send_reset = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        channel = registry_.Remove(sid);
        // 仅当该流确实在本地注册表中（非本端先 Close 后迟到的回显）时，
        // 补发对称出向 stream reset，使双方 SSN 均归零以便同 sid 安全复用。
        send_reset = (channel != nullptr) && ready_ && association_up_ && !closed_;
    }
    if (channel) {
        channel->DetachManager();
        PostToUserQueue([channel]() { channel->MarkClosed(); });
    }
    if (send_reset) {
        PostResetStream(sid);
    }
}

void DataChannelManager::OnRemoteChannelOpen(std::uint16_t sid,
                                             const std::string& label,
                                             bool ordered) {
    std::shared_ptr<DataChannelImpl> channel;
    std::function<void(std::shared_ptr<DataChannel>)> cb;
    bool notify_new_channel = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        const auto [ch, created] = registry_.GetOrCreateRemote(sid, label, ordered);
        channel = ch;
        notify_new_channel = created;
        if (created) {
            WireChannelCallbacks(channel);
            cb = on_data_channel_;
        }
    }
    if (channel) {
        PostToUserQueue([channel]() { channel->MarkOpen(); });
        if (notify_new_channel && cb) {
            PostToUserQueue([cb = std::move(cb), channel]() { cb(channel); });
        }
    }
}

void DataChannelManager::OnLocalChannelAck(std::uint16_t sid) {
    std::shared_ptr<DataChannelImpl> channel;
    {
        std::lock_guard<std::mutex> lk(mu_);
        channel = registry_.Find(sid);
    }
    if (channel) {
        PostToUserQueue([channel]() { channel->MarkOpen(); });
    }
}

void DataChannelManager::OnMessage(std::uint16_t sid,
    bool binary,
    const std::uint8_t* data,
    std::uint32_t len) {
    std::shared_ptr<DataChannelImpl> channel;
    {
        std::lock_guard<std::mutex> lk(mu_);
        channel = registry_.Find(sid);
        if (!channel) {
            return;
        }
    }
    std::vector<std::uint8_t> copy;
    if (len > 0 && data != nullptr) {
        copy.assign(data, data + len);
    }
    PostToUserQueue([channel, copy = std::move(copy), binary]() {
        channel->DeliverMessage(
            copy.data(),
            static_cast<std::uint32_t>(copy.size()),
            binary);
    });
}

void DataChannelManager::AppendStats(std::vector<RtcStats>* out,
    std::uint64_t timestamp_ms) const {
    if (out == nullptr) return;
    std::lock_guard<std::mutex> lk(mu_);
    registry_.ForEach(
        [out, timestamp_ms](std::uint16_t,
            const std::shared_ptr<DataChannelImpl>& dc,
            const DataChannelRegistry::Options&) {
        if (!dc) return;
        RtcStats s;
        s.type = RtcStatsType::kDataChannel;
        s.id = std::string("data-channel-") + std::to_string(dc->Id());
        s.timestamp_ms = timestamp_ms;
        s.bytes_sent = dc->BytesSent();
        s.bytes_received = dc->BytesReceived();
        s.packets_sent = dc->MessagesSent();
        s.packets_received = dc->MessagesReceived();
        s.data_channel_state = dc->State();
        out->push_back(s);
    });
}

void DataChannelManager::Close() {
    if (alive_) {
        std::lock_guard<std::recursive_mutex> alive_lk(alive_->mu);
        alive_->self = nullptr;
    }
    std::shared_ptr<SctpSession> sctp;
    std::vector<std::shared_ptr<DataChannelImpl>> channels;
    {
        std::lock_guard<std::mutex> lk(mu_);
        closed_ = true;
        ready_ = false;
        association_up_ = false;
        outbound_ = nullptr;
        sctp = sctp_;
        registry_.ForEach(
            [&channels](std::uint16_t, const std::shared_ptr<DataChannelImpl>& dc,
                const DataChannelRegistry::Options&) {
            if (dc) channels.push_back(dc);
        });
        registry_.Clear();
    }
    for (const auto& channel : channels) {
        channel->DetachManager();
    }
    // 锁外关闭：usrsctp_close 可能同步触发通知回调，避免持 mu_ 重入。
    if (sctp != nullptr) {
        sctp->Close();
    }
    for (const auto& channel : channels) {
        PostToUserQueue([channel]() { channel->MarkClosed(); });
    }
}

}  // namespace xrtc
