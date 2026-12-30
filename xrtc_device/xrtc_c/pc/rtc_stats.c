// rtc_stats.c — 统计信息聚合实现。

#include "pc/rtc_stats.h"

#include <stdio.h>
#include <string.h>

#include "platform/plat_time.h"
#include "sdp/sdp_description.h" // XRTC_SDP_MAX_MEDIA

// 追加一条记录；越界时仅累计所需条数（语义同 out==NULL 的计数模式）。
static uint32_t stats_append(XrtcStats *out, uint32_t cap, uint32_t count,
                             const XrtcStats *s) {
    if (out != NULL && count < cap)
        out[count] = *s;
    return count + 1;
}

uint32_t xrtc_pc_collect_stats(XrtcRtpSender **senders, uint32_t sender_count,
                               XrtcRtpReceiver **receivers,
                               uint32_t receiver_count, XrtcRtcpAgent *rtcp,
                               XrtcDcManager *dc_mgr, XrtcStats *out,
                               uint32_t cap) {
    uint32_t count = 0;
    const uint64_t now = xrtc_plat_time_wall_ms();

    XrtcStats s;
    memset(&s, 0, sizeof(s));
    s.type = XRTC_STATS_TRANSPORT;
    strcpy(s.id, "transport");
    s.timestamp_ms = now;
    count = stats_append(out, cap, count, &s);

    for (uint32_t i = 0; i < sender_count; ++i) {
        XrtcRtpSender *sender = senders[i];
        if (sender == NULL)
            continue;
        memset(&s, 0, sizeof(s));
        s.type = XRTC_STATS_OUTBOUND_RTP;
        snprintf(s.id, sizeof(s.id), "outbound-rtp-%u",
                 xrtc_rtp_sender_ssrc(sender));
        s.timestamp_ms = now;
        s.kind = xrtc_rtp_sender_kind(sender) == XRTC_JB_AUDIO
                     ? XRTC_MEDIA_AUDIO
                     : XRTC_MEDIA_VIDEO;
        s.ssrc = xrtc_rtp_sender_ssrc(sender);
        s.packets_sent = xrtc_rtp_sender_packets_sent(sender);
        s.bytes_sent = xrtc_rtp_sender_octets_sent(sender);
        if (rtcp != NULL) {
            s.nack_count = xrtc_rtcp_agent_nack_count_for(rtcp, s.ssrc);
            s.nack_received = s.nack_count;
        }
        const XrtcRtpRtxStats rtx_stats = xrtc_rtp_sender_rtx_stats(sender);
        s.retransmitted_packets = rtx_stats.packets_sent;
        s.retransmit_cache_misses = rtx_stats.cache_misses;
        s.retransmit_throttled = rtx_stats.throttled;
        if (rtcp != NULL)
            s.pli_count = xrtc_rtcp_agent_pli_count_for(rtcp, s.ssrc);
        count = stats_append(out, cap, count, &s);
    }

    if (rtcp != NULL) {
        XrtcRemoteInboundStats remote[XRTC_SDP_MAX_MEDIA];
        const uint32_t remote_count = xrtc_rtcp_agent_append_remote_inbound_stats(
            rtcp, remote, XRTC_SDP_MAX_MEDIA);
        for (uint32_t i = 0; i < remote_count; ++i) {
            memset(&s, 0, sizeof(s));
            s.type = XRTC_STATS_REMOTE_INBOUND_RTP;
            snprintf(s.id, sizeof(s.id), "remote-inbound-rtp-%u",
                     remote[i].ssrc);
            s.timestamp_ms = now;
            s.ssrc = remote[i].ssrc;
            s.packets_lost = remote[i].packets_lost;
            s.fraction_lost = remote[i].fraction_lost;
            s.highest_sequence = remote[i].highest_sequence;
            s.jitter = (double)remote[i].jitter;
            s.rtt_ms = remote[i].rtt_ms;
            // 远端 RR 的 fraction_lost（1/256 定点）换算为比率，作为上行
            // 窗口丢包；rtt_ms 已由 agent 写入，这里只补比率与毫秒抖动。
            s.window_packet_loss = (double)remote[i].fraction_lost / 255.0;
            s.jitter_ms = (double)remote[i].jitter;
            count = stats_append(out, cap, count, &s);
        }
    }

    for (uint32_t i = 0; i < receiver_count; ++i) {
        XrtcRtpReceiver *receiver = receivers[i];
        if (receiver == NULL)
            continue;
        memset(&s, 0, sizeof(s));
        s.type = XRTC_STATS_INBOUND_RTP;
        snprintf(s.id, sizeof(s.id), "inbound-rtp-%u",
                 xrtc_rtp_receiver_ssrc(receiver));
        s.timestamp_ms = now;
        s.kind = xrtc_rtp_receiver_kind(receiver) == XRTC_JB_AUDIO
                     ? XRTC_MEDIA_AUDIO
                     : XRTC_MEDIA_VIDEO;
        s.ssrc = xrtc_rtp_receiver_ssrc(receiver);
        s.packets_received = xrtc_rtp_receiver_packets_received(receiver);
        s.bytes_received = xrtc_rtp_receiver_bytes_received(receiver);
        s.jitter = xrtc_rtp_receiver_jitter(receiver);
        s.jitter_ms = s.jitter;
        s.nack_sent = xrtc_rtp_receiver_nack_sent(receiver);
        s.nack_count = s.nack_sent > UINT32_MAX ? UINT32_MAX
                                                : (uint32_t)s.nack_sent;
        // 会话级窗口视图：取 JitterBuffer 累计丢弃与当前抖动。
        s.window_packets_dropped =
            xrtc_rtp_receiver_jb_dropped_total(receiver);
        count = stats_append(out, cap, count, &s);
    }

    // ---- data-channel 条目 ----
    if (dc_mgr != NULL) {
        XrtcDcStatsItem items[XRTC_DC_MAX_CHANNELS];
        const uint32_t item_count =
            xrtc_dc_manager_snapshot_stats(dc_mgr, items,
                                           XRTC_DC_MAX_CHANNELS);
        for (uint32_t i = 0; i < item_count; ++i) {
            memset(&s, 0, sizeof(s));
            s.type = XRTC_STATS_DATA_CHANNEL;
            snprintf(s.id, sizeof(s.id), "data-channel-%u",
                     (unsigned)items[i].sid);
            s.timestamp_ms = now;
            // packets 字段在数据通道条目中承载消息计数。
            s.packets_sent = items[i].messages_sent;
            s.bytes_sent = items[i].bytes_sent;
            s.packets_received = items[i].messages_received;
            s.bytes_received = items[i].bytes_received;
            s.data_channel_state = items[i].state;
            count = stats_append(out, cap, count, &s);
        }
    }
    return count;
}
