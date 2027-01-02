// RTP 重传历史实现。
//
// 缓存维护发送顺序而非按完整 16 位序号建表：窗口小于半个序号空间时，RFC 1982
// 回绕比较能够可靠地限定二分查找范围。保存的是深拷贝 wire 包，原发送缓冲可立即复用。

#include "rtc/nack/packet_history.h"

#include <algorithm>

#include "net/time_utils.h"

namespace xrtc {

PacketHistory::PacketHistory(std::uint32_t capacity, std::uint64_t max_age_ms)
    : capacity_(capacity == 0 ? 1 : std::min<std::uint32_t>(capacity, 16384)),
      max_age_ms_(max_age_ms) {}

void PacketHistory::UpdateWindow(std::int64_t now_ms) {
    while (!entries_.empty() &&
           (entries_.size() > capacity_ ||
            (max_age_ms_ != 0 && now_ms - entries_.front().insert_ms >
                                   static_cast<std::int64_t>(max_age_ms_)))) {
        entries_.pop_front();
    }
}

bool PacketHistory::Store(const RtpPacket& packet) {
    if (packet.RawPacket().empty()) return false;
    auto copy = std::make_shared<RtpPacket>();
    if (!copy->TakeRawPacket(packet.RawPacket())) return false;
    return Store(std::move(copy));
}

bool PacketHistory::Store(std::shared_ptr<RtpPacket> packet) {
    if (!packet || packet->RawPacket().empty()) return false;
    const auto now_ms = static_cast<std::int64_t>(NowUptimeMs());

    std::lock_guard<std::mutex> lock(mu_);
    // 正常路径 sequence 严格递增。若底层发送失败后调用方复用 sequence，替换
    // 尾部同序号条目，避免破坏二分前提。
    if (!entries_.empty() && SeqOf(entries_.back()) == packet->Header().sequence_number) {
        entries_.back() = Entry{std::move(packet), now_ms};
    } else {
        entries_.push_back(Entry{std::move(packet), now_ms});
    }
    UpdateWindow(now_ms);
    return true;
}

bool PacketHistory::Lookup(
        const std::uint16_t* seq_list, std::uint32_t seq_count,
        std::vector<std::shared_ptr<RtpPacket>>* out_packets,
        std::uint32_t* out_miss_count) {
    if (seq_list == nullptr || out_packets == nullptr) return false;
    if (out_miss_count != nullptr) *out_miss_count = 0;
    std::lock_guard<std::mutex> lock(mu_);
    const auto now_ms = static_cast<std::int64_t>(NowUptimeMs());
    UpdateWindow(now_ms);
    if (entries_.empty()) {
        if (out_miss_count != nullptr) *out_miss_count = seq_count;
        return true;
    }
    const auto first = SeqOf(entries_.front());
    const auto last = SeqOf(entries_.back());
    for (std::uint32_t i = 0; i < seq_count; ++i) {
        const auto seq = seq_list[i];
        if (!IsWithinWindow(seq, first, last)) {
            if (out_miss_count != nullptr) ++*out_miss_count;
            continue;
        }
        const auto it = std::lower_bound(entries_.begin(), entries_.end(), seq,
            [](const Entry& entry, std::uint16_t value) {
                return IsNewerRtpSequenceNumber(value, SeqOf(entry));
            });
        if (it == entries_.end() || SeqOf(*it) != seq) {
            if (out_miss_count != nullptr) ++*out_miss_count;
            continue;
        }
        out_packets->push_back(it->pkt);
    }
    return true;
}

std::size_t PacketHistory::Size() const {
    std::lock_guard<std::mutex> lock(mu_);
    return entries_.size();
}

}  // namespace xrtc
