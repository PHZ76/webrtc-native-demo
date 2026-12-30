// rtp_receiver.c — 单 SSRC RTP 接收链实现。
// 负责 RTX OSN 还原、TWCC/OWD 记录、JitterBuffer 组帧、NACK 节流与 RR 统计；
// 不自建线程，由 ICE I/O 线程串行驱动收包和 NACK 扫描。

#include "rtp/rtp_receiver.h"

#include <stdlib.h>
#include <string.h>

#include "util/io_buffer.h"
#include "util/log.h"
#include "platform/plat_thread.h"
#include "platform/plat_time.h"
#include "rtp/jitter_buffer.h"

#define XRTC_NACK_MAX_SEQS 64u
// NACK 状态表容量，取扫描上限 2 倍。
#define XRTC_NACK_STATE_CAP 128u

// NACK 节流参数。
#define XRTC_NACK_DELAY_MS 20u      // 给乱序 20ms
#define XRTC_NACK_MIN_RETRY_MS 20u
#define XRTC_NACK_MIN_DEADLINE_MS 500u
#define XRTC_NACK_MAX_RETRIES 5u
#define XRTC_NACK_DEFAULT_RTT_MS 100u

// RFC 3550 A.1 序列统计参数。
#define XRTC_MAX_DROPOUT 3000u
#define XRTC_MAX_MISORDER 100u

// NACK 重试状态。
typedef struct XrtcNackState {
    uint16_t seq;
    uint64_t first_seen_ms;
    uint64_t last_sent_ms;
    uint8_t retries;
    bool occupied;
} XrtcNackState;

struct XrtcRtpReceiver {
    XrtcJbKind kind;
    uint32_t ssrc; // I/O 线程读写（学习模式首包写入）；读取侧容忍竞态
    uint8_t payload_type;
    uint32_t rtx_ssrc;
    uint8_t rtx_payload_type;
    uint32_t clock_rate;

    // RTP 时间戳 → 流内毫秒换算（上抛 Frame.timestamp 用）：首帧 RTP
    // 时间戳为原点，用 int32 差处理 32 位回绕。仅 I/O 线程（组帧回调）访问。
    bool rx_ts_inited;
    uint32_t rx_ts_origin;

    XrtcJitterBuffer *jb;

    XrtcRtpRxOnFrameFn on_frame_fn;
    void *on_frame_user;
    XrtcRtpRxOnNackFn on_nack_fn;
    void *on_nack_user;
    XrtcPlatMutex callback_mu;

    XrtcNackState nack_states[XRTC_NACK_STATE_CAP];
    XrtcPlatMutex nack_mu;
    bool nack_enabled;
    uint32_t nack_rtt_ms;

    // I/O 线程更新的接收计数器。
    uint32_t packets_received;
    uint32_t bytes_received;
    uint64_t nack_sent;

    // TWCC 到达时间反馈：扩展 id 与回调都只在 ICE I/O 线程配置/使用。
    uint8_t twcc_ext_id;
    XrtcRtpRxOnTwccFn on_twcc_received_fn;
    void *on_twcc_received_user;
    // abs-send-time 扩展 id；仅 I/O 线程使用，配合 OWD 统计。
    uint8_t abs_send_time_ext_id;

    // 收包流水线统计（仅 I/O 线程）。
    uint64_t rxstat_pkts;       // 进入本接收器的包（含 RTX）
    uint64_t rxstat_rtx;        // 其中 RTX 重传包
    uint64_t rxstat_pt_reject;  // PT/SSRC 不匹配丢弃
    uint64_t rxstat_jb_reject;  // jb Push 返回 false（重复/过期）
    uint64_t rxstat_start_ms;
    // 单向延迟 OWD 统计（仅 I/O 线程）。
    double stat_owd_sum;
    double stat_owd_min;
    double stat_owd_max;
    uint32_t stat_owd_n;

    // RR 序列统计（RFC 3550 A.1）与窗口级 QoS 统计，stats_mu 保护。
    XrtcPlatMutex stats_mu;
    bool seq_stats_initialized;
    uint16_t base_seq;
    uint16_t max_seq;
    uint32_t cycles;
    uint32_t media_packets_received;
    uint32_t interval_expected_base;
    uint32_t interval_received_base;
    bool window_initialized;
    uint32_t window_ext_highest_base;
    uint32_t window_received_base;
    uint32_t window_disordered;
    uint64_t window_jb_dropped_base;
    // JitterBuffer 丢弃累计：I/O 线程在 on_dropped 回调写，监控线程读
    // （读取走 stats_mu 快照）。
    uint64_t jb_dropped_total;
};

// ---- 内部辅助前置声明 ----
static void rx_update_seq_stats(XrtcRtpReceiver *r, uint16_t seq);
static void rx_update_nack_tracker(XrtcRtpReceiver *r, uint64_t now_ms);

// NACK 状态表查找/插入（固定数组线性查找）。表满返回 NULL。须持 nack_mu。
static XrtcNackState *rx_nack_state_get(XrtcRtpReceiver *r, uint16_t seq) {
    XrtcNackState *empty_slot = NULL;
    for (uint32_t i = 0; i < XRTC_NACK_STATE_CAP; ++i) {
        XrtcNackState *st = &r->nack_states[i];
        if (st->occupied && st->seq == seq)
            return st;
        if (!st->occupied && empty_slot == NULL)
            empty_slot = st;
    }
    if (empty_slot != NULL) {
        empty_slot->occupied = true;
        empty_slot->seq = seq;
        empty_slot->first_seen_ms = 0;
        empty_slot->last_sent_ms = 0;
        empty_slot->retries = 0;
    }
    return empty_slot;
}

// 诊断开关：XRTC_TWCC_TRACE=1 时逐包打印到达/发送时刻。
static bool rx_twcc_trace_enabled(void) {
    static int enabled = -1;
    if (enabled < 0) {
        const char *v = getenv("XRTC_TWCC_TRACE");
        enabled = (v != NULL && v[0] == '1') ? 1 : 0;
    }
    return enabled == 1;
}

// JB 丢帧回调：累计会话级丢弃数。
static void rx_on_frame_dropped(uint16_t first, uint16_t last,
                                uint32_t rtp_timestamp, void *user) {
    (void)rtp_timestamp;
    XrtcRtpReceiver *r = (XrtcRtpReceiver *)user;
    XRTC_LOGD("rcv: frame dropped ssrc=%u seq=[%u..%u]", r->ssrc, first,
              last);
    // 闭区间 [first, last] 的包数；16 位序号回绕由模差 +1 处理。
    const uint32_t dropped = (uint32_t)(uint16_t)(last - first) + 1u;
    xrtc_plat_mutex_lock(&r->stats_mu);
    r->jb_dropped_total += dropped;
    xrtc_plat_mutex_unlock(&r->stats_mu);
}

// JB 组帧回调：换算流内毫秒时间戳后上抛。
static void rx_on_frame_ready(const uint8_t *data, uint32_t size,
                              uint32_t rtp_ts, bool is_keyframe, void *user) {
    XrtcRtpReceiver *r = (XrtcRtpReceiver *)user;
    xrtc_plat_mutex_lock(&r->callback_mu);
    XrtcRtpRxOnFrameFn cb = r->on_frame_fn;
    void *cb_user = r->on_frame_user;
    xrtc_plat_mutex_unlock(&r->callback_mu);
    if (cb == NULL)
        return;
    XrtcFrame f;
    memset(&f, 0, sizeof(f));
    f.data = data;
    f.size = size;
    f.is_keyframe = is_keyframe;
    f.kind = (XrtcMediaKind)r->kind;
    f.ssrc = r->ssrc;
    f.payload_type = r->payload_type;
    // 把线上 RTP 时间戳换算为流内单调毫秒（首帧为原点，int32 差处理
    // 32 位回绕），外部不感知 RTP 时钟单位。
    if (!r->rx_ts_inited) {
        r->rx_ts_origin = rtp_ts;
        r->rx_ts_inited = true;
    }
    const int64_t delta = (int64_t)(int32_t)(rtp_ts - r->rx_ts_origin);
    f.timestamp = delta > 0 ? ((uint64_t)delta * 1000ULL) / r->clock_rate : 0u;
    cb(&f, cb_user);
}

XrtcRtpReceiver *xrtc_rtp_receiver_create(XrtcJbKind kind, uint32_t ssrc,
                                          uint8_t payload_type,
                                          uint32_t clock_rate) {
    XrtcRtpReceiver *r = (XrtcRtpReceiver *)calloc(1, sizeof(*r));
    if (r == NULL)
        return NULL;
    r->kind = kind;
    r->ssrc = ssrc;
    r->payload_type = payload_type;
    r->clock_rate = clock_rate == 0u
        ? (kind == XRTC_JB_VIDEO ? 90000u : 48000u)
        : clock_rate;
    r->nack_rtt_ms = XRTC_NACK_DEFAULT_RTT_MS;
    xrtc_plat_mutex_init(&r->callback_mu);
    xrtc_plat_mutex_init(&r->nack_mu);
    xrtc_plat_mutex_init(&r->stats_mu);
    // 音频窗口默认 200ms、视频默认 1s，由各自 JitterBuffer 实现决定（传 0）。
    // packet_destroy 传 NULL：默认 deinit+free（本模块按堆分配包）。
    r->jb = xrtc_jb_create(kind, r->clock_rate, 0, NULL, NULL);
    if (r->jb == NULL) {
        xrtc_rtp_receiver_destroy(r);
        return NULL;
    }
    xrtc_jb_set_on_frame_dropped(r->jb, rx_on_frame_dropped, r);
    xrtc_jb_set_on_frame_ready(r->jb, rx_on_frame_ready, r);
    return r;
}

void xrtc_rtp_receiver_destroy(XrtcRtpReceiver *r) {
    if (r == NULL)
        return;
    xrtc_jb_destroy(r->jb);
    xrtc_plat_mutex_deinit(&r->callback_mu);
    xrtc_plat_mutex_deinit(&r->nack_mu);
    xrtc_plat_mutex_deinit(&r->stats_mu);
    free(r);
}

void xrtc_rtp_receiver_configure_rtx(XrtcRtpReceiver *r, uint32_t rtx_ssrc,
                                     uint8_t rtx_payload_type) {
    r->rtx_ssrc = rtx_ssrc;
    r->rtx_payload_type = rtx_payload_type;
}

void xrtc_rtp_receiver_set_on_frame(XrtcRtpReceiver *r,
                                    XrtcRtpRxOnFrameFn fn, void *user) {
    xrtc_plat_mutex_lock(&r->callback_mu);
    r->on_frame_fn = fn;
    r->on_frame_user = user;
    xrtc_plat_mutex_unlock(&r->callback_mu);
}

void xrtc_rtp_receiver_set_nack_handler(XrtcRtpReceiver *r,
                                        XrtcRtpRxOnNackFn fn, void *user) {
    xrtc_plat_mutex_lock(&r->callback_mu);
    r->on_nack_fn = fn;
    r->on_nack_user = user;
    xrtc_plat_mutex_unlock(&r->callback_mu);
}

void xrtc_rtp_receiver_set_nack_enabled(XrtcRtpReceiver *r, bool enabled) {
    r->nack_enabled = enabled;
}

void xrtc_rtp_receiver_set_nack_rtt_ms(XrtcRtpReceiver *r, uint32_t rtt_ms) {
    r->nack_rtt_ms = rtt_ms;
}

void xrtc_rtp_receiver_set_twcc_ext_id(XrtcRtpReceiver *r, uint8_t ext_id) {
    r->twcc_ext_id = ext_id;
}

void xrtc_rtp_receiver_set_abs_send_time_ext_id(XrtcRtpReceiver *r,
                                                uint8_t ext_id) {
    r->abs_send_time_ext_id = ext_id;
}

void xrtc_rtp_receiver_set_on_twcc_received(XrtcRtpReceiver *r,
                                            XrtcRtpRxOnTwccFn fn,
                                            void *user) {
    r->on_twcc_received_fn = fn;
    r->on_twcc_received_user = user;
}

// 收包流水线统计：每秒一行（仅 I/O 线程）。
static void rx_maybe_log_stats(XrtcRtpReceiver *r) {
    const uint64_t now = xrtc_plat_time_ms();
    if (r->rxstat_start_ms == 0u) {
        r->rxstat_start_ms = now;
        return;
    }
    const uint64_t elapsed = now - r->rxstat_start_ms;
    if (elapsed < 1000u)
        return;
    if (r->stat_owd_n > 0u) {
        XRTC_LOGI("rcv stats: %s ssrc=%u +%llu pkts (+%llu rtx) "
                  "pt_reject=%llu jb_reject=%llu owd min=%.1f avg=%.1f "
                  "max=%.1f ms (n=%u)",
                  r->kind == XRTC_JB_VIDEO ? "video" : "audio", r->ssrc,
                  (unsigned long long)r->rxstat_pkts,
                  (unsigned long long)r->rxstat_rtx,
                  (unsigned long long)r->rxstat_pt_reject,
                  (unsigned long long)r->rxstat_jb_reject,
                  r->stat_owd_min, r->stat_owd_sum / r->stat_owd_n,
                  r->stat_owd_max, r->stat_owd_n);
    } else {
        XRTC_LOGI("rcv stats: %s ssrc=%u +%llu pkts (+%llu rtx) "
                  "pt_reject=%llu jb_reject=%llu",
                  r->kind == XRTC_JB_VIDEO ? "video" : "audio", r->ssrc,
                  (unsigned long long)r->rxstat_pkts,
                  (unsigned long long)r->rxstat_rtx,
                  (unsigned long long)r->rxstat_pt_reject,
                  (unsigned long long)r->rxstat_jb_reject);
    }
    r->rxstat_pkts = 0;
    r->rxstat_rtx = 0;
    r->rxstat_pt_reject = 0;
    r->rxstat_jb_reject = 0;
    r->rxstat_start_ms = now;
    r->stat_owd_sum = 0.0;
    r->stat_owd_min = 0.0;
    r->stat_owd_max = 0.0;
    r->stat_owd_n = 0;
}

// 记录 TWCC 到达（transport 级信息，必须先于媒体 SSRC/PT 过滤）。
static void rx_record_twcc_arrival(XrtcRtpReceiver *r, const uint8_t *data,
                                   uint32_t len, uint32_t pkt_ssrc,
                                   uint8_t pkt_pt) {
    if (r->twcc_ext_id == 0u || r->on_twcc_received_fn == NULL)
        return;
    // mediasoup 的 BWE probe 使用独立的 SSRC=1234、PT=127；若在媒体过滤后
    // 才记录，probe 永远没有到达反馈，对端只能确认当前媒体码率，无法探测
    // 更高带宽。
    uint16_t twcc_seq = 0;
    if (!xrtc_rtp_parse_twcc_seq(data, len, r->twcc_ext_id, &twcc_seq))
        return;
    const uint64_t arrival_us = xrtc_plat_time_us();
    r->on_twcc_received_fn(twcc_seq, arrival_us, pkt_ssrc,
                           r->on_twcc_received_user);
    if (rx_twcc_trace_enabled()) {
        // 逐包追踪：到达时刻与对端 abs-send-time（us），音频无该扩展记 -1。
        int64_t abs_us = -1;
        if (r->abs_send_time_ext_id != 0u) {
            uint32_t abs24 = 0;
            if (xrtc_rtp_parse_abs_send_time24(data, len,
                                               r->abs_send_time_ext_id,
                                               &abs24)) {
                abs_us = (int64_t)((uint64_t)abs24 * 1000000ULL / 262144ULL);
            }
        }
        XRTC_LOGI("twcc trace: %s seq=%u arrival_us=%llu abs_us=%lld ssrc=%u "
                  "pt=%u",
                  r->kind == XRTC_JB_VIDEO ? "video" : "audio",
                  (unsigned)twcc_seq,
                  (unsigned long long)arrival_us,
                  (long long)abs_us, pkt_ssrc, (unsigned)pkt_pt);
    }
}

// SSRC/PT 过滤与学习模式（首包接受任何 SSRC，之后须一致）。
static bool rx_pass_ssrc_pt_filter(XrtcRtpReceiver *r, uint32_t pkt_ssrc,
                                   uint8_t pkt_pt, bool is_rtx) {
    if (!is_rtx && pkt_pt != r->payload_type) {
        ++r->rxstat_pt_reject;
        return false;
    }
    if (!is_rtx && r->ssrc != 0u && pkt_ssrc != r->ssrc) {
        ++r->rxstat_pt_reject;
        static uint32_t ssrc_mismatch_logs = 0;
        if (ssrc_mismatch_logs++ < 8u) {
            XRTC_LOGW("rcv: ssrc mismatch expect=%u got=%u pt=%u",
                      r->ssrc, pkt_ssrc, (unsigned)r->payload_type);
        }
        return false;
    }
    if (r->ssrc == 0u && is_rtx)
        return false;
    if (r->ssrc == 0u)
        r->ssrc = pkt_ssrc; // 学习首包 SSRC。
    return true;
}

// abs-send-time 单向延迟（OWD）统计：abs24 为 6bit 秒 + 18bit 小数（64s
// 回绕），与本地到达时刻求差并折叠到 ±32s。两侧时钟的恒定偏移不影响
// 趋势判断。
static void rx_record_one_way_delay(XrtcRtpReceiver *r, const uint8_t *data,
                                    uint32_t len) {
    if (r->abs_send_time_ext_id == 0u)
        return;
    uint32_t abs24 = 0;
    if (!xrtc_rtp_parse_abs_send_time24(data, len, r->abs_send_time_ext_id,
                                        &abs24))
        return;
    const double send_ms = (double)abs24 * 1000.0 / 262144.0;
    const double arrival_ms = (double)(xrtc_plat_time_ms() % 64000ULL);
    double owd = arrival_ms - send_ms;
    if (owd > 32000.0) {
        owd -= 64000.0;
    } else if (owd < -32000.0) {
        owd += 64000.0;
    }
    if (r->stat_owd_n == 0u) {
        r->stat_owd_min = owd;
        r->stat_owd_max = owd;
    } else {
        if (owd < r->stat_owd_min)
            r->stat_owd_min = owd;
        if (owd > r->stat_owd_max)
            r->stat_owd_max = owd;
    }
    r->stat_owd_sum += owd;
    ++r->stat_owd_n;
}

// RTX 包恢复为原 RTP（剥 OSN、还原 PT/SSRC/序号）；失败返回 NULL。
static XrtcRtpPacket *rx_restore_from_rtx(XrtcRtpReceiver *r,
                                          const uint8_t *data,
                                          uint32_t len) {
    XrtcRtpPacket rtx;
    xrtc_rtp_packet_init(&rtx);
    if (!xrtc_rtp_packet_parse(&rtx, data, len) || rtx.payload_length < 2u)
        return NULL;
    XrtcRtpPacketHeader restored_header = rtx.header;
    restored_header.payload_type = r->payload_type;
    restored_header.sequence_number =
        (uint16_t)(((uint16_t)rtx.payload[0] << 8) |
                   (uint16_t)rtx.payload[1]);
    restored_header.ssrc = r->ssrc;

    XrtcRtpPacket restored;
    xrtc_rtp_packet_init(&restored);
    if (!xrtc_rtp_packet_set(&restored, &restored_header, rtx.payload + 2u,
                             rtx.payload_length - 2u))
        return NULL;
    const uint32_t restored_len = xrtc_rtp_packet_serialized_size(&restored);
    if (restored_len == 0u)
        return NULL;
    uint8_t *raw = (uint8_t *)malloc(restored_len);
    if (raw == NULL)
        return NULL;
    uint32_t actual = restored_len;
    if (!xrtc_rtp_packet_write(&restored, raw, &actual)) {
        free(raw);
        return NULL;
    }
    XrtcRtpPacket *packet = (XrtcRtpPacket *)calloc(1, sizeof(*packet));
    if (packet == NULL) {
        free(raw);
        return NULL;
    }
    xrtc_rtp_packet_init(packet);
    if (!xrtc_rtp_packet_take_raw(packet, raw, actual)) {
        free(raw);
        free(packet);
        return NULL;
    }
    return packet;
}

bool xrtc_rtp_receiver_handle_decrypted(XrtcRtpReceiver *r,
                                        const uint8_t *data, uint32_t len) {
    if (r == NULL || data == NULL || len < 12u)
        return false;
    rx_maybe_log_stats(r);
    // 拷贝为 owned 缓冲：packet take_raw 后由 jb 生命周期管理。
    uint8_t *buf = (uint8_t *)malloc(len);
    if (buf == NULL)
        return false;
    memcpy(buf, data, len);

    const uint32_t pkt_ssrc = xrtc_read_u32be(buf + 8u);
    const uint8_t pkt_pt = buf[1] & 0x7Fu;

    // TWCC 是 transport 级信息，必须先于媒体 SSRC/PT 过滤记录。
    rx_record_twcc_arrival(r, buf, len, pkt_ssrc, pkt_pt);

    // SSRC / PT 过滤（学习模式：首包接受任何 SSRC，但同 Transceiver 内
    // 必须保持一致）。
    const bool is_rtx =
        r->rtx_ssrc != 0u && r->rtx_payload_type != 0u &&
        pkt_ssrc == r->rtx_ssrc && pkt_pt == r->rtx_payload_type;
    ++r->rxstat_pkts;
    if (is_rtx)
        ++r->rxstat_rtx;
    if (!rx_pass_ssrc_pt_filter(r, pkt_ssrc, pkt_pt, is_rtx)) {
        free(buf);
        return false;
    }

    rx_record_one_way_delay(r, buf, len);

    if (is_rtx && (buf[0] & 0x20u) != 0u) {
        XrtcRtpPacket padding;
        xrtc_rtp_packet_init(&padding);
        if (!xrtc_rtp_packet_parse(&padding, buf, len)) {
            free(buf);
            return false;
        }
        if (padding.payload_length == 0u) {
            free(buf);
            return true;
        }
    }

    XrtcRtpPacket *packet = NULL;
    if (is_rtx) {
        packet = rx_restore_from_rtx(r, buf, len);
        free(buf); // RTX 恢复已重建独立缓冲。
        if (packet == NULL)
            return false;
    } else {
        packet = (XrtcRtpPacket *)calloc(1, sizeof(*packet));
        if (packet == NULL) {
            free(buf);
            return false;
        }
        xrtc_rtp_packet_init(packet);
        if (!xrtc_rtp_packet_take_raw(packet, buf, len)) {
            XRTC_LOGW("rcv: rtp parse failed ssrc=%u", r->ssrc);
            free(buf);
            free(packet);
            return false;
        }
    }

    const uint32_t packet_index = r->packets_received++;
    r->bytes_received += len;
    rx_update_seq_stats(r, packet->header.sequence_number);
    if (packet_index == 0u) {
        XRTC_LOGI("rcv: first SRTP packet decrypted kind=%s ssrc=%u pt=%u "
                  "bytes=%u",
                  r->kind == XRTC_JB_VIDEO ? "video" : "audio",
                  pkt_ssrc, (unsigned)r->payload_type, len);
    }

    // 纯 padding 包（如带宽探测包）也正常入 JitterBuffer：序号计入跟踪
    // （避免被当作丢包触发 NACK），组帧时由各 JitterBuffer 实现跳过。
    if (!xrtc_jb_push(r->jb, packet)) {
        ++r->rxstat_jb_reject;
        // Push 未接管所有权：调用方销毁。
        xrtc_rtp_packet_deinit(packet);
        free(packet);
        return false;
    }
    // 缺包的发现时刻必须是 RTP 到达时，而不是下次定时扫描时；否则 20ms
    // reorder grace 会被 50ms 定时器额外放大一轮。
    if (r->nack_enabled)
        rx_update_nack_tracker(r, xrtc_plat_time_ms());
    return true;
}

static void rx_update_nack_tracker(XrtcRtpReceiver *r, uint64_t now_ms) {
    uint16_t missing[XRTC_NACK_MAX_SEQS];
    uint32_t count = 0;
    xrtc_jb_get_missing_seqs(r->jb, missing, XRTC_NACK_MAX_SEQS, &count);
    xrtc_plat_mutex_lock(&r->nack_mu);
    for (uint32_t i = 0; i < count; ++i) {
        XrtcNackState *st = rx_nack_state_get(r, missing[i]);
        if (st != NULL && st->first_seen_ms == 0u)
            st->first_seen_ms = now_ms;
    }
    xrtc_plat_mutex_unlock(&r->nack_mu);
}

void xrtc_rtp_receiver_scan_and_request_nacks(XrtcRtpReceiver *r) {
    if (!r->nack_enabled)
        return;
    xrtc_plat_mutex_lock(&r->callback_mu);
    XrtcRtpRxOnNackFn cb = r->on_nack_fn;
    void *cb_user = r->on_nack_user;
    xrtc_plat_mutex_unlock(&r->callback_mu);
    if (cb == NULL)
        return;
    const uint64_t now = xrtc_plat_time_ms();
    uint32_t rtt32 = r->nack_rtt_ms;
    if (rtt32 < 20u)
        rtt32 = 20u;
    if (rtt32 > 500u)
        rtt32 = 500u;
    const uint64_t rtt_ms = rtt32;
    const uint64_t retry_ms =
        rtt_ms > XRTC_NACK_MIN_RETRY_MS ? rtt_ms : XRTC_NACK_MIN_RETRY_MS;
    // 允许一个 NACK 往返和一个 RTX 返回；同时不能超过 jitter buffer 窗口
    //（音频 200ms，视频 1s），超过窗口的重传回来也已被过期跳过。
    const uint64_t max_deadline_ms = xrtc_jb_max_latency_ms(r->jb);
    uint64_t deadline_ms = rtt_ms * 2u;
    const uint64_t lo = XRTC_NACK_MIN_DEADLINE_MS < max_deadline_ms
        ? XRTC_NACK_MIN_DEADLINE_MS : max_deadline_ms;
    if (deadline_ms < lo)
        deadline_ms = lo;
    if (deadline_ms > max_deadline_ms)
        deadline_ms = max_deadline_ms;
    uint16_t missing[XRTC_NACK_MAX_SEQS];
    uint32_t missing_count = 0;
    xrtc_jb_get_missing_seqs(r->jb, missing, XRTC_NACK_MAX_SEQS,
                             &missing_count);
    uint16_t seqs[XRTC_NACK_MAX_SEQS];
    uint32_t count = 0;
    xrtc_plat_mutex_lock(&r->nack_mu);
    for (uint32_t i = 0; i < missing_count && count < XRTC_NACK_MAX_SEQS;
         ++i) {
        const uint16_t seq = missing[i];
        XrtcNackState *st = rx_nack_state_get(r, seq);
        if (st == NULL)
            continue; // 状态表满：跳过，下轮再试。
        if (st->first_seen_ms == 0u)
            st->first_seen_ms = now;
        const uint64_t age = now - st->first_seen_ms;
        if (age < XRTC_NACK_DELAY_MS || age > deadline_ms ||
            st->retries >= XRTC_NACK_MAX_RETRIES ||
            (st->last_sent_ms != 0u &&
             now - st->last_sent_ms < retry_ms)) {
            continue;
        }
        seqs[count++] = seq;
        st->last_sent_ms = now;
        ++st->retries;
    }
    // 清理：不在 missing 列表或已超 deadline 的条目。
    for (uint32_t i = 0; i < XRTC_NACK_STATE_CAP; ++i) {
        XrtcNackState *st = &r->nack_states[i];
        if (!st->occupied)
            continue;
        bool still_missing = false;
        for (uint32_t j = 0; j < missing_count; ++j) {
            if (missing[j] == st->seq) {
                still_missing = true;
                break;
            }
        }
        if (!still_missing ||
            now - st->first_seen_ms > deadline_ms) {
            st->occupied = false;
        }
    }
    xrtc_plat_mutex_unlock(&r->nack_mu);
    if (count != 0u) {
        r->nack_sent += count;
        cb(r->ssrc, seqs, count, cb_user);
    }
}

uint32_t xrtc_rtp_receiver_ssrc(const XrtcRtpReceiver *r) {
    return r->ssrc;
}

XrtcJbKind xrtc_rtp_receiver_kind(const XrtcRtpReceiver *r) {
    return r->kind;
}

uint32_t xrtc_rtp_receiver_packets_received(const XrtcRtpReceiver *r) {
    return r->packets_received;
}

uint32_t xrtc_rtp_receiver_bytes_received(const XrtcRtpReceiver *r) {
    return r->bytes_received;
}

double xrtc_rtp_receiver_jitter(const XrtcRtpReceiver *r) {
    return r->jb != NULL ? xrtc_jb_jitter(r->jb) : 0.0;
}

uint64_t xrtc_rtp_receiver_nack_sent(const XrtcRtpReceiver *r) {
    return r->nack_sent;
}

static void rx_update_seq_stats(XrtcRtpReceiver *r, uint16_t seq) {
    xrtc_plat_mutex_lock(&r->stats_mu);
    if (!r->seq_stats_initialized) {
        r->base_seq = seq;
        r->max_seq = seq;
        r->cycles = 0;
        r->seq_stats_initialized = true;
    } else {
        // RFC 3550 A.1：udelta 为模 2^16 的前向距离。
        const uint16_t udelta = (uint16_t)(seq - r->max_seq);
        if (udelta < XRTC_MAX_DROPOUT) {
            if (seq < r->max_seq)
                r->cycles += 65536u; // 回绕
            r->max_seq = seq;
        } else if ((uint32_t)udelta <= 65535u - XRTC_MAX_MISORDER) {
            // 乱序或重复包，不推进 max_seq。
            // 乱序（不含重复）计入窗口 QoS：seq 严格小于已见最大序号。
            if (seq < r->max_seq)
                ++r->window_disordered;
        } else {
            // 大跳变：视为源重启，重新建立基准。
            r->base_seq = seq;
            r->max_seq = seq;
            r->cycles = 0;
            r->media_packets_received = 0;
            r->interval_expected_base = 0;
            r->interval_received_base = 0;
            // 窗口基准同步作废：旧序号空间的区间差已无意义，下次采集重建。
            r->window_initialized = false;
            r->window_disordered = 0;
        }
    }
    ++r->media_packets_received;
    xrtc_plat_mutex_unlock(&r->stats_mu);
}

void xrtc_rtp_receiver_collect_rr_stats(XrtcRtpReceiver *r,
                                        XrtcRtpRrStats *out) {
    memset(out, 0, sizeof(*out));
    xrtc_plat_mutex_lock(&r->stats_mu);
    if (r->seq_stats_initialized) {
        out->initialized = true;
        const uint32_t ext_highest = r->cycles + r->max_seq;
        out->extended_highest_sequence = ext_highest;
        const uint32_t expected = ext_highest - r->base_seq + 1u;
        out->cumulative_packets_lost =
            (int32_t)(expected - r->media_packets_received);
        const uint32_t expected_interval =
            expected - r->interval_expected_base;
        const uint32_t received_interval =
            r->media_packets_received - r->interval_received_base;
        const int32_t lost_interval =
            (int32_t)(expected_interval - received_interval);
        out->fraction_lost = (expected_interval == 0u || lost_interval <= 0)
            ? 0u
            : (uint8_t)((lost_interval << 8) / (int32_t)expected_interval);
        r->interval_expected_base = expected;
        r->interval_received_base = r->media_packets_received;
        const double jitter = xrtc_rtp_receiver_jitter(r);
        out->jitter = jitter > 0.0 ? (uint32_t)(jitter + 0.5) : 0u;
    }
    xrtc_plat_mutex_unlock(&r->stats_mu);
}

void xrtc_rtp_receiver_take_window_stats(XrtcRtpReceiver *r,
                                         XrtcRtpWindowStats *out) {
    memset(out, 0, sizeof(*out));
    xrtc_plat_mutex_lock(&r->stats_mu);
    const uint64_t jb_dropped_total = r->jb_dropped_total;
    if (!r->seq_stats_initialized) {
        // 从未收到过包：建立基准等待下个窗口，不产出指标。
        r->window_initialized = false;
        out->jb_dropped = jb_dropped_total - r->window_jb_dropped_base;
        r->window_jb_dropped_base = jb_dropped_total;
        xrtc_plat_mutex_unlock(&r->stats_mu);
        return;
    }
    const uint32_t ext_highest = r->cycles + r->max_seq;
    if (!r->window_initialized) {
        // 首次采集：仅建立窗口基准，本窗口不计算丢包率（区间长度为 0）。
        r->window_initialized = true;
        r->window_ext_highest_base = ext_highest;
        r->window_received_base = r->media_packets_received;
        r->window_jb_dropped_base = jb_dropped_total;
        r->window_disordered = 0;
        out->initialized = false;
        out->jitter_ms = xrtc_rtp_receiver_jitter(r);
        xrtc_plat_mutex_unlock(&r->stats_mu);
        return;
    }
    out->initialized = true;
    // 序号回绕后 ext_highest 单调不减；源重启会把 window_initialized 置
    // false。
    const uint32_t expected =
        ext_highest >= r->window_ext_highest_base
            ? ext_highest - r->window_ext_highest_base : 0u;
    const uint32_t received =
        r->media_packets_received >= r->window_received_base
            ? r->media_packets_received - r->window_received_base : 0u;
    out->expected = expected;
    out->received = received;
    out->disordered = r->window_disordered;
    out->jb_dropped = jb_dropped_total >= r->window_jb_dropped_base
        ? jb_dropped_total - r->window_jb_dropped_base : 0u;
    if (expected > 0u) {
        const int64_t lost = (int64_t)expected - (int64_t)received;
        double ratio = (double)(lost > 0 ? lost : 0) / (double)expected;
        if (ratio < 0.0)
            ratio = 0.0;
        if (ratio > 1.0)
            ratio = 1.0;
        out->loss_ratio = ratio;
    }
    out->jitter_ms = xrtc_rtp_receiver_jitter(r);
    // 推进窗口基准，开始下一区间。
    r->window_ext_highest_base = ext_highest;
    r->window_received_base = r->media_packets_received;
    r->window_jb_dropped_base = jb_dropped_total;
    r->window_disordered = 0;
    xrtc_plat_mutex_unlock(&r->stats_mu);
}

uint64_t xrtc_rtp_receiver_jb_dropped_total(const XrtcRtpReceiver *r) {
    // 非 const 语义简化：快照读取不加锁（64 位对齐读在目标平台上原子）。
    return r->jb_dropped_total;
}
