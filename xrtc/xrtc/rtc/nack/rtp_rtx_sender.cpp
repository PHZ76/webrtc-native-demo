// NACK 重传实现。
//
// 一次 NACK 可请求很多包；实现先从历史批量查找，做重试/退避节流并构造待发
// 字节（RTX 可用时重写 SSRC/PT 并在载荷前插入 OSN；音频未协商 RTX 时回退
// 为原 RTP 重发），然后在调用线程立即发送。无发送队列与定时器（嵌入式内存
// 友好）：重传带宽由令牌桶限制，预算不足的包直接丢弃计入 throttled_。

#include "rtc/nack/rtp_rtx_sender.h"

#include <cstring>
#include <algorithm>
#include <utility>

#include "net/logger.h"
#include "net/time_utils.h"
#include "rtc/rtp/rtp_packet.h"

namespace xrtc {

namespace {
constexpr std::uint8_t kMaxRetransmitRetries = 10;
constexpr std::uint64_t kAudioRetransmitBackoffMs = 20;
constexpr std::uint64_t kVideoRetransmitBackoffMs = 100;
constexpr std::uint64_t kDefaultRetransmitBitrateBps = 2 * 1024 * 1024;
constexpr std::uint32_t kPacketHistoryCapacity = 1024;
}

RtpRtxSender::RtpRtxSender(
        RtxConfig config, SendPacketFn send_packet,
        std::function<std::uint16_t()> next_rtx_sequence,
        std::function<std::uint16_t()> next_twcc_sequence)
    : config_(config),
      send_packet_(std::move(send_packet)),
      history_(kPacketHistoryCapacity),
      next_rtx_sequence_(std::move(next_rtx_sequence)),
      next_twcc_sequence_(std::move(next_twcc_sequence)),
      bitrate_bps_(kDefaultRetransmitBitrateBps) {}

void RtpRtxSender::UpdateConfig(const RtxConfig& config) {
    std::lock_guard<std::mutex> lk(config_mu_);
    config_ = config;
}

void RtpRtxSender::RecordSentPacket(const RtpPacket& packet) {
    (void)history_.Store(packet);
}

void RtpRtxSender::RecordSentPacket(std::shared_ptr<RtpPacket> packet) {
    (void)history_.Store(std::move(packet));
}

std::uint32_t RtpRtxSender::HandleNack(
        const std::vector<std::uint16_t>& seqs) {
    if (seqs.empty()) {
        return 0;
    }
    RtxConfig cfg;
    {
        std::lock_guard<std::mutex> lk(config_mu_);
        cfg = config_;
    }
    // 视频仅响应已协商 RTX 的 NACK（同序号 SRTP 重加密不是安全的 RTX 替代）；
    // 音频走原始包重传：同明文同 IV 产生相同密文，不破坏 SRTP 索引与重放保护。
    if (!cfg.rtx_enabled && cfg.kind != MediaTrackKind::kAudio) {
        XRTC_LOGD("rtx: ignore NACK because RTX is not negotiated");
        return 0;
    }
    std::vector<std::shared_ptr<RtpPacket>> packets;
    std::uint32_t misses = 0;
    if (!history_.Lookup(seqs.data(),
                         static_cast<std::uint32_t>(seqs.size()),
                         &packets, &misses)) {
        return 0;
    }
    cache_misses_.fetch_add(misses);
    std::uint32_t sent_count = 0;
    for (auto& pkt : packets) {
        const std::uint64_t now_ms = NowUptimeMs();
        const std::uint64_t backoff_ms =
            cfg.kind == MediaTrackKind::kAudio ? kAudioRetransmitBackoffMs
                                               : kVideoRetransmitBackoffMs;
        if (pkt->resent_count >= kMaxRetransmitRetries) {
            continue;
        }
        if (pkt->resent_count > 0 && pkt->resent_at_ms != 0 &&
            now_ms >= pkt->resent_at_ms && now_ms - pkt->resent_at_ms < backoff_ms) {
            continue;
        }
        // 发送前构造好待发字节：RTX 重写或原包拷贝。
        std::vector<std::uint8_t> bytes;
        std::uint16_t rtx_twcc_seq = 0;
        bool has_rtx_twcc = false;
        if (cfg.rtx_enabled) {
            if (cfg.twcc_ext_id != 0) {
                rtx_twcc_seq = next_twcc_sequence_();
                has_rtx_twcc = true;
            }
            auto rtx = ConstructRetransmitRtpPacketFromBytes(
                pkt->RawPacket().data(), static_cast<std::uint32_t>(pkt->RawPacket().size()),
                next_rtx_sequence_(),
                static_cast<std::uint8_t>(cfg.rtx_payload_type),
                cfg.rtx_ssrc,
                static_cast<std::uint8_t>(cfg.twcc_ext_id),
                rtx_twcc_seq);
            if (rtx == nullptr) continue;
            bytes = rtx->RawPacket();
        } else {
            bytes = pkt->RawPacket();
        }
        const std::uint32_t byte_count =
            static_cast<std::uint32_t>(bytes.size());
        // 令牌桶限速：预算不足直接丢弃，不重排不等待（重传允许丢，不允许堵）。
        if (!ConsumeBudget(byte_count)) {
            ++throttled_;
            continue;
        }
        if (send_packet_ == nullptr ||
            !send_packet_(bytes.data(), byte_count)) {
            continue;
        }
        // 真正发出才更新重传时间与次数；RTX 携带新的 transport-wide 序号，须
        // 同样上报拥塞控制形成闭环；音频原包重传沿用旧序号，不重复上报。
        ++packets_sent_;
        pkt->resent_at_ms = now_ms;
        ++pkt->resent_count;
        if (has_rtx_twcc && on_packet_sent_) {
            on_packet_sent_(rtx_twcc_seq, byte_count);
        }
        ++sent_count;
    }
    return sent_count;
}

bool RtpRtxSender::ConsumeBudget(std::uint32_t bytes) {
    const auto now = NowUptimeMs();
    const auto rate = bitrate_bps_.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(budget_mu_);
    if (budget_last_refill_ms_ == 0) {
        budget_last_refill_ms_ = now;
        budget_bytes_ = static_cast<std::int64_t>(rate / 8);
    }
    const auto elapsed = now - budget_last_refill_ms_;
    budget_last_refill_ms_ = now;
    const auto cap = static_cast<std::int64_t>(rate / 8);
    budget_bytes_ = std::min<std::int64_t>(
        cap, budget_bytes_ + static_cast<std::int64_t>(elapsed * rate / 8000));
    if (budget_bytes_ < bytes) return false;
    budget_bytes_ -= bytes;
    return true;
}

}  // namespace xrtc
