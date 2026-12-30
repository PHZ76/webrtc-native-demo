// rtp_rtx_sender.c — NACK 重传实现。
//
// 一次 NACK 可请求很多包；实现先从历史批量查找，做重试/退避节流并构造
// 待发字节（RTX 可用时重写 SSRC/PT 并在载荷前插入 OSN；音频未协商 RTX 时
// 回退为原 RTP 重发），然后在调用线程立即发送。无发送队列与定时器
// （嵌入式内存友好）：重传带宽由令牌桶限制，预算不足的包直接丢弃。

#include "nack/rtp_rtx_sender.h"

#include <stdlib.h>

#include "nack/packet_history.h"
#include "platform/plat_thread.h"
#include "platform/plat_time.h"
#include "util/log.h"

// 重传与限速默认参数。
#define XRTC_RTX_MAX_RETRIES 10u
#define XRTC_RTX_AUDIO_BACKOFF_MS 20u
#define XRTC_RTX_VIDEO_BACKOFF_MS 100u
#define XRTC_RTX_DEFAULT_BITRATE_BPS (2u * 1024u * 1024u)
#define XRTC_RTX_HISTORY_CAPACITY 1024u

// 单次 HandleNack 批量处理的 grab 上限（栈数组，无堆分配）。
#define XRTC_RTX_BATCH_CAP 64u

struct XrtcRtxSender {
    XrtcRtxConfig config;
    XrtcRtxSendFn send_fn;
    void *send_user;
    XrtcRtxNextSeqFn next_rtx_seq_fn;
    void *next_rtx_seq_user;
    XrtcRtxNextSeqFn next_twcc_seq_fn;
    void *next_twcc_seq_user;
    XrtcRtxOnSentFn on_sent_fn;
    void *on_sent_user;

    XrtcPacketHistory *history;

    // 一把锁保护令牌桶与统计（本模块调用频率低，无需分离锁/原子）。
    XrtcPlatMutex mu;
    uint64_t bitrate_bps;
    uint64_t budget_last_refill_ms;
    int64_t budget_bytes;
    uint64_t packets_sent;
    uint64_t cache_misses;
    uint64_t throttled;
};

XrtcRtxSender *xrtc_rtx_create(const XrtcRtxConfig *config,
                               XrtcRtxSendFn send_fn, void *send_user,
                               XrtcRtxNextSeqFn next_rtx_seq_fn,
                               void *next_rtx_seq_user,
                               XrtcRtxNextSeqFn next_twcc_seq_fn,
                               void *next_twcc_seq_user) {
    if (config == NULL)
        return NULL;
    XrtcRtxSender *s = (XrtcRtxSender *)calloc(1, sizeof(*s));
    if (s == NULL)
        return NULL;
    s->history = xrtc_ph_create(XRTC_RTX_HISTORY_CAPACITY, 0);
    if (s->history == NULL) {
        free(s);
        return NULL;
    }
    s->config = *config;
    s->send_fn = send_fn;
    s->send_user = send_user;
    s->next_rtx_seq_fn = next_rtx_seq_fn;
    s->next_rtx_seq_user = next_rtx_seq_user;
    s->next_twcc_seq_fn = next_twcc_seq_fn;
    s->next_twcc_seq_user = next_twcc_seq_user;
    s->bitrate_bps = XRTC_RTX_DEFAULT_BITRATE_BPS;
    xrtc_plat_mutex_init(&s->mu);
    return s;
}

void xrtc_rtx_destroy(XrtcRtxSender *s) {
    if (s == NULL)
        return;
    xrtc_ph_destroy(s->history);
    xrtc_plat_mutex_deinit(&s->mu);
    free(s);
}

void xrtc_rtx_record_sent(XrtcRtxSender *s, const XrtcRtpPacket *packet) {
    if (s == NULL || packet == NULL)
        return;
    (void)xrtc_ph_store(s->history, packet);
}

void xrtc_rtx_configure(XrtcRtxSender *s, uint32_t rtx_ssrc,
                        uint8_t rtx_payload_type, uint8_t twcc_ext_id) {
    xrtc_plat_mutex_lock(&s->mu);
    s->config.rtx_enabled = rtx_ssrc != 0u && rtx_payload_type != 0u;
    s->config.rtx_ssrc = rtx_ssrc;
    s->config.rtx_payload_type = rtx_payload_type;
    s->config.twcc_ext_id = twcc_ext_id;
    xrtc_plat_mutex_unlock(&s->mu);
}

// 令牌桶消费：容量为一秒预算，按经过时间补充。
// 预算不足返回 false（重传类流量允许丢，不允许堵）。必须持锁调用。
static bool rtx_consume_budget(XrtcRtxSender *s, uint32_t bytes) {
    const uint64_t now = xrtc_plat_time_ms();
    if (s->budget_last_refill_ms == 0) {
        s->budget_last_refill_ms = now;
        s->budget_bytes = (int64_t)(s->bitrate_bps / 8u);
    }
    const uint64_t elapsed = now - s->budget_last_refill_ms;
    s->budget_last_refill_ms = now;
    const int64_t cap = (int64_t)(s->bitrate_bps / 8u);
    s->budget_bytes += (int64_t)(elapsed * s->bitrate_bps / 8000u);
    if (s->budget_bytes > cap)
        s->budget_bytes = cap;
    if (s->budget_bytes < (int64_t)bytes)
        return false;
    s->budget_bytes -= (int64_t)bytes;
    return true;
}

uint32_t xrtc_rtx_handle_nack(XrtcRtxSender *s,
                              const uint16_t *seqs, uint32_t seq_count) {
    if (s == NULL || seqs == NULL || seq_count == 0)
        return 0;
    xrtc_plat_mutex_lock(&s->mu);
    const XrtcRtxConfig config = s->config;
    xrtc_plat_mutex_unlock(&s->mu);
    // 视频仅响应已协商 RTX 的 NACK（同序号 SRTP 重加密不是安全的 RTX 替代）；
    // 音频走原始包重传：同明文同 IV 产生相同密文，不破坏 SRTP 索引与重放保护。
    if (!config.rtx_enabled && config.kind != XRTC_RTX_KIND_AUDIO) {
        XRTC_LOGD("rtx: ignore NACK because RTX is not negotiated");
        return 0;
    }

    uint32_t sent_count = 0;
    uint32_t offset = 0;
    while (offset < seq_count) {
        const uint32_t batch = seq_count - offset < XRTC_RTX_BATCH_CAP
                                   ? seq_count - offset
                                   : XRTC_RTX_BATCH_CAP;
        XrtcRtpPacket *packets[XRTC_RTX_BATCH_CAP];
        uint32_t misses = 0;
        const uint32_t n = xrtc_ph_lookup(s->history, seqs + offset, batch,
                                          packets, XRTC_RTX_BATCH_CAP,
                                          &misses);
        xrtc_plat_mutex_lock(&s->mu);
        s->cache_misses += misses;
        xrtc_plat_mutex_unlock(&s->mu);

        const uint64_t backoff_ms = config.kind == XRTC_RTX_KIND_AUDIO
                                        ? XRTC_RTX_AUDIO_BACKOFF_MS
                                        : XRTC_RTX_VIDEO_BACKOFF_MS;
        for (uint32_t i = 0; i < n; ++i) {
            XrtcRtpPacket *pkt = packets[i];
            const uint64_t now_ms = xrtc_plat_time_ms();
            if (pkt->resent_count >= XRTC_RTX_MAX_RETRIES) {
                xrtc_ph_release(s->history, &packets[i]);
                continue;
            }
            if (pkt->resent_count > 0 && pkt->resent_at_ms != 0 &&
                now_ms >= pkt->resent_at_ms &&
                now_ms - pkt->resent_at_ms < backoff_ms) {
                xrtc_ph_release(s->history, &packets[i]);
                continue;
            }
            // 发送前构造好待发字节：RTX 重写或原包拷贝。
            XrtcRtpPacket rtx;
            xrtc_rtp_packet_init(&rtx);
            const uint8_t *wire = pkt->raw;
            uint32_t wire_len = pkt->raw_len;
            uint16_t rtx_twcc_seq = 0;
            if (config.rtx_enabled) {
                if (config.twcc_ext_id != 0 &&
                    s->next_twcc_seq_fn != NULL) {
                    rtx_twcc_seq =
                        s->next_twcc_seq_fn(s->next_twcc_seq_user);
                }
                if (s->next_rtx_seq_fn == NULL ||
                    !xrtc_rtp_construct_rtx(&rtx, pkt->raw, pkt->raw_len,
                                            s->next_rtx_seq_fn(
                                                s->next_rtx_seq_user),
                                            config.rtx_payload_type,
                                            config.rtx_ssrc,
                                            config.twcc_ext_id,
                                            rtx_twcc_seq)) {
                    xrtc_ph_release(s->history, &packets[i]);
                    continue;
                }
                wire = rtx.raw;
                wire_len = rtx.raw_len;
            }
            // 令牌桶限速：预算不足直接丢弃，不重排不等待。
            xrtc_plat_mutex_lock(&s->mu);
            const bool budget_ok = rtx_consume_budget(s, wire_len);
            if (!budget_ok)
                ++s->throttled;
            xrtc_plat_mutex_unlock(&s->mu);
            if (!budget_ok) {
                xrtc_rtp_packet_deinit(&rtx);
                xrtc_ph_release(s->history, &packets[i]);
                continue;
            }
            if (s->send_fn == NULL ||
                !s->send_fn(wire, wire_len, s->send_user)) {
                xrtc_rtp_packet_deinit(&rtx);
                xrtc_ph_release(s->history, &packets[i]);
                continue;
            }
            const uint64_t send_time_us = xrtc_plat_time_us();
            // 真正发出才更新重传时间与次数；RTX 携带新的 transport-wide
            // 序号，须同样上报形成反馈闭环；音频原包重传沿用旧序号，不上报。
            xrtc_plat_mutex_lock(&s->mu);
            ++s->packets_sent;
            xrtc_plat_mutex_unlock(&s->mu);
            pkt->resent_at_ms = now_ms;
            ++pkt->resent_count;
            if (config.rtx_enabled && config.twcc_ext_id != 0 &&
                s->next_twcc_seq_fn != NULL && s->on_sent_fn != NULL)
                s->on_sent_fn(rtx_twcc_seq, wire_len, send_time_us,
                              pkt->header.padding && pkt->payload_length == 0u,
                              s->on_sent_user);
            ++sent_count;
            xrtc_rtp_packet_deinit(&rtx);
            xrtc_ph_release(s->history, &packets[i]);
        }
        offset += batch;
    }
    return sent_count;
}

void xrtc_rtx_set_on_sent(XrtcRtxSender *s, XrtcRtxOnSentFn fn, void *user) {
    if (s == NULL)
        return;
    s->on_sent_fn = fn;
    s->on_sent_user = user;
}

void xrtc_rtx_set_bitrate_cap(XrtcRtxSender *s, uint64_t bps) {
    if (s == NULL)
        return;
    xrtc_plat_mutex_lock(&s->mu);
    s->bitrate_bps = bps;
    xrtc_plat_mutex_unlock(&s->mu);
}

uint64_t xrtc_rtx_packets_sent(const XrtcRtxSender *s) {
    uint64_t v = 0;
    if (s == NULL)
        return 0;
    xrtc_plat_mutex_lock((XrtcPlatMutex *)&s->mu);
    v = s->packets_sent;
    xrtc_plat_mutex_unlock((XrtcPlatMutex *)&s->mu);
    return v;
}

uint64_t xrtc_rtx_cache_misses(const XrtcRtxSender *s) {
    uint64_t v = 0;
    if (s == NULL)
        return 0;
    xrtc_plat_mutex_lock((XrtcPlatMutex *)&s->mu);
    v = s->cache_misses;
    xrtc_plat_mutex_unlock((XrtcPlatMutex *)&s->mu);
    return v;
}

uint64_t xrtc_rtx_throttled(const XrtcRtxSender *s) {
    uint64_t v = 0;
    if (s == NULL)
        return 0;
    xrtc_plat_mutex_lock((XrtcPlatMutex *)&s->mu);
    v = s->throttled;
    xrtc_plat_mutex_unlock((XrtcPlatMutex *)&s->mu);
    return v;
}
