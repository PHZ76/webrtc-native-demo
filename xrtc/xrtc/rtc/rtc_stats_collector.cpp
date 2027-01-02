#include "rtc/rtc_stats_collector.h"

#include <algorithm>
#include <string>

#include "net/time_utils.h"
#include "rtc/data/data_channel_manager.h"
#include "rtc/rtcp/rtcp_agent.h"
#include "rtc/rtp/rtp_receiver.h"
#include "rtc/rtp/rtp_sender.h"

namespace xrtc {

std::vector<RtcStats> CollectRtcStats(
    const std::vector<std::shared_ptr<RtpSender>>& senders,
    const std::vector<std::shared_ptr<RtpReceiver>>& receivers,
    RtcpAgent* rtcp,
    const DataChannelManager* data_channels) {
    std::vector<RtcStats> out;
    const std::uint64_t now = NowWallClockMs();

    RtcStats transport;
    transport.type = RtcStatsType::kTransport;
    transport.id = "transport";
    transport.timestamp_ms = now;
    out.push_back(transport);

    for (std::size_t i = 0; i < senders.size(); ++i) {
        const auto& sender = senders[i];
        if (!sender) continue;
        RtcStats s;
        s.type = RtcStatsType::kOutboundRtp;
        s.id = std::string("outbound-rtp-") + std::to_string(sender->Ssrc());
        s.timestamp_ms = now;
        s.kind = sender->Kind();
        s.ssrc = sender->Ssrc();
        s.packets_sent = sender->PacketsSent();
        s.bytes_sent = sender->OctetsSent();
        if (rtcp != nullptr) {
            s.nack_count = rtcp->NackCountFor(sender->Ssrc());
            s.nack_received = s.nack_count;
        }
        const RtpRtxStats rtx_stats = sender->RtxStats();
        s.retransmitted_packets = rtx_stats.packets_sent;
        s.retransmit_cache_misses = rtx_stats.cache_misses;
        s.retransmit_throttled = rtx_stats.throttled;
        if (rtcp != nullptr) {
            s.pli_count = rtcp->PliCountFor(sender->Ssrc());
        }
        out.push_back(s);
    }
    if (rtcp != nullptr) {
        rtcp->AppendRemoteInboundStats(&out, now);
        // 远端 RR 的 fraction_lost（1/256 定点）换算为比率，作为上行窗口丢包；
        // rtt_ms 已由 RtcpAgent 写入对应条目，这里只补比率与毫秒抖动。
        for (auto& s : out) {
            if (s.type == RtcStatsType::kRemoteInboundRtp) {
                s.window_packet_loss =
                    static_cast<double>(s.fraction_lost) / 255.0;
                s.jitter_ms = static_cast<double>(s.jitter);
            }
        }
    }
    for (const auto& receiver : receivers) {
        if (!receiver) continue;
        RtcStats s;
        s.type = RtcStatsType::kInboundRtp;
        s.id = std::string("inbound-rtp-") + std::to_string(receiver->Ssrc());
        s.timestamp_ms = now;
        s.kind = receiver->Kind();
        s.ssrc = receiver->Ssrc();
        s.packets_received = receiver->PacketsReceived();
        s.bytes_received = receiver->BytesReceived();
        s.jitter = receiver->Jitter();
        s.jitter_ms = receiver->Jitter();
        s.nack_sent = receiver->NackSent();
        s.nack_count = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(receiver->NackSent(), UINT32_MAX));
        // RTCP XR 风格窗口级 QoS：只读快照，不推进监控器自身的窗口基准
        //（基准推进只发生在质量定时器的 Evaluate 路径）。这里用独立的
        // 累计计数器换算会话级窗口视图：取 JB 累计丢弃与当前抖动。
        s.window_packets_dropped = receiver->JitterBufferDroppedTotal();
        out.push_back(s);
    }
    if (data_channels != nullptr) {
        data_channels->AppendStats(&out, now);
    }
    return out;
}

}  // namespace xrtc
