#ifndef XRTC_RTC_NACK_PACKET_HISTORY_H_
#define XRTC_RTC_NACK_PACKET_HISTORY_H_

#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

#include "rtc/rtp/rtp_packet.h"

namespace xrtc {

/// @brief 发送侧 RTP NACK 重传历史。
/// @details 保存远小于 32768 包的有序窗口，使用回绕安全的序号比较查找，按容量
/// 和最大存活时间淘汰；所有公共操作均线程安全。
class PacketHistory {
 public:
    /// @brief 创建历史；max_age_ms 限制低码率流的缓存存活期。
    explicit PacketHistory(std::uint32_t capacity, std::uint64_t max_age_ms = 1000);
    ~PacketHistory() = default;

    PacketHistory(const PacketHistory&) = delete;
    PacketHistory& operator=(const PacketHistory&) = delete;

    /// @brief 深拷贝已成功交给 ICE 的原始 RTP 包。
    bool Store(const RtpPacket& packet);

    /// @brief 直接接管已持有 wire 缓冲的 RTP 包（零拷贝快路径）。
    bool Store(std::shared_ptr<RtpPacket> packet);

    /// @brief 查询 NACK 序号并按请求顺序返回仍在窗口内的包。
    bool Lookup(const std::uint16_t* seq_list, std::uint32_t seq_count,
                std::vector<std::shared_ptr<RtpPacket>>* out_packets,
                std::uint32_t* out_miss_count = nullptr);

    std::size_t Size() const;

 private:
    struct Entry {
        std::shared_ptr<RtpPacket> pkt;
        std::int64_t insert_ms = 0;
    };

    static std::uint16_t SeqOf(const Entry& entry) {
        return entry.pkt->Header().sequence_number;
    }
    // 先做范围检查，确保 lower_bound 的 key 与 deque 处于同一半序空间。
    static bool IsWithinWindow(std::uint16_t seq, std::uint16_t first,
                               std::uint16_t last) {
        return !IsNewerRtpSequenceNumber(first, seq) &&
               !IsNewerRtpSequenceNumber(seq, last);
    }
    // 更新缓存可用窗口：队首超过时长或条数上限时持续淘汰。
    void UpdateWindow(std::int64_t now_ms);

    const std::uint32_t capacity_;
    const std::uint64_t max_age_ms_;
    mutable std::mutex mu_;
    std::deque<Entry> entries_;  // front 最老，back 最新；seq 按 RFC 1982 有序。
};

}  // namespace xrtc

#endif  // XRTC_RTC_NACK_PACKET_HISTORY_H_
