// rtcp_agent.c — RTCP 编排实现。
//
// 单个 Poll 时钟同时驱动高频缺包扫描与低频报告发送：前者帮助接收器在播放
// 期限内请求重传，后者提供发送统计、NTP/RTP 映射和 DLRR RTT 反馈。共享
// 统计由内部锁保护，避免 I/O 回调与查询线程竞争。

#include "rtcp/rtcp_agent.h"

#include <stdlib.h>
#include <string.h>

#include "util/log.h"
#include "platform/plat_thread.h"
#include "platform/plat_time.h"

// 固定容量上限。
// 共享接收 PC 可承载多达 XRTC_SDP_MAX_MEDIA 路接收流，与 SDP m-line 上限对齐。
#define XRTC_RTCP_MAX_STREAMS 16u
#define XRTC_RTCP_MAX_LAST_SR 16u
#define XRTC_RTCP_MAX_REMOTE_STATS 16u
#define XRTC_RTCP_MAX_COUNTERS 16u

// 报告周期（毫秒）。
#define XRTC_RTCP_REPORT_INTERVAL_MS 1000u
// 接收侧 REMB 默认上报码率（8 Mbps）。
#define XRTC_RTCP_REMB_BITRATE_BPS 8000000ULL

// 最近一次远端 SR（LSR/DLSR 计算用）。
typedef struct XrtcLastSenderReport {
    uint32_t sender_ssrc;
    uint32_t lrr;
    uint64_t received_at_ms;
} XrtcLastSenderReport;

// 按 SSRC 计数的反馈计数器（NACK/PLI）。
typedef struct XrtcSsrcCounter {
    uint32_t ssrc;
    uint32_t count;
} XrtcSsrcCounter;

struct XrtcRtcpAgent {
    XrtcRtcpHandler *handler;
    XrtcRtcpOnTwccRawFn on_twcc_raw_fn;
    void *on_twcc_raw_user;
    XrtcRtcpOnRrFn on_rr_fn;
    void *on_rr_user;
    XrtcRtcpOnPliFn on_key_frame_fn;
    void *on_key_frame_user;

    XrtcPlatMutex mu;
    XrtcRtcpSenderOps senders[XRTC_RTCP_MAX_STREAMS];
    uint32_t sender_count;
    XrtcRtcpReceiverOps receivers[XRTC_RTCP_MAX_STREAMS];
    uint32_t receiver_count;
    XrtcLastSenderReport last_srs[XRTC_RTCP_MAX_LAST_SR];
    uint32_t last_sr_count;
    XrtcRemoteInboundStats remote_stats[XRTC_RTCP_MAX_REMOTE_STATS];
    uint32_t remote_stats_count;
    XrtcSsrcCounter nack_counts[XRTC_RTCP_MAX_COUNTERS];
    uint32_t nack_counter_count;
    XrtcSsrcCounter pli_counts[XRTC_RTCP_MAX_COUNTERS];
    uint32_t pli_counter_count;
    uint64_t last_report_ms;
};

// ---- handler 回调 ----

// NACK 分发：按 media_ssrc 查找发送流并触发重传。
static uint32_t agent_on_nack_dispatch(uint32_t media_ssrc,
                                       const uint16_t *seqs,
                                       uint32_t seq_count, void *user) {
    XrtcRtcpAgent *a = (XrtcRtcpAgent *)user;
    xrtc_plat_mutex_lock(&a->mu);
    uint32_t resent = 0;
    for (uint32_t i = 0; i < a->sender_count; ++i) {
        if (a->senders[i].ssrc != NULL &&
            a->senders[i].ssrc(a->senders[i].ctx) == media_ssrc) {
            resent = a->senders[i].handle_nack(a->senders[i].ctx, seqs,
                                               seq_count);
            break;
        }
    }
    xrtc_plat_mutex_unlock(&a->mu);
    return resent;
}

// PLI/FIR：计数后锁外上抛关键帧请求。
static void agent_on_pli(uint32_t media_ssrc, void *user) {
    XrtcRtcpAgent *a = (XrtcRtcpAgent *)user;
    XrtcRtcpOnPliFn cb = NULL;
    void *cb_user = NULL;
    xrtc_plat_mutex_lock(&a->mu);
    // 固定数组线性查找：未命中且未满则新增条目。
    uint32_t i = 0;
    for (; i < a->pli_counter_count; ++i) {
        if (a->pli_counts[i].ssrc == media_ssrc) {
            ++a->pli_counts[i].count;
            break;
        }
    }
    if (i == a->pli_counter_count &&
        a->pli_counter_count < XRTC_RTCP_MAX_COUNTERS) {
        a->pli_counts[a->pli_counter_count].ssrc = media_ssrc;
        a->pli_counts[a->pli_counter_count].count = 1;
        ++a->pli_counter_count;
    }
    cb = a->on_key_frame_fn;
    cb_user = a->on_key_frame_user;
    xrtc_plat_mutex_unlock(&a->mu);
    XRTC_LOGI("rtcp: picture loss request media_ssrc=%u", media_ssrc);
    // 锁外上抛：应用回调可能再进入 PC 接口查找发送流，避免锁重入。
    if (cb != NULL)
        cb(media_ssrc, cb_user);
}

static void agent_on_nack(uint32_t media_ssrc, uint32_t sequence_count,
                          void *user) {
    XrtcRtcpAgent *a = (XrtcRtcpAgent *)user;
    xrtc_plat_mutex_lock(&a->mu);
    uint32_t i = 0;
    for (; i < a->nack_counter_count; ++i) {
        if (a->nack_counts[i].ssrc == media_ssrc) {
            a->nack_counts[i].count += sequence_count;
            break;
        }
    }
    if (i == a->nack_counter_count &&
        a->nack_counter_count < XRTC_RTCP_MAX_COUNTERS) {
        a->nack_counts[a->nack_counter_count].ssrc = media_ssrc;
        a->nack_counts[a->nack_counter_count].count = sequence_count;
        ++a->nack_counter_count;
    }
    xrtc_plat_mutex_unlock(&a->mu);
}

// 远端 SR 记录（LSR/DLSR）。
static void agent_record_sr_locked(XrtcRtcpAgent *a, uint32_t sender_ssrc,
                                   uint64_t ntp_timestamp) {
    const uint32_t lrr =
        (uint32_t)((ntp_timestamp >> 16u) & 0xFFFFFFFFu);
    const uint64_t now = xrtc_plat_time_ms();
    for (uint32_t i = 0; i < a->last_sr_count; ++i) {
        if (a->last_srs[i].sender_ssrc == sender_ssrc) {
            a->last_srs[i].lrr = lrr;
            a->last_srs[i].received_at_ms = now;
            return;
        }
    }
    if (a->last_sr_count < XRTC_RTCP_MAX_LAST_SR) {
        a->last_srs[a->last_sr_count].sender_ssrc = sender_ssrc;
        a->last_srs[a->last_sr_count].lrr = lrr;
        a->last_srs[a->last_sr_count].received_at_ms = now;
        ++a->last_sr_count;
    }
}

static void agent_on_sr(uint32_t sender_ssrc, uint64_t ntp_timestamp,
                        uint32_t rtp_timestamp, uint32_t packet_count,
                        uint32_t octet_count, void *user) {
    (void)rtp_timestamp;
    (void)packet_count;
    (void)octet_count;
    XrtcRtcpAgent *a = (XrtcRtcpAgent *)user;
    xrtc_plat_mutex_lock(&a->mu);
    agent_record_sr_locked(a, sender_ssrc, ntp_timestamp);
    xrtc_plat_mutex_unlock(&a->mu);
}

static void agent_on_twcc_raw(const uint8_t *data, uint32_t len, void *user) {
    XrtcRtcpAgent *a = (XrtcRtcpAgent *)user;
    xrtc_plat_mutex_lock(&a->mu);
    XrtcRtcpOnTwccRawFn cb = a->on_twcc_raw_fn;
    void *cb_user = a->on_twcc_raw_user;
    xrtc_plat_mutex_unlock(&a->mu);
    if (cb != NULL)
        cb(data, len, cb_user);
}

XrtcRtcpAgent *xrtc_rtcp_agent_create(void) {
    XrtcRtcpAgent *a = (XrtcRtcpAgent *)calloc(1, sizeof(*a));
    if (a == NULL)
        return NULL;
    a->handler = xrtc_rtcp_handler_create();
    if (a->handler == NULL) {
        free(a);
        return NULL;
    }
    xrtc_plat_mutex_init(&a->mu);
    xrtc_rtcp_handler_set_nack_handler(a->handler, agent_on_nack_dispatch, a);
    xrtc_rtcp_handler_set_on_pli(a->handler, agent_on_pli, a);
    xrtc_rtcp_handler_set_on_nack(a->handler, agent_on_nack, a);
    xrtc_rtcp_handler_set_on_sr(a->handler, agent_on_sr, a);
    xrtc_rtcp_handler_set_on_twcc_raw(a->handler, agent_on_twcc_raw, a);
    // on_rr 在 set_on_rr 中接线（需要同时做内部统计与转发）。
    return a;
}

void xrtc_rtcp_agent_destroy(XrtcRtcpAgent *a) {
    if (a == NULL)
        return;
    xrtc_rtcp_handler_destroy(a->handler);
    xrtc_plat_mutex_deinit(&a->mu);
    free(a);
}

XrtcRtcpHandler *xrtc_rtcp_agent_handler(XrtcRtcpAgent *a) {
    return a->handler;
}

void xrtc_rtcp_agent_set_send(XrtcRtcpAgent *a, XrtcRtcpSendFn fn,
                              void *user) {
    xrtc_rtcp_handler_set_send(a->handler, fn, user);
}

void xrtc_rtcp_agent_set_on_twcc_raw(XrtcRtcpAgent *a,
                                     XrtcRtcpOnTwccRawFn fn, void *user) {
    xrtc_plat_mutex_lock(&a->mu);
    a->on_twcc_raw_fn = fn;
    a->on_twcc_raw_user = user;
    xrtc_plat_mutex_unlock(&a->mu);
}

// 内部统计 + 转发：OnReceiverReport 拆分。
static void agent_on_rr_internal(const XrtcRtcpReceiverReportStats *rr,
                                 void *user) {
    XrtcRtcpAgent *a = (XrtcRtcpAgent *)user;
    XrtcRemoteInboundStats stats;
    stats.ssrc = rr->source_ssrc;
    stats.packets_lost = rr->packets_lost;
    stats.fraction_lost = rr->fraction_lost;
    stats.highest_sequence = rr->highest_sequence;
    stats.jitter = rr->jitter;
    stats.rtt_ms = rr->rtt_ms;
    stats.timestamp_ms = xrtc_plat_time_wall_ms();

    XrtcRtcpReceiverOps receivers[XRTC_RTCP_MAX_STREAMS];
    uint32_t receiver_count = 0;
    XrtcRtcpOnRrFn cb = NULL;
    void *cb_user = NULL;
    xrtc_plat_mutex_lock(&a->mu);
    // upsert remote inbound stats。
    uint32_t i = 0;
    for (; i < a->remote_stats_count; ++i) {
        if (a->remote_stats[i].ssrc == rr->source_ssrc) {
            a->remote_stats[i] = stats;
            break;
        }
    }
    if (i == a->remote_stats_count &&
        a->remote_stats_count < XRTC_RTCP_MAX_REMOTE_STATS) {
        a->remote_stats[a->remote_stats_count++] = stats;
    }
    memcpy(receivers, a->receivers, sizeof(receivers));
    receiver_count = a->receiver_count;
    cb = a->on_rr_fn;
    cb_user = a->on_rr_user;
    xrtc_plat_mutex_unlock(&a->mu);

    if (rr->rtt_ms != 0u) {
        // RTP/RTCP 共用同一 ICE 选路，故远端 RR 的 RTT 可作为本端接收流
        // NACK 重试的传输 RTT 估计；纯 recvonly 且无 RR 时保持默认 100ms。
        for (uint32_t j = 0; j < receiver_count; ++j) {
            if (receivers[j].set_nack_rtt_ms != NULL)
                receivers[j].set_nack_rtt_ms(receivers[j].ctx, rr->rtt_ms);
        }
    }
    // 拥塞控制需要远端 RR 的丢包与 RTT 作为 loss-based 输入（锁外转发）。
    if (cb != NULL)
        cb(rr, cb_user);
}

void xrtc_rtcp_agent_set_on_rr(XrtcRtcpAgent *a, XrtcRtcpOnRrFn fn,
                               void *user) {
    xrtc_plat_mutex_lock(&a->mu);
    a->on_rr_fn = fn;
    a->on_rr_user = user;
    xrtc_plat_mutex_unlock(&a->mu);
    // 接线一次（幂等）：handler 的 RR 回调固定走内部分发。
    xrtc_rtcp_handler_set_on_rr(a->handler, agent_on_rr_internal, a);
}

void xrtc_rtcp_agent_set_on_key_frame(XrtcRtcpAgent *a,
                                      XrtcRtcpOnPliFn fn, void *user) {
    xrtc_plat_mutex_lock(&a->mu);
    a->on_key_frame_fn = fn;
    a->on_key_frame_user = user;
    xrtc_plat_mutex_unlock(&a->mu);
}

bool xrtc_rtcp_agent_add_sender(XrtcRtcpAgent *a,
                                const XrtcRtcpSenderOps *ops) {
    if (a == NULL || ops == NULL)
        return false;
    xrtc_plat_mutex_lock(&a->mu);
    bool ok = false;
    if (a->sender_count < XRTC_RTCP_MAX_STREAMS) {
        a->senders[a->sender_count++] = *ops;
        ok = true;
    }
    xrtc_plat_mutex_unlock(&a->mu);
    return ok;
}

bool xrtc_rtcp_agent_add_receiver(XrtcRtcpAgent *a,
                                  const XrtcRtcpReceiverOps *ops) {
    if (a == NULL || ops == NULL)
        return false;
    xrtc_plat_mutex_lock(&a->mu);
    bool ok = false;
    if (a->receiver_count < XRTC_RTCP_MAX_STREAMS) {
        a->receivers[a->receiver_count++] = *ops;
        ok = true;
    }
    xrtc_plat_mutex_unlock(&a->mu);
    return ok;
}

bool xrtc_rtcp_agent_remove_receiver(XrtcRtcpAgent *a, void *ctx) {
    if (a == NULL)
        return false;
    xrtc_plat_mutex_lock(&a->mu);
    bool removed = false;
    for (uint32_t i = 0; i < a->receiver_count; ++i) {
        if (a->receivers[i].ctx == ctx) {
            // 末尾覆盖：报告/轮询线程只做整体快照拷贝，不依赖顺序。
            a->receivers[i] = a->receivers[a->receiver_count - 1];
            --a->receiver_count;
            removed = true;
            break;
        }
    }
    xrtc_plat_mutex_unlock(&a->mu);
    return removed;
}

// 汇总已记录的远端 SR，生成 XR DLRR 报告块（供出站 SR 复合包携带）。
static uint32_t agent_collect_dlrr(XrtcRtcpAgent *a,
                                   XrtcRtcpDlrrReport *out, uint32_t cap) {
    XrtcLastSenderReport srs[XRTC_RTCP_MAX_LAST_SR];
    uint32_t sr_count = 0;
    xrtc_plat_mutex_lock(&a->mu);
    memcpy(srs, a->last_srs, sizeof(srs));
    sr_count = a->last_sr_count;
    xrtc_plat_mutex_unlock(&a->mu);

    const uint64_t now = xrtc_plat_time_ms();
    uint32_t n = 0;
    for (uint32_t i = 0; i < sr_count && n < cap; ++i) {
        const uint64_t delay =
            now > srs[i].received_at_ms ? now - srs[i].received_at_ms : 0;
        out[n].receiver_ssrc = srs[i].sender_ssrc;
        out[n].last_rr = srs[i].lrr;
        out[n].delay_since_last_rr = xrtc_rtcp_dlrr_from_delay_ms(delay);
        ++n;
    }
    return n;
}

// 发送周期性 RR/REMB/SR 报告。
static void agent_send_reports(XrtcRtcpAgent *a) {
    XrtcRtcpSenderOps senders[XRTC_RTCP_MAX_STREAMS];
    uint32_t sender_count = 0;
    XrtcRtcpReceiverOps receivers[XRTC_RTCP_MAX_STREAMS];
    uint32_t receiver_count = 0;
    XrtcLastSenderReport last_srs[XRTC_RTCP_MAX_LAST_SR];
    uint32_t last_sr_count = 0;
    xrtc_plat_mutex_lock(&a->mu);
    memcpy(senders, a->senders, sizeof(senders));
    sender_count = a->sender_count;
    memcpy(receivers, a->receivers, sizeof(receivers));
    receiver_count = a->receiver_count;
    memcpy(last_srs, a->last_srs, sizeof(last_srs));
    last_sr_count = a->last_sr_count;
    xrtc_plat_mutex_unlock(&a->mu);

    const uint64_t now = xrtc_plat_time_ms();
    for (uint32_t i = 0; i < receiver_count; ++i) {
        if (receivers[i].ssrc == NULL || receivers[i].collect_rr_stats == NULL)
            continue;
        XrtcRtcpReceiverReportInfo info;
        memset(&info, 0, sizeof(info));
        info.media_ssrc = receivers[i].ssrc(receivers[i].ctx);
        XrtcRtcpRrStats stats;
        memset(&stats, 0, sizeof(stats));
        receivers[i].collect_rr_stats(receivers[i].ctx, &stats);
        info.fraction_lost = stats.fraction_lost;
        info.cumulative_packets_lost = stats.cumulative_packets_lost;
        info.extended_highest_sequence = stats.extended_highest_sequence;
        info.jitter = stats.jitter;
        XRTC_LOGD("rtcp: send RR media=%u loss=%u/256 lost=%d highest=%u "
                  "jitter=%u", info.media_ssrc, stats.fraction_lost,
                  (int)stats.cumulative_packets_lost,
                  stats.extended_highest_sequence, stats.jitter);
        // LSR/DLSR：取该媒体 SSRC 最近一次远端 SR；没有记录时保持 0。
        for (uint32_t j = 0; j < last_sr_count; ++j) {
            if (last_srs[j].sender_ssrc == info.media_ssrc) {
                info.last_sr = last_srs[j].lrr;
                const uint64_t delay =
                    now > last_srs[j].received_at_ms
                        ? now - last_srs[j].received_at_ms : 0;
                info.delay_since_last_sr =
                    xrtc_rtcp_dlrr_from_delay_ms(delay);
                break;
            }
        }
        xrtc_rtcp_handler_send_receiver_report(a->handler, &info);
    }
    // 接收侧 REMB：向发送方声明可用接收带宽。xrtc 暂不回 TWCC feedback，
    // 浏览器 GCC 只能靠 REMB 获得爬升依据，缺了它会长期停在起步码率。
    uint32_t remb_ssrcs[XRTC_RTCP_MAX_STREAMS];
    uint32_t remb_count = 0;
    for (uint32_t i = 0; i < receiver_count; ++i) {
        if (receivers[i].ssrc != NULL) {
            const uint32_t ssrc = receivers[i].ssrc(receivers[i].ctx);
            if (ssrc != 0u && remb_count < XRTC_RTCP_MAX_STREAMS)
                remb_ssrcs[remb_count++] = ssrc;
        }
    }
    if (remb_count > 0u)
        xrtc_rtcp_handler_send_remb(a->handler, XRTC_RTCP_REMB_BITRATE_BPS,
                                    remb_ssrcs, remb_count);

    XrtcRtcpDlrrReport dlrr_reports[XRTC_RTCP_MAX_LAST_SR];
    const uint32_t dlrr_count =
        agent_collect_dlrr(a, dlrr_reports, XRTC_RTCP_MAX_LAST_SR);
    for (uint32_t i = 0; i < sender_count; ++i) {
        if (senders[i].ssrc == NULL || senders[i].rtp_timestamp_now == NULL ||
            senders[i].packets_sent == NULL || senders[i].octets_sent == NULL)
            continue;
        XrtcRtcpSenderReportInfo info;
        memset(&info, 0, sizeof(info));
        info.ssrc = senders[i].ssrc(senders[i].ctx);
        info.rtp_timestamp = senders[i].rtp_timestamp_now(senders[i].ctx);
        info.packet_count = senders[i].packets_sent(senders[i].ctx);
        info.octet_count = senders[i].octets_sent(senders[i].ctx);
        xrtc_rtcp_handler_send_sender_report(a->handler, &info, dlrr_reports,
                                             dlrr_count);
    }
}

void xrtc_rtcp_agent_poll(XrtcRtcpAgent *a, uint64_t now_ms) {
    // 报告：每 1s 一轮（SR+SDES+DLRR 给每条发送流，携带接收统计的 RR 给
    // 每条接收流）。首次 Poll 立即发一轮。
    if (a->last_report_ms == 0u ||
        now_ms - a->last_report_ms >= XRTC_RTCP_REPORT_INTERVAL_MS) {
        a->last_report_ms = now_ms;
        agent_send_reports(a);
    }
    // 收侧 NACK 扫描：每 tick 驱动（尾部丢包没有新包到达触发检测，靠周期
    // 兜底）。
    XrtcRtcpReceiverOps receivers[XRTC_RTCP_MAX_STREAMS];
    uint32_t receiver_count = 0;
    xrtc_plat_mutex_lock(&a->mu);
    memcpy(receivers, a->receivers, sizeof(receivers));
    receiver_count = a->receiver_count;
    xrtc_plat_mutex_unlock(&a->mu);
    for (uint32_t i = 0; i < receiver_count; ++i) {
        if (receivers[i].scan_and_request_nacks != NULL)
            receivers[i].scan_and_request_nacks(receivers[i].ctx);
    }
}

uint32_t xrtc_rtcp_agent_append_remote_inbound_stats(
    XrtcRtcpAgent *a, XrtcRemoteInboundStats *out, uint32_t out_cap) {
    if (a == NULL || out == NULL || out_cap == 0u)
        return 0;
    xrtc_plat_mutex_lock(&a->mu);
    uint32_t n = a->remote_stats_count < out_cap ? a->remote_stats_count
                                                 : out_cap;
    for (uint32_t i = 0; i < n; ++i)
        out[i] = a->remote_stats[i];
    xrtc_plat_mutex_unlock(&a->mu);
    return n;
}

static uint32_t agent_counter_for(const XrtcSsrcCounter *counters,
                                  uint32_t count, uint32_t ssrc) {
    for (uint32_t i = 0; i < count; ++i) {
        if (counters[i].ssrc == ssrc)
            return counters[i].count;
    }
    return 0;
}

uint32_t xrtc_rtcp_agent_nack_count_for(XrtcRtcpAgent *a, uint32_t ssrc) {
    if (a == NULL)
        return 0;
    xrtc_plat_mutex_lock(&a->mu);
    const uint32_t v =
        agent_counter_for(a->nack_counts, a->nack_counter_count, ssrc);
    xrtc_plat_mutex_unlock(&a->mu);
    return v;
}

uint32_t xrtc_rtcp_agent_pli_count_for(XrtcRtcpAgent *a, uint32_t ssrc) {
    if (a == NULL)
        return 0;
    xrtc_plat_mutex_lock(&a->mu);
    const uint32_t v =
        agent_counter_for(a->pli_counts, a->pli_counter_count, ssrc);
    xrtc_plat_mutex_unlock(&a->mu);
    return v;
}
