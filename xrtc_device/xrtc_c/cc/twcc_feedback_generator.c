// twcc_feedback_generator.c — 接收端 TWCC 反馈生成器实现。
// 按 draft-holmer-rmcat-transport-wide-cc-extensions-01 §3.1 编码 RTCP
// RTPFB(FMT=15, PT=205)，以 64ms 参考时刻 + 250us 增量记录到达时间。

#include "cc/twcc_feedback_generator.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "util/log.h"
#include "platform/plat_thread.h"
#include "platform/plat_time.h"

#define XRTC_TWCC_FB_INTERVAL_MS 50u
#define XRTC_TWCC_FB_PACKET_THRESHOLD 20u
// 单条 feedback 覆盖的最大状态数（也决定大包增量时的最大包体）。
#define XRTC_TWCC_MAX_WINDOW 200u
// 相邻到达序号前向跳变超过该值视为源重启，丢弃旧缓冲重新建立基准。
#define XRTC_TWCC_MAX_SEQ_JUMP 1000u
// 未上报到达记录缓冲上限。
#define XRTC_TWCC_PENDING_CAP 512u

// 状态符号：0 = 未收到；1 = 收到、小增量；2 = 收到、大/负增量。
#define XRTC_TWCC_SYM_NOT_RECEIVED 0u
#define XRTC_TWCC_SYM_SMALL_DELTA 1u
#define XRTC_TWCC_SYM_LARGE_DELTA 2u

// 组包缓冲上限：定长 20 + chunks(2*ceil(200/7)=58) + deltas(2*200) + pad。
#define XRTC_TWCC_PKT_CAP 512u

typedef struct XrtcTwccPendingEntry {
    uint16_t seq;
    uint64_t arrival_us;
} XrtcTwccPendingEntry;

struct XrtcTwccFbGen {
    XrtcPlatMutex mu;
    XrtcRtcpSendFn send_fn;
    void *send_user;
    uint32_t sender_ssrc;
    // feedback 的 media source SSRC：取最近收到包的 SSRC。
    uint32_t media_ssrc;
    uint8_t feedback_count;
    uint64_t last_feedback_ms;
    bool has_feedback_time;
    bool has_next_seq;
    uint16_t next_seq; // 上次反馈范围的下一序号，按 16 位回绕
    // 未上报的到达记录（seq, arrival_us），按序号排序，同序号保持到达顺序。
    XrtcTwccPendingEntry pending[XRTC_TWCC_PENDING_CAP];
    uint32_t pending_count;

    // 诊断：每秒汇总回报给对端的到达增量形态（mu 内维护）。
    uint64_t stat_feedbacks;
    uint64_t stat_packets;
    uint64_t stat_neg;
    double stat_max_delta_ms;
    double stat_sum_delta_ms;
    uint64_t stat_start_ms;
};

static void twcc_write_u24be(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 16) & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)(v & 0xFFu);
}

// 诊断开关：XRTC_TWCC_TRACE=1 时打印每条反馈的边界信息。
static bool twcc_trace_enabled(void) {
    static int enabled = -1;
    if (enabled < 0) {
        const char *v = getenv("XRTC_TWCC_TRACE");
        enabled = (v != NULL && v[0] == '1') ? 1 : 0;
    }
    return enabled == 1;
}

XrtcTwccFbGen *xrtc_twcc_fb_create(void) {
    XrtcTwccFbGen *g = (XrtcTwccFbGen *)calloc(1, sizeof(*g));
    if (g == NULL)
        return NULL;
    xrtc_plat_mutex_init(&g->mu);
    return g;
}

void xrtc_twcc_fb_destroy(XrtcTwccFbGen *g) {
    if (g == NULL)
        return;
    xrtc_plat_mutex_deinit(&g->mu);
    free(g);
}

void xrtc_twcc_fb_set_send(XrtcTwccFbGen *g, XrtcRtcpSendFn fn, void *user) {
    xrtc_plat_mutex_lock(&g->mu);
    g->send_fn = fn;
    g->send_user = user;
    xrtc_plat_mutex_unlock(&g->mu);
}

void xrtc_twcc_fb_set_sender_ssrc(XrtcTwccFbGen *g, uint32_t ssrc) {
    xrtc_plat_mutex_lock(&g->mu);
    g->sender_ssrc = ssrc;
    xrtc_plat_mutex_unlock(&g->mu);
}

void xrtc_twcc_fb_add_packet(XrtcTwccFbGen *g, uint16_t sequence,
                             uint64_t arrival_us, uint32_t media_ssrc) {
    xrtc_plat_mutex_lock(&g->mu);
    g->media_ssrc = media_ssrc; // 与 libwebrtc 一致：取最近收到包的 SSRC。
    if (g->pending_count > 0u) {
        const uint16_t jump =
            (uint16_t)(sequence - g->pending[g->pending_count - 1u].seq);
        if (jump > XRTC_TWCC_MAX_SEQ_JUMP && jump < 0x8000u) {
            // 前向大跳变：视为源重启，旧缓冲的丢包信息已无意义。
            g->pending_count = 0;
            g->has_next_seq = false;
        }
    }
    if (g->pending_count < XRTC_TWCC_PENDING_CAP) {
        // 批首也可能乱序。保持序号有序，正常顺序到达时无需移动。
        uint32_t pos = g->pending_count;
        while (pos > 0 && (uint16_t)(sequence - g->pending[pos - 1].seq) >= 0x8000u) {
            g->pending[pos] = g->pending[pos - 1];
            --pos;
        }
        g->pending[pos].seq = sequence;
        g->pending[pos].arrival_us = arrival_us;
        ++g->pending_count;
    } else {
        // 固定容量满：丢弃新条目（MaybeGenerate 的 window_full 触发条件
        // 通常先一步消化缓冲；走到这里说明发送回调长期缺失）。
        XRTC_LOGW("twcc fb: pending full, drop seq=%u", sequence);
    }
    xrtc_plat_mutex_unlock(&g->mu);
}

// 追加 run length chunk。
static uint32_t twcc_append_run_length(uint8_t *out, uint32_t out_cap,
                                       uint8_t symbol, uint32_t count) {
    uint32_t n = 0;
    while (count > 0u && n + 2u <= out_cap) {
        const uint32_t run = count < 8191u ? count : 8191u;
        // run length chunk：T=0(1bit) + 符号(2bit) + 长度(13bit)。
        const uint16_t chunk = (uint16_t)(((uint16_t)symbol << 13) |
                                          (uint16_t)run);
        out[n] = (uint8_t)(chunk >> 8);
        out[n + 1u] = (uint8_t)(chunk & 0xFFu);
        n += 2u;
        count -= run;
    }
    return n;
}

// 诊断：每秒汇总到达增量统计（须持锁调用）。
static void twcc_maybe_log_stats_locked(XrtcTwccFbGen *g) {
    const uint64_t now = xrtc_plat_time_ms();
    if (g->stat_start_ms == 0u) {
        g->stat_start_ms = now;
        return;
    }
    const uint64_t elapsed = now - g->stat_start_ms;
    if (elapsed < 1000u)
        return;
    const double avg = g->stat_packets > 0u
        ? g->stat_sum_delta_ms / (double)g->stat_packets : 0.0;
    XRTC_LOGI("twcc fb stats: +%llu feedbacks +%llu pkts avg_delta=%.2fms "
              "max_delta=%.1fms neg=%llu",
              (unsigned long long)g->stat_feedbacks,
              (unsigned long long)g->stat_packets,
              avg, g->stat_max_delta_ms,
              (unsigned long long)g->stat_neg);
    g->stat_feedbacks = 0;
    g->stat_packets = 0;
    g->stat_neg = 0;
    g->stat_max_delta_ms = 0.0;
    g->stat_sum_delta_ms = 0.0;
    g->stat_start_ms = now;
}

// 在锁内构造一条 feedback；pending 为空时返回 false，成功后移除已覆盖条目。
static bool twcc_build_packet_locked(XrtcTwccFbGen *g, uint8_t *out,
                                     uint32_t *out_len) {
    if (g->pending_count == 0u)
        return false;
    const uint16_t first_seq = g->pending[0].seq;
    // 跨批缺口单独编码成一个丢包 run。大跳变按源重启处理。
    const uint16_t gap = (uint16_t)(first_seq - g->next_seq);
    const uint16_t leading = g->has_next_seq && gap < XRTC_TWCC_MAX_SEQ_JUMP
                                 ? gap : 0;
    const uint16_t base_seq = (uint16_t)(first_seq - leading);

    // 将到达记录映射到 [0, kMaxWindow) 的状态窗口；窗口外条目留待下一条。
    // seen/arrival_by_offset 以序号 offset 为索引记录“首次到达”，重复序号
    // 直接去重（保留首个到达时刻）；delta 随后按 offset 升序（序号顺序）
    // 生成，符合协议对 delta 顺序的要求。
    uint8_t symbols[XRTC_TWCC_MAX_WINDOW];
    memset(symbols, XRTC_TWCC_SYM_NOT_RECEIVED, sizeof(symbols));
    uint8_t seen[XRTC_TWCC_MAX_WINDOW];
    memset(seen, 0, sizeof(seen));
    uint64_t arrival_by_offset[XRTC_TWCC_MAX_WINDOW];
    uint32_t symbols_count = 0;
    uint32_t received_count = 0;
    uint32_t consumed = 0;
    for (uint32_t i = 0; i < g->pending_count; ++i) {
        const uint16_t offset = (uint16_t)(g->pending[i].seq - first_seq);
        if (offset >= XRTC_TWCC_MAX_WINDOW)
            break; // 超出窗口，连同后续条目一起留给下次。
        if (offset >= symbols_count)
            symbols_count = offset + 1u;
        if (!seen[offset]) {
            seen[offset] = 1u;
            arrival_by_offset[offset] = g->pending[i].arrival_us;
            ++received_count;
        }
        ++consumed; // 重复序号按首个到达时刻计，重复条目直接吞掉。
    }
    if (received_count == 0u) {
        // 移除已消费条目。
        memmove(g->pending, g->pending + consumed,
                (g->pending_count - consumed) * sizeof(g->pending[0]));
        g->pending_count -= consumed;
        return false;
    }
    const uint32_t status_count = symbols_count + leading;

    // 按序号顺序计算各到达包的增量并确定符号。
    int32_t deltas[XRTC_TWCC_MAX_WINDOW]; // 250us 单位，按已收符号顺序
    bool has_large = false;
    // 首包增量必须相对参考时刻（向下取整到 64ms 边界），而不是 0：否则每批
    // 反馈的首包到达时间被随机提前 0~64ms，对端 GCC 的延迟估计在每个反馈
    // 边界都被污染，表现为无丢包却持续误判拥塞。
    // offset 0 必为已收（first_seq 即 pending[0]），arrival_by_offset[0] 有效。
    uint64_t prev_us = (arrival_by_offset[0] / 64000ULL) * 64000ULL;
    uint32_t delta_count = 0;
    for (uint32_t offset = 0; offset < symbols_count; ++offset) {
        if (!seen[offset])
            continue;
        const int64_t diff_us = (int64_t)arrival_by_offset[offset] -
                                (int64_t)prev_us;
        prev_us = arrival_by_offset[offset];
        const int64_t units = diff_us >= 0
            ? (diff_us + 125) / 250
            : -((-diff_us + 125) / 250);
        int64_t clamped = units;
        if (clamped > 32767)
            clamped = 32767;
        if (clamped < -32768)
            clamped = -32768;
        deltas[delta_count++] = (int32_t)clamped;
        if (deltas[delta_count - 1u] < 0 || deltas[delta_count - 1u] > 255) {
            symbols[offset] = XRTC_TWCC_SYM_LARGE_DELTA;
            has_large = true;
        } else {
            symbols[offset] = XRTC_TWCC_SYM_SMALL_DELTA;
        }
    }

    // chunk 编码。
    uint8_t chunks[64];
    uint32_t chunk_len = twcc_append_run_length(
        chunks, sizeof(chunks), XRTC_TWCC_SYM_NOT_RECEIVED, leading);
    bool all_same = true;
    for (uint32_t i = 1u; i < symbols_count; ++i) {
        if (symbols[i] != symbols[0]) {
            all_same = false;
            break;
        }
    }
    if (all_same) {
        chunk_len += twcc_append_run_length(chunks + chunk_len,
                                            sizeof(chunks) - chunk_len,
                                            symbols[0], symbols_count);
    } else if (has_large) {
        for (uint32_t i = 0; i < symbols_count && chunk_len + 2u <= sizeof(chunks);
             i += 7u) {
            uint16_t chunk = (uint16_t)((1u << 15) | (1u << 14)); // T=1, S=1
            for (uint32_t j = 0; j < 7u; ++j) {
                const uint8_t s =
                    (i + j < symbols_count) ? symbols[i + j] : 0u;
                chunk |= (uint16_t)((uint16_t)s << ((6u - j) * 2u));
            }
            chunks[chunk_len] = (uint8_t)(chunk >> 8);
            chunks[chunk_len + 1u] = (uint8_t)(chunk & 0xFFu);
            chunk_len += 2u;
        }
    } else {
        for (uint32_t i = 0; i < symbols_count && chunk_len + 2u <= sizeof(chunks);
             i += 14u) {
            uint16_t chunk = (uint16_t)(1u << 15); // T=1, S=0
            for (uint32_t j = 0; j < 14u; ++j) {
                const uint8_t s =
                    (i + j < symbols_count) ? symbols[i + j] : 0u;
                chunk |= (uint16_t)((uint16_t)(s & 1u) << (13u - j));
            }
            chunks[chunk_len] = (uint8_t)(chunk >> 8);
            chunks[chunk_len + 1u] = (uint8_t)(chunk & 0xFFu);
            chunk_len += 2u;
        }
    }

    // delta 区（按序号顺序，与 symbols 一致）。
    uint8_t delta_bytes[2 * XRTC_TWCC_MAX_WINDOW];
    uint32_t delta_len = 0;
    for (uint32_t i = 0; i < delta_count; ++i) {
        if (deltas[i] < 0 || deltas[i] > 255) {
            delta_bytes[delta_len] = (uint8_t)((deltas[i] >> 8) & 0xFF);
            delta_bytes[delta_len + 1u] = (uint8_t)(deltas[i] & 0xFF);
            delta_len += 2u;
        } else {
            delta_bytes[delta_len++] = (uint8_t)deltas[i];
        }
    }

    // 组包：定长部分 20 字节（RTCP 头 4 + 双 SSRC 8 + feedback 头 8）。
    const uint32_t body_len = 20u + chunk_len + delta_len;
    const uint32_t pad = (4u - (body_len % 4u)) % 4u;
    const uint32_t total = body_len + pad;
    if (total > XRTC_TWCC_PKT_CAP)
        return false;
    memset(out, 0, total);
    out[0] = (uint8_t)((2u << 6) | (pad != 0u ? 0x20u : 0u) | 15u);
    out[1] = 205u; // RTPFB
    out[2] = (uint8_t)((total / 4u - 1u) >> 8);
    out[3] = (uint8_t)((total / 4u - 1u) & 0xFFu);
    out[4] = (uint8_t)(g->sender_ssrc >> 24);
    out[5] = (uint8_t)(g->sender_ssrc >> 16);
    out[6] = (uint8_t)(g->sender_ssrc >> 8);
    out[7] = (uint8_t)(g->sender_ssrc);
    out[8] = (uint8_t)(g->media_ssrc >> 24);
    out[9] = (uint8_t)(g->media_ssrc >> 16);
    out[10] = (uint8_t)(g->media_ssrc >> 8);
    out[11] = (uint8_t)(g->media_ssrc);
    out[12] = (uint8_t)(base_seq >> 8);
    out[13] = (uint8_t)(base_seq & 0xFFu);
    out[14] = (uint8_t)(status_count >> 8);
    out[15] = (uint8_t)(status_count & 0xFFu);
    twcc_write_u24be(out + 16u,
                     (uint32_t)((arrival_by_offset[0] / 64000ULL) &
                                0xFFFFFFu));
    out[19] = g->feedback_count++;
    memcpy(out + 20u, chunks, chunk_len);
    memcpy(out + 20u + chunk_len, delta_bytes, delta_len);
    if (pad != 0u)
        out[total - 1u] = (uint8_t)pad; // RFC 3550 padding count
    *out_len = total;

    // 迟到的旧批次不能倒退反馈边界。
    const uint16_t next = (uint16_t)(first_seq + symbols_count);
    if (!g->has_next_seq || (uint16_t)(next - g->next_seq) < 0x8000u) {
        g->next_seq = next;
        g->has_next_seq = true;
    }
    // 移除已覆盖条目。
    memmove(g->pending, g->pending + consumed,
            (g->pending_count - consumed) * sizeof(g->pending[0]));
    g->pending_count -= consumed;

    if (twcc_trace_enabled()) {
        XRTC_LOGI("twcc fb trace: base_seq=%u status=%u ref_ms=%llu "
                  "first_delta_ms=%.2f deltas=%u",
                  (unsigned)base_seq, status_count,
                  (unsigned long long)((arrival_by_offset[0] / 64000ULL) *
                                       64ULL),
                  deltas[0] * 0.25, delta_count);
    }

    // 诊断：统计回报给对端 GCC 的到达增量形态（每秒一行）。
    ++g->stat_feedbacks;
    g->stat_packets += delta_count;
    for (uint32_t i = 0; i < delta_count; ++i) {
        const double ms = deltas[i] * 0.25;
        if (deltas[i] < 0)
            ++g->stat_neg;
        if (ms > g->stat_max_delta_ms)
            g->stat_max_delta_ms = ms;
        g->stat_sum_delta_ms += ms > 0.0 ? ms : 0.0;
    }
    twcc_maybe_log_stats_locked(g);
    return true;
}

void xrtc_twcc_fb_maybe_generate(XrtcTwccFbGen *g, uint64_t now_ms) {
    xrtc_plat_mutex_lock(&g->mu);
    // 回调与 user 在锁内取快照，避免解锁后与 set_send/destroy 竞态。
    const XrtcRtcpSendFn send_fn = g->send_fn;
    void *const send_user = g->send_user;
    if (g->pending_count == 0u || send_fn == NULL) {
        xrtc_plat_mutex_unlock(&g->mu);
        return;
    }
    const bool interval_due =
        !g->has_feedback_time ||
        now_ms - g->last_feedback_ms >= XRTC_TWCC_FB_INTERVAL_MS;
    const uint16_t span =
        (uint16_t)(g->pending[g->pending_count - 1u].seq - g->pending[0].seq);
    const bool window_full = (uint32_t)span + 1u >= XRTC_TWCC_MAX_WINDOW;
    if (!interval_due && g->pending_count < XRTC_TWCC_FB_PACKET_THRESHOLD &&
        !window_full) {
        xrtc_plat_mutex_unlock(&g->mu);
        return;
    }

    uint8_t pkt[XRTC_TWCC_PKT_CAP];
    uint32_t pkt_len = 0;
    if (!twcc_build_packet_locked(g, pkt, &pkt_len)) {
        xrtc_plat_mutex_unlock(&g->mu);
        return;
    }
    g->last_feedback_ms = now_ms;
    g->has_feedback_time = true;
    xrtc_plat_mutex_unlock(&g->mu);
    // 发送回调在锁外同步触发，允许回调安全重入本模块。
    send_fn(pkt, pkt_len, send_user);
}
