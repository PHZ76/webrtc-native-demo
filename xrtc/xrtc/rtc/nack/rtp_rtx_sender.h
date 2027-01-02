#ifndef XRTC_RTC_NACK_RTP_RTX_SENDER_H_
#define XRTC_RTC_NACK_RTP_RTX_SENDER_H_

#include <cstdint>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

#include "rtc/nack/packet_history.h"
#include "rtc/xrtc_api.h"

namespace xrtc {

class RtpPacket;

/// @brief 重传器构造后不变的配置快照，由发送流在装配时传入。
struct RtxConfig {
    bool rtx_enabled = false;        ///< 已协商 RTX（rtx_ssrc 与 rtx_payload_type 非 0）
    std::uint32_t rtx_ssrc = 0;
    int rtx_payload_type = 0;
    int twcc_ext_id = 0;             ///< 0 表示未协商 TWCC 扩展
    MediaTrackKind kind = MediaTrackKind::kVideo;
};

/// @brief 管理发送历史，并响应远端 NACK。
/// @details 已协商 RTX 时按 RTX 规则重写 SSRC/PT 重发；音频未协商 RTX 时原样
/// 重发原始 RTP（同明文同 IV 密文一致）。视频未协商 RTX 时忽略 NACK，避免对
/// 同一 SSRC/序号的 RTP 重复 SRTP 保护而破坏发送端索引与接收端重放保护语义。
/// 重传无发送队列与定时器（嵌入式内存友好）：NACK 命中即在调用线程同步发出，
/// 带宽由令牌桶限制，预算不足的包直接丢弃计入 Throttled。
/// 与 RtpSender 解耦：配置经 RtxConfig 快照注入，序号生成经回调注入。
class RtpRtxSender {
 public:
    using SendPacketFn =
        std::function<bool(const std::uint8_t* data, std::uint32_t len)>;

    RtpRtxSender(RtxConfig config, SendPacketFn send_packet,
                     std::function<std::uint16_t()> next_rtx_sequence,
                     std::function<std::uint16_t()> next_twcc_sequence);
    ~RtpRtxSender() = default;

    RtpRtxSender(const RtpRtxSender&) = delete;
    RtpRtxSender& operator=(const RtpRtxSender&) = delete;

    /// @brief 处理已展开的 NACK 序号列表并返回实际重发数。
    std::uint32_t HandleNack(const std::vector<std::uint16_t>& seqs);
    /// @brief 记录一条已被下层成功接收的原始 RTP 包。
    /// @note 缓存深拷贝数据；发送失败的包不得调用此函数。
    void RecordSentPacket(const RtpPacket& packet);
    /// @brief 接管已持有 wire 缓冲的原始 RTP 包（零拷贝，避免二次深拷贝）。
    void RecordSentPacket(std::shared_ptr<RtpPacket> packet);
    /// @brief RTX 重传包发出时的回调（twcc_seq 为重打的新序号）。
    /// @details GCC 拥塞控制需要感知所有携带 transport-wide 序号的发送，
    /// 否则对端 TWCC 反馈引用未知序号会被当作丢包。
    void SetOnPacketSent(
        std::function<void(std::uint16_t twcc_seq, std::uint32_t bytes)> fn) {
        on_packet_sent_ = std::move(fn);
    }
    /// @brief 运行时同步协商后的 RTX/TWCC 配置快照。
    void UpdateConfig(const RtxConfig& config);
    std::uint64_t PacketsSent() const { return packets_sent_.load(); }
    std::uint64_t CacheMisses() const { return cache_misses_.load(); }
    std::uint64_t Throttled() const { return throttled_.load(); }
    /// @brief 运行时调整重传令牌桶速率上限（bps）。
    void SetBitrateCap(std::uint64_t bps) {
        bitrate_bps_.store(bps, std::memory_order_relaxed);
    }

 private:
    /// @brief 令牌桶消费；容量为一秒预算，按经过时间 refill。
    /// 预算不足返回 false（重传类流量允许丢，不允许堵）。
    bool ConsumeBudget(std::uint32_t bytes);

    mutable std::mutex config_mu_;
    RtxConfig     config_;
    SendPacketFn  send_packet_;
    PacketHistory history_;
    std::function<std::uint16_t()> next_rtx_sequence_;
    std::function<std::uint16_t()> next_twcc_sequence_;
    std::function<void(std::uint16_t twcc_seq, std::uint32_t bytes)>
        on_packet_sent_;

    // 令牌桶（budget_mu_ 保护）：重传带宽上限，避免突发挤占实时媒体。
    std::atomic<std::uint64_t> bitrate_bps_;
    std::mutex budget_mu_;
    std::uint64_t budget_last_refill_ms_ = 0;
    std::int64_t budget_bytes_ = 0;

    std::atomic<std::uint64_t> packets_sent_{0};
    std::atomic<std::uint64_t> cache_misses_{0};
    std::atomic<std::uint64_t> throttled_{0};
};

}  // namespace xrtc

#endif  // XRTC_RTC_NACK_RTP_RTX_SENDER_H_
