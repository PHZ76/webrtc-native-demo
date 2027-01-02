// DataChannel registry 实现。
//
// 自动 stream ID 的偶奇由最终 DTLS 角色决定；在协商完成前创建的通道会在 SCTP
// 启动前重新分配，以避免违反 RFC 8832 的 client/server ID 空间划分。

#include "rtc/data/data_channel_registry.h"

namespace xrtc {

void DataChannelRegistry::EnsureIdBase(bool local_is_dtls_client) {
    if (!id_initialized_) {
        // RFC 8832: the DTLS client owns even stream ids; the server odd.
        next_id_ = local_is_dtls_client ? 0u : 1u;
        id_initialized_ = true;
    }
}

std::shared_ptr<DataChannelImpl> DataChannelRegistry::CreateLocal(
    const std::string& label, const DataChannelInit& init) {
    std::uint16_t sid;
    if (init.negotiated) {
        // RFC 8832 negotiated 通道由双方约定 SID；重复 SID 会静默覆盖旧通道，
        // 使其永远收不到 ACK/消息/关闭管理，必须拒绝。
        if (entries_.contains(init.id)) {
            return nullptr;
        }
        sid = init.id;
    } else {
        // 跳过已被 negotiated 通道占用的 SID。
        while (entries_.contains(next_id_)) {
            next_id_ = static_cast<std::uint16_t>(next_id_ + 2u);
        }
        sid = next_id_;
        next_id_ = static_cast<std::uint16_t>(next_id_ + 2u);
    }
    auto channel = DataChannelImpl::Create(label, sid, init.ordered);
    entries_[sid] = Entry{channel,
        Options{init.ordered, init.negotiated, !init.negotiated, false}};
    return channel;
}

std::pair<std::shared_ptr<DataChannelImpl>, bool>
DataChannelRegistry::GetOrCreateRemote(std::uint16_t sid,
                                       const std::string& label,
                                       bool ordered) {
    const auto it = entries_.find(sid);
    if (it != entries_.end()) {
        return {it->second.channel, false};
    }
    auto channel = DataChannelImpl::Create(label, sid, ordered);
    entries_[sid] = Entry{channel, Options{ordered, false, false, true}};
    return {channel, true};
}

std::shared_ptr<DataChannelImpl> DataChannelRegistry::Find(std::uint16_t sid) const {
    const auto it = entries_.find(sid);
    return it != entries_.end() ? it->second.channel : nullptr;
}

std::shared_ptr<DataChannelImpl> DataChannelRegistry::Remove(
    std::uint16_t sid, const DataChannelImpl* expected) {
    const auto it = entries_.find(sid);
    if (it == entries_.end()) {
        return nullptr;
    }
    if (expected != nullptr && it->second.channel.get() != expected) {
        return nullptr;
    }
    auto channel = std::move(it->second.channel);
    entries_.erase(it);
    return channel;
}

void DataChannelRegistry::ReassignAutoIds(bool local_is_dtls_client) {
    std::uint16_t next = local_is_dtls_client ? 0u : 1u;
    std::unordered_map<std::uint16_t, Entry> reassigned;
    for (const auto& kv : entries_) {
        if (!kv.second.channel) continue;
        Entry entry = kv.second;
        std::uint16_t sid = kv.first;
        if (entry.options.auto_id) {
            while (reassigned.contains(next) || entries_.contains(next)) {
                next = static_cast<std::uint16_t>(next + 2u);
            }
            sid = next;
            next = static_cast<std::uint16_t>(next + 2u);
            entry.channel->SetIdForTransport(sid);
        }
        reassigned[sid] = std::move(entry);
    }
    entries_.swap(reassigned);
    next_id_ = next;
    id_initialized_ = true;
}

void DataChannelRegistry::ForEach(const std::function<
    void(std::uint16_t, const std::shared_ptr<DataChannelImpl>&, const Options&)>& fn) const {
    for (const auto& kv : entries_) {
        fn(kv.first, kv.second.channel, kv.second.options);
    }
}

void DataChannelRegistry::ForEachMut(const std::function<
    void(std::uint16_t, const std::shared_ptr<DataChannelImpl>&, Options&)>& fn) {
    for (auto& kv : entries_) {
        fn(kv.first, kv.second.channel, kv.second.options);
    }
}

void DataChannelRegistry::ClearDcepOpenSent(std::uint16_t sid) {
    const auto it = entries_.find(sid);
    if (it != entries_.end()) {
        it->second.options.dcep_open_sent = false;
    }
}

}  // namespace xrtc
