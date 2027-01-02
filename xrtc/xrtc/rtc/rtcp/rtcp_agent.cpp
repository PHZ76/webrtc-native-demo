// RtcpAgent 实现（职责与线程模型见 rtcp_agent.h）。
//
// 逻辑自 PeerConnectionImpl 搬移，行为保持不变：
//   RecordSenderReport / CollectDlrrReports / OnReceiverReport / SendReports
//   ← PC 同名函数；周期判断从「两个定时器（1s 报告 + 10ms NACK）」改为
//   「单个 Poll 内按周期判断」。

// RTCP 编排实现。
//
// 单个 Poll 时钟同时驱动高频缺包扫描与低频报告发送：前者帮助接收器在播放期限
// 内请求重传，后者提供发送统计、NTP/RTP 映射和 DLRR RTT 反馈。共享统计由 mu_
// 保护，避免 I/O 回调与查询线程竞争。

#include "rtc/rtcp/rtcp_agent.h"

#include <algorithm>

#include "net/logger.h"
#include "net/time_utils.h"
#include "rtc/rtp/rtp_receiver.h"
#include "rtc/rtp/rtp_sender.h"

namespace xrtc {

RtcpAgent::RtcpAgent() {
    handler_.SetNackHandler(
        [this](std::uint32_t media_ssrc,
               const std::vector<std::uint16_t>& seqs) -> std::uint32_t {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& sender : senders_) {
            if (sender != nullptr && sender->Ssrc() == media_ssrc) {
                return sender->HandleNack(seqs);
            }
        }
        return 0;
    });
    handler_.SetOnPictureLoss(
        [this](std::uint32_t media_ssrc) {
        RtcpHandler::OnPictureLossFn key_frame_cb;
        {
            std::lock_guard<std::mutex> lk(mu_);
            ++pli_counts_[media_ssrc];
            key_frame_cb = on_key_frame_requested_;
        }
        XRTC_LOGI("rtcp: picture loss request media_ssrc=%u", media_ssrc);
        // 锁外上抛：应用回调可能再进入 PC 接口查找发送流，避免锁重入。
        if (key_frame_cb) {
            key_frame_cb(media_ssrc);
        }
    });
    handler_.SetOnNack(
        [this](std::uint32_t media_ssrc, std::uint32_t sequence_count) {
        std::lock_guard<std::mutex> lk(mu_);
        nack_counts_[media_ssrc] += sequence_count;
    });
    handler_.SetOnReceiverReport(
        [this](const RtcpReceiverReportStats& rr) {
        OnReceiverReport(rr);
        RtcpHandler::OnReceiverReportFn cb;
        {
            std::lock_guard<std::mutex> lk(mu_);
            cb = on_receiver_report_;
        }
        // 拥塞控制（GCC）需要远端 RR 的丢包与 RTT 作为 loss-based 输入。
        if (cb) cb(rr);
    });
    handler_.SetOnTwccFeedbackRaw(
        [this](const std::uint8_t* data, std::uint32_t len) {
        RtcpHandler::OnTwccFeedbackRawFn cb;
        {
            std::lock_guard<std::mutex> lk(mu_);
            cb = on_twcc_feedback_raw_;
        }
        if (cb) cb(data, len);
    });
    handler_.SetOnSenderReport(
        [this](std::uint32_t sender_ssrc, std::uint64_t ntp_timestamp,
            std::uint32_t, std::uint32_t, std::uint32_t) {
        RecordSenderReport(sender_ssrc, ntp_timestamp);
    });
}

void RtcpAgent::SetPacketSendCallback(RtcpHandler::PacketSendCallback fn) {
    handler_.SetPacketSendCallback(std::move(fn));
}

void RtcpAgent::SetOnTwccFeedbackRaw(RtcpHandler::OnTwccFeedbackRawFn fn) {
    std::lock_guard<std::mutex> lk(mu_);
    on_twcc_feedback_raw_ = std::move(fn);
}

void RtcpAgent::SetOnReceiverReport(RtcpHandler::OnReceiverReportFn fn) {
    std::lock_guard<std::mutex> lk(mu_);
    on_receiver_report_ = std::move(fn);
}

void RtcpAgent::SetOnKeyFrameRequested(RtcpHandler::OnPictureLossFn fn) {
    std::lock_guard<std::mutex> lk(mu_);
    on_key_frame_requested_ = std::move(fn);
}

void RtcpAgent::AddSender(std::shared_ptr<RtpSender> sender) {
    if (sender == nullptr) return;
    std::lock_guard<std::mutex> lk(mu_);
    senders_.push_back(std::move(sender));
}

void RtcpAgent::RemoveSender(const RtpSender* sender) {
    const std::uint32_t ssrc = sender != nullptr ? sender->Ssrc() : 0;
    std::lock_guard<std::mutex> lk(mu_);
    senders_.erase(
        std::remove_if(senders_.begin(), senders_.end(),
            [sender](const auto& item) { return item.get() == sender; }),
        senders_.end());
    if (ssrc != 0) {
        remote_inbound_stats_.erase(ssrc);
        nack_counts_.erase(ssrc);
        pli_counts_.erase(ssrc);
    }
}

void RtcpAgent::AddReceiver(std::shared_ptr<RtpReceiver> receiver) {
    if (receiver == nullptr) return;
    std::lock_guard<std::mutex> lk(mu_);
    receivers_.push_back(std::move(receiver));
}

void RtcpAgent::RemoveReceiver(const RtpReceiver* receiver) {
    const std::uint32_t ssrc = receiver != nullptr ? receiver->Ssrc() : 0;
    std::lock_guard<std::mutex> lk(mu_);
    receivers_.erase(
        std::remove_if(receivers_.begin(), receivers_.end(),
            [receiver](const auto& item) { return item.get() == receiver; }),
        receivers_.end());
    if (ssrc != 0) {
        last_sender_reports_.erase(
            std::remove_if(last_sender_reports_.begin(), last_sender_reports_.end(),
                [ssrc](const LastSenderReport& item) {
                    return item.sender_ssrc == ssrc;
                }),
            last_sender_reports_.end());
    }
}

void RtcpAgent::Poll(std::uint64_t now_ms) {
    // 报告：每 1s 一轮（SR+SDES+DLRR 给每条发送流，携带接收统计的 RR 给每条
    // 接收流——Chrome 据此产生 remote-inbound-rtp / RTT）。首次 Poll 立即发一轮。
    if (last_report_ms_ == 0 || now_ms - last_report_ms_ >= kReportIntervalMs) {
        last_report_ms_ = now_ms;
        SendReports();
    }
    // 收侧 NACK 扫描：每 tick 驱动（尾部丢包没有新包到达触发检测，靠周期兜底）。
    std::vector<std::shared_ptr<RtpReceiver>> receivers;
    {
        std::lock_guard<std::mutex> lk(mu_);
        receivers = receivers_;
    }
    for (const auto& receiver : receivers) {
        if (receiver != nullptr) receiver->ScanAndRequestNacks();
    }
}

void RtcpAgent::SendReports() {
    std::vector<std::shared_ptr<RtpSender>> senders;
    std::vector<std::shared_ptr<RtpReceiver>> receivers;
    std::vector<LastSenderReport> last_srs;
    {
        std::lock_guard<std::mutex> lk(mu_);
        senders = senders_;
        receivers = receivers_;
        last_srs = last_sender_reports_;
    }
    const std::uint64_t now = NowUptimeMs();
    for (const auto& receiver : receivers) {
        if (receiver == nullptr) continue;
        RtcpReceiverReportInfo info;
        info.media_ssrc = receiver->Ssrc();
        const RrStats stats = receiver->CollectRrStats();
        info.fraction_lost = stats.fraction_lost;
        info.cumulative_packets_lost = stats.cumulative_packets_lost;
        info.extended_highest_sequence = stats.extended_highest_sequence;
        info.jitter = stats.jitter;
        // 诊断：我们回报给对端的丢包/抖动是对端 loss-based 估计的输入。
        XRTC_LOGD("rtcp: send RR media=%u loss=%u/256 lost=%d highest=%u jitter=%u",
                  info.media_ssrc, stats.fraction_lost,
                  static_cast<int>(stats.cumulative_packets_lost),
                  stats.extended_highest_sequence, stats.jitter);
        // LSR/DLSR：取该媒体 SSRC 最近一次远端 SR；没有记录时保持 0。
        for (const auto& sr : last_srs) {
            if (sr.sender_ssrc == info.media_ssrc) {
                info.last_sr = sr.lrr;
                const std::uint64_t delay =
                    now > sr.received_at_ms ? now - sr.received_at_ms : 0;
                info.delay_since_last_sr = RtcpDlrrFromDelayMs(delay);
                break;
            }
        }
        handler_.SendReceiverReport(info);
    }
    // 接收侧 REMB：向发送方声明可用接收带宽。xrtc 暂不回 TWCC feedback，
    // 浏览器 GCC 只能靠 REMB 获得爬升依据，缺了它会长期停在起步码率。
    std::vector<std::uint32_t> remb_ssrcs;
    for (const auto& receiver : receivers) {
        if (receiver != nullptr && receiver->Ssrc() != 0) {
            remb_ssrcs.push_back(receiver->Ssrc());
        }
    }
    if (!remb_ssrcs.empty()) {
        handler_.SendRemb(kRembBitrateBps, remb_ssrcs);
    }
    const std::vector<RtcpDlrrReport> dlrr_reports = CollectDlrrReports();
    for (const auto& sender : senders) {
        if (sender == nullptr) continue;
        RtcpSenderReportInfo info;
        info.ssrc = sender->Ssrc();
        info.rtp_timestamp = sender->RtpTimestampNow();
        info.packet_count = sender->PacketsSent();
        info.octet_count = sender->OctetsSent();
        handler_.SendSenderReport(info, dlrr_reports);
    }
}

void RtcpAgent::RecordSenderReport(std::uint32_t sender_ssrc,
                                   std::uint64_t ntp_timestamp) {
    constexpr std::size_t kMaxTrackedSenderReports = 32;
    const std::uint32_t lrr =
        static_cast<std::uint32_t>((ntp_timestamp >> 16u) & 0xFFFFFFFFu);
    const std::uint64_t now = NowUptimeMs();
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& sr : last_sender_reports_) {
        if (sr.sender_ssrc == sender_ssrc) {
            sr.lrr = lrr;
            sr.received_at_ms = now;
            return;
        }
    }
    if (last_sender_reports_.size() >= kMaxTrackedSenderReports) {
        auto oldest = std::min_element(
            last_sender_reports_.begin(), last_sender_reports_.end(),
            [](const LastSenderReport& a, const LastSenderReport& b) {
                return a.received_at_ms < b.received_at_ms;
            });
        last_sender_reports_.erase(oldest);
    }
    last_sender_reports_.push_back(LastSenderReport{sender_ssrc, lrr, now});
}

// 汇总已记录的远端 SR，生成 XR DLRR 报告块（供出站 SR 复合包携带）。
std::vector<RtcpDlrrReport> RtcpAgent::CollectDlrrReports() {
    std::vector<LastSenderReport> reports;
    {
        std::lock_guard<std::mutex> lk(mu_);
        reports = last_sender_reports_;
    }
    std::vector<RtcpDlrrReport> dlrr_reports;
    dlrr_reports.reserve(reports.size());
    const std::uint64_t now = NowUptimeMs();
    for (const auto& sr : reports) {
        const std::uint64_t delay =
            now > sr.received_at_ms ? now - sr.received_at_ms : 0;
        dlrr_reports.push_back(RtcpDlrrReport{
            sr.sender_ssrc, sr.lrr, RtcpDlrrFromDelayMs(delay)});
    }
    return dlrr_reports;
}

void RtcpAgent::OnReceiverReport(const RtcpReceiverReportStats& rr) {
    RtcStats stats;
    stats.type = RtcStatsType::kRemoteInboundRtp;
    stats.id = std::string("remote-inbound-rtp-") + std::to_string(rr.source_ssrc);
    stats.timestamp_ms = NowWallClockMs();
    stats.ssrc = rr.source_ssrc;
    stats.packets_lost = rr.packets_lost;
    stats.fraction_lost = rr.fraction_lost;
    stats.highest_sequence = rr.highest_sequence;
    stats.jitter = rr.jitter;
    stats.rtt_ms = rr.rtt_ms;
    std::vector<std::shared_ptr<RtpReceiver>> receivers;
    {
        std::lock_guard<std::mutex> lk(mu_);
        remote_inbound_stats_[rr.source_ssrc] = stats;
        receivers = receivers_;
    }
    if (rr.rtt_ms != 0) {
        // RTP/RTCP 共用同一 ICE 选路，故远端 RR 的 RTT 可作为本端接收流
        // NACK 重试的传输 RTT 估计；纯 recvonly 且无 RR 时保持默认 100ms。
        for (const auto& receiver : receivers) {
            if (receiver != nullptr) receiver->SetNackRttMs(rr.rtt_ms);
        }
    }
}

void RtcpAgent::AppendRemoteInboundStats(std::vector<RtcStats>* out,
                                         std::uint64_t /*now_ms*/) const {
    if (out == nullptr) return;
    std::lock_guard<std::mutex> lk(mu_);
    for (const auto& kv : remote_inbound_stats_) {
        out->push_back(kv.second);
    }
}

std::uint32_t RtcpAgent::NackCountFor(std::uint32_t ssrc) const {
    std::lock_guard<std::mutex> lk(mu_);
    const auto it = nack_counts_.find(ssrc);
    return it != nack_counts_.end() ? it->second : 0;
}

std::uint32_t RtcpAgent::PliCountFor(std::uint32_t ssrc) const {
    std::lock_guard<std::mutex> lk(mu_);
    const auto it = pli_counts_.find(ssrc);
    return it != pli_counts_.end() ? it->second : 0;
}

}  // namespace xrtc
