// gcc_controller.c — 发送端 GCC 拥塞控制器实现。
// 实现丢包 + 延迟双路估计、自适应 gamma、AIMD 节流、确认吞吐封顶与带宽探测。

#include "cc/gcc_controller.h"

#include <math.h>
#include <string.h>

#include "cc/twcc_feedback_parser.h"
#include "util/log.h"

#define GCC_DEFAULT_MIN_BPS 30000u
#define GCC_DEFAULT_MAX_BPS 10000000u
#define GCC_DEFAULT_START_BPS 300000u

// 丢包响应阈值（WebRTC LossBasedBwe 的 2%/10% 分界线思想）。
#define GCC_LOSS_DECREASE_THRESHOLD 0.10
// 乘法降系数（WebRTC AIMD decrease factor）。
#define GCC_DECREASE_FACTOR 0.85
// 丢包 EMA：alpha = total/(total+40)，钳位 [0.05, 0.5]。
#define GCC_LOSS_EMA_DENOM 40.0
#define GCC_LOSS_EMA_ALPHA_MIN 0.05
#define GCC_LOSS_EMA_ALPHA_MAX 0.5
// 首窗口样本数达到该值才直接初始化，样本过少时按 alpha 从 0 递推。
#define GCC_LOSS_EMA_MIN_INIT_SAMPLES 5u

// overuse 判定阈值 gamma（WebRTC TrendlineEstimator 初值 12.5ms；
// 动态自适应 + 迟滞）。
#define GCC_GAMMA_MS 12.5
// WebRTC trendline_estimator.cc 的 kDefaultTrendlineSmoothingCoeff。
#define GCC_DELAY_SMOOTHING 0.9
// 进入 overuse 所需连续 overuse 信号次数（迟滞带）。
#define GCC_OVERUSE_ENTER_COUNT 2u

// 连续 2 秒无新配对反馈，恢复时重新估计。
#define GCC_FEEDBACK_TIMEOUT_MS 2000u
// 丢包 ≤2% 视为畅通允许升码率；2%~10% 封顶（LossBasedBwe 分界线思想）。
#define GCC_LOSS_CLEAR_THRESHOLD 0.02
// 同一方向两次调整的最小间隔（防高频震荡）。
#define GCC_ADJUST_INTERVAL_MS 200u

// 单次反馈展开的记录数上限（栈缓冲，512×16B=8KB）。
#define GCC_FEEDBACK_RECORD_CAP 512u

// 断流只丢弃估计历史，保留配置、当前目标和恢复后需要配对的发送记录。
static void gcc_reset_estimates(XrtcGccController *g) {
    xrtc_probe_controller_reset(&g->probe);
    g->has_feedback = false;
    g->last_feedback_ms = 0;
    // 保持窗口编号单调，旧窗口的权重清零后不得复用。
    memset(g->loss_weight, 0, sizeof(g->loss_weight));
    g->loss_ratio_ema = 0;
    g->loss_ema_inited = false;
    g->last_window_received = g->last_window_lost = 0;
    xrtc_inter_arrival_init(&g->ia);
    xrtc_trendline_init(&g->trendline);
    g->inter_delay_us = g->accum_delay_us = g->last_ref_us = 0;
    g->ref_valid = false;
    g->smoothed_delay_us = 0;
    memset(g->delay_history_us, 0, sizeof(g->delay_history_us));
    g->gamma = GCC_GAMMA_MS;
    g->gamma_updated = false;
    g->gamma_update_ms = 0;
    g->state = XRTC_GCC_STATE_NORMAL;
    g->overuse_pending = 0;
    g->last_adjust_ms = 0;
    g->last_adjust_dir = 0;
    g->seen_congestion = false;
    g->ack_window_start_ms = g->ack_window_bytes = 0;
    g->ack_bps = 0;
}

void xrtc_gcc_init(XrtcGccController *g, const XrtcGccConfig *cfg) {
    if (g == NULL)
        return;
    memset(g, 0, sizeof(*g));
    if (cfg != NULL)
        g->config = *cfg;
    if (g->config.min_bps == 0)
        g->config.min_bps = GCC_DEFAULT_MIN_BPS;
    if (g->config.max_bps == 0)
        g->config.max_bps = GCC_DEFAULT_MAX_BPS;
    if (g->config.min_bps > g->config.max_bps)
        g->config.max_bps = g->config.min_bps;
    if (g->config.start_bps == 0)
        g->config.start_bps = GCC_DEFAULT_START_BPS;
    g->target_bps = g->config.start_bps;
    // 起始值越界钳位（与 set_start_bps 一致）。
    if (g->target_bps < g->config.min_bps)
        g->target_bps = g->config.min_bps;
    if (g->target_bps > g->config.max_bps)
        g->target_bps = g->config.max_bps;
    xrtc_psr_init(&g->send_log);
    gcc_reset_estimates(g);
}

void xrtc_gcc_on_sent(XrtcGccController *g, uint16_t twcc_seq,
                      uint32_t bytes, uint64_t send_time_us,
                      uint16_t probe_id, bool is_padding) {
    if (g == NULL)
        return;
    XrtcSentPacket sent = {0};
    sent.sequence = twcc_seq;
    sent.size_bytes = bytes;
    sent.send_time_us = send_time_us;
    sent.probe_id = probe_id;
    sent.is_padding = is_padding;
    xrtc_probe_controller_on_sent(&g->probe, &sent);
    xrtc_psr_add(&g->send_log, twcc_seq, bytes, send_time_us,
                  sent.probe_id, is_padding);
}

// AIMD 降速候选值计算（delay/loss 两路共用）。
static uint32_t gcc_decrease(uint32_t cur) {
    return (uint32_t)((double)cur * GCC_DECREASE_FACTOR);
}

static uint32_t gcc_saturate(uint64_t value) {
    return value > UINT32_MAX ? UINT32_MAX : (uint32_t)value;
}

// 恢复阶段加性步长（拥塞后不再乘法爬，防二次冲顶）。
#define GCC_RECOVERY_ADD_BPS 25000u
// 恢复等待：降码率后至少 500ms 才允许升。
#define GCC_RECOVERY_WAIT_MS 500u
// 确认吞吐升限倍数（WebRTC acked-rate cap 思想简化）。
#define GCC_ACK_CAP_NUM 3u
#define GCC_ACK_CAP_DEN 2u

// 增长步长：首次拥塞前乘法 ×1.05，拥塞后加性 +25kbps。
static uint32_t gcc_increase_for(const XrtcGccController *g, uint32_t cur) {
    const uint32_t step = g->seen_congestion ? GCC_RECOVERY_ADD_BPS : cur / 20u;
    return gcc_saturate((uint64_t)cur + (step ? step : 1u));
}

// 目标码率变更：钳位后仅在变化时回调。
static void gcc_set_target(XrtcGccController *g, uint32_t new_bps) {
    if (new_bps < g->config.min_bps)
        new_bps = g->config.min_bps;
    if (new_bps > g->config.max_bps)
        new_bps = g->config.max_bps;
    if (new_bps == g->target_bps)
        return;
    XRTC_LOGI("gcc: target %u -> %u bps (loss_ema=%.3f)", g->target_bps,
              new_bps, g->loss_ratio_ema);
    g->target_bps = new_bps;
    if (g->config.on_target_bitrate != NULL)
        g->config.on_target_bitrate(new_bps, g->config.user);
}

const char *xrtc_gcc_state_name(XrtcGccState state) {
    switch (state) {
        case XRTC_GCC_STATE_OVERUSE:
            return "overuse";
        case XRTC_GCC_STATE_UNDERUSE:
            return "underuse";
        default:
            return "normal";
    }
}

XrtcGccState xrtc_gcc_state(const XrtcGccController *g) {
    return g != NULL ? g->state : XRTC_GCC_STATE_NORMAL;
}

// 状态迁移（WebRTC overuse 状态机简化 + 迟滞带）：
// - overuse 信号（trend > gamma）：连续 GCC_OVERUSE_ENTER_COUNT 次才
//   进入 overuse（单窗口毛刺不进）；
// - normal 信号：立即回 normal（迟滞只加在进入侧）；
// - underuse 信号（trend < -gamma）：normal→underuse；overuse→normal
//   （WebRTC：underuse 直接回 normal，不经 underuse 停留）。
void xrtc_gcc_update_state(XrtcGccController *g, double modified_trend) {
    if (g == NULL)
        return;
    XrtcGccState next = g->state;
    if (modified_trend > g->gamma) {
        if (g->overuse_pending < GCC_OVERUSE_ENTER_COUNT)
            ++g->overuse_pending;
        if (g->overuse_pending >= GCC_OVERUSE_ENTER_COUNT)
            next = XRTC_GCC_STATE_OVERUSE;
    } else {
        g->overuse_pending = 0;
        if (modified_trend < -g->gamma) {
            next = g->state == XRTC_GCC_STATE_OVERUSE
                       ? XRTC_GCC_STATE_NORMAL
                       : XRTC_GCC_STATE_UNDERUSE;
        } else {
            next = XRTC_GCC_STATE_NORMAL;
        }
    }
    if (next != g->state) {
        XRTC_LOGI("gcc: state %s -> %s (trend=%.2f)",
                  xrtc_gcc_state_name(g->state), xrtc_gcc_state_name(next),
                  modified_trend);
        g->state = next;
    }
}

// 参考 WebRTC TrendlineEstimator::UpdateThreshold。按反馈节拍更新，
// 限制单步权重，避免低频回执使阈值越过当前观测值。
static void gcc_adapt_gamma(XrtcGccController *g, double trend, uint64_t now_ms) {
    const double magnitude = fabs(trend);
    const uint64_t dt = g->gamma_updated ? now_ms - g->gamma_update_ms : 0;
    g->gamma_update_ms = now_ms;
    g->gamma_updated = true;
    if (magnitude > g->gamma + 15.0)
        return;
    const double k = magnitude < g->gamma ? 0.039 : 0.0087;
    const double weight = k * (double)(dt > 100 ? 100 : dt);
    g->gamma += (weight > 1.0 ? 1.0 : weight) * (magnitude - g->gamma);
    if (g->gamma < 6.0)
        g->gamma = 6.0;
    if (g->gamma > 600.0)
        g->gamma = 600.0;
}

static void gcc_probe_result(XrtcGccController *g, uint64_t now_ms) {
    if (!xrtc_probe_controller_active(&g->probe))
        return;
    if (g->state == XRTC_GCC_STATE_OVERUSE ||
        g->loss_ratio_ema > GCC_LOSS_CLEAR_THRESHOLD) {
        xrtc_probe_controller_abort(&g->probe, XRTC_PROBE_END_CONGESTION, now_ms);
        return;
    }
    const XrtcProbeEstimate result = xrtc_probe_controller_evaluate(&g->probe);
    if (result.status == XRTC_PROBE_ESTIMATE_WAITING)
        return;
    if (result.status != XRTC_PROBE_ESTIMATE_SUCCESS) {
        if (result.reason == XRTC_PROBE_REASON_SEND_SAMPLES ||
            result.reason == XRTC_PROBE_REASON_SEND_SPAN ||
            result.reason == XRTC_PROBE_REASON_SEND_RATE ||
            result.reason == XRTC_PROBE_REASON_SEND_BURST ||
            result.reason == XRTC_PROBE_REASON_INVALIDATED)
            xrtc_probe_controller_abort(&g->probe, XRTC_PROBE_END_LOCAL_LIMIT, now_ms);
        else
            xrtc_probe_controller_complete(&g->probe, false, now_ms);
        return;
    }
    if (g->state != XRTC_GCC_STATE_NORMAL || g->overuse_pending != 0) {
        // 所有包已闭合但当前不适合升速：立即结束本轮，避免卡死在 WAIT_FEEDBACK 直到 500ms 超时。
        xrtc_probe_controller_abort(
            &g->probe,
            g->overuse_pending != 0 ? XRTC_PROBE_END_CONGESTION
                                    : XRTC_PROBE_END_LOCAL_LIMIT,
            now_ms);
        return;
    }
    uint32_t candidate = result.estimated_bps;
    if (candidate < g->config.min_bps)
        candidate = g->config.min_bps;
    if (candidate > g->config.max_bps)
        candidate = g->config.max_bps;
    if ((uint64_t)candidate * 100u > (uint64_t)g->target_bps * 105u) {
        uint32_t proven_bps = result.recv_bps < result.send_bps
                                  ? result.recv_bps : result.send_bps;
        const uint32_t probe_bps = g->probe.clusters[g->probe.active_index].estimator.target_bps;
        if (proven_bps > probe_bps)
            proven_bps = probe_bps;
        if (g->ack_bps < proven_bps)
            g->ack_bps = proven_bps;
        XRTC_LOGI("gcc probe apply: old=%u new=%u ack=%u", g->target_bps,
                  candidate, g->ack_bps);
        g->last_adjust_ms = now_ms;
        g->last_adjust_dir = 1;
        gcc_set_target(g, candidate);
    }
    xrtc_probe_controller_complete(&g->probe, true, now_ms);
}

XrtcProbePlan xrtc_gcc_probe_tick(XrtcGccController *g, bool ready,
                                 uint64_t now_ms) {
    const XrtcProbeInput input = {
        g->target_bps, g->config.max_bps, ready,
        g->state == XRTC_GCC_STATE_NORMAL && g->overuse_pending == 0,
        g->state == XRTC_GCC_STATE_OVERUSE ||
            g->loss_ratio_ema > GCC_LOSS_CLEAR_THRESHOLD,
        g->last_adjust_dir < 0 && now_ms - g->last_adjust_ms < GCC_RECOVERY_WAIT_MS,
    };
    return xrtc_probe_controller_tick(&g->probe, &input, now_ms);
}

void xrtc_gcc_probe_finish(XrtcGccController *g, uint16_t probe_id,
                           uint64_t now_ms) {
    if (xrtc_probe_controller_finish_sending(&g->probe, probe_id))
        gcc_probe_result(g, now_ms);
}

void xrtc_gcc_reset_probe(XrtcGccController *g) {
    gcc_reset_estimates(g);
    xrtc_psr_init(&g->send_log);
}

void xrtc_gcc_on_feedback(XrtcGccController *g, const uint8_t *data,
                          uint32_t len, uint64_t now_ms) {
    if (g == NULL || data == NULL)
        return;

    // reference time 回绕展开：取与上次参考时刻最近的展开值，
    // 之后每条记录的 arrival_us 统一加 arrival_offset 校正到连续时间轴。
    const int64_t raw_ref = xrtc_twcc_feedback_reference_us(data, len);
    int64_t arrival_offset = 0;
    bool expired = g->has_feedback &&
                   now_ms - g->last_feedback_ms >= GCC_FEEDBACK_TIMEOUT_MS;
    if (g->ref_valid && !expired) {
        const int64_t WRAP = ((int64_t)1 << 24) * 64000;
        const int64_t diff = g->last_ref_us - raw_ref;
        const int64_t k = diff >= 0 ? (diff + WRAP / 2) / WRAP
                                    : -((-diff + WRAP / 2) / WRAP);
        arrival_offset = k * WRAP;
    }

    // 分批消费（栈上 512 条小批次），大反馈不再截断后半部分。
    XrtcTwccParseIter it;
    memset(&it, 0, sizeof(it));
    XrtcTwccFeedbackPacket records[GCC_FEEDBACK_RECORD_CAP];
    uint32_t lost = 0, received = 0;
    uint64_t ack_bytes = 0;
    bool trend_updated = false;
    bool delay_growing = false;
    bool probe_updated = false;
    for (;;) {
        const uint32_t n =
            xrtc_twcc_feedback_parse_next(data, len, &it, records,
                                          GCC_FEEDBACK_RECORD_CAP);
        for (uint32_t i = 0; i < n; ++i) {
            XrtcSentPacket sent;
            // 只统计"我们记得发过"的包（回执重叠/条目已淘汰的不计）。
            if (!xrtc_psr_feedback(&g->send_log, records[i].sequence,
                                    records[i].received, g->loss_window, &sent))
                continue;
            if (expired && !sent.reported_lost) {
                gcc_reset_estimates(g);
                expired = false;
            }
            xrtc_probe_controller_on_packet(&g->probe, &sent,
                records[i].received, records[i].arrival_us + arrival_offset, now_ms);
            probe_updated = probe_updated || sent.probe_id != XRTC_PROBE_ID_NONE;
            if (sent.reported_lost) {
                // 撤销首次报丢对 EMA 的剩余贡献，补记字节。迟到样本不
                // 重复进入分母，也不参与当前的延迟回归和调码决策。
                const uint32_t age = g->loss_window - sent.loss_window;
                const double weight =
                    g->loss_weight[sent.loss_window % XRTC_GCC_LOSS_WINDOWS];
                if (!expired && age > 0 && age <= XRTC_GCC_LOSS_WINDOWS && weight > 0) {
                    g->loss_ratio_ema -= weight;
                    if (g->loss_ratio_ema < 0)
                        g->loss_ratio_ema = 0;
                    ack_bytes += sent.size_bytes;
                }
                continue;
            }
            if (records[i].received) {
                ++received;
                ack_bytes += sent.size_bytes;
                // InterArrival 5ms 分组：帧内突发同组，仅组间差分。
                XrtcInterArrivalSample sample;
                if (xrtc_inter_arrival_add(&g->ia, sent.send_time_us,
                                           records[i].arrival_us +
                                               arrival_offset,
                                           &sample)) {
                    g->inter_delay_us = sample.d_us;
                    g->accum_delay_us = sample.accum_us;
                    // 平滑有滞后。一个窗口内原始排队延迟没有净增长时，
                    // 不让上一段上升趋势继续触发降码率。
                    const uint32_t slot =
                        g->trendline.num_samples % XRTC_TRENDLINE_WINDOW;
                    delay_growing = sample.accum_us > g->delay_history_us[slot];
                    g->delay_history_us[slot] = sample.accum_us;
                    // 每个完成组平滑一次，保留原始 D 供诊断。
                    g->smoothed_delay_us += (1.0 - GCC_DELAY_SMOOTHING) *
                        ((double)sample.accum_us - g->smoothed_delay_us);
                    if (xrtc_trendline_add(&g->trendline, sample.arrival_us,
                                           (int64_t)g->smoothed_delay_us))
                        trend_updated = true;
                }
            } else {
                ++lost;
            }
        }
        if (it.done || n == 0)
            break;
    }
    if (!it.started)
        return; // 报文结构无效：不推进参考时间基线与统计
    const uint32_t total = lost + received;
    // 首条合法反馈可建立参考时钟。无新配对时不刷新超时计时。
    if (!g->ref_valid || total > 0) {
        g->last_ref_us = raw_ref + arrival_offset;
        g->ref_valid = true;
    }
    ++g->feedback_count;
    g->last_window_lost = lost;
    g->last_window_received = received;
    XRTC_LOGD("gcc: window lost=%u recv=%u d=%lldus D=%lldus", lost, received,
              (long long)g->inter_delay_us, (long long)g->accum_delay_us);
    // 只有本窗口确实产生了新的回归样本才推进状态机——重复反馈
    // （发送记录已被首次取走）不得再用旧 trend 推进 overuse。
    if (total == 0 && ack_bytes == 0) {
        if (probe_updated)
            gcc_probe_result(g, now_ms);
        return;
    }
    if (total > 0)
        g->last_feedback_ms = now_ms;
    if (received > 0 && trend_updated) {
        const double trend = xrtc_trendline_modified_trend(&g->trendline);
        xrtc_gcc_update_state(g, !delay_growing && trend > g->gamma
                                     ? 0.0 : trend);
        gcc_adapt_gamma(g, trend, now_ms);
    }

    // 确认吞吐：1s 翻滚窗口（简化 acknowledged bitrate estimator）。
    if (!g->has_feedback)
        g->ack_window_start_ms = now_ms;
    if (now_ms - g->ack_window_start_ms >= 1000) {
        const uint64_t elapsed = now_ms - g->ack_window_start_ms;
        g->ack_bps = gcc_saturate(g->ack_window_bytes * 8000ULL / elapsed);
        g->ack_window_start_ms = now_ms;
        g->ack_window_bytes = 0;
    }
    // 先限制累计值，避免后续换算 bps 时乘法溢出。
    const uint64_t max_bytes = UINT64_MAX / 8000ULL;
    g->ack_window_bytes = ack_bytes > max_bytes - g->ack_window_bytes
                              ? max_bytes : g->ack_window_bytes + ack_bytes;
    if (total == 0) {
        if (probe_updated)
            gcc_probe_result(g, now_ms);
        return;
    }
    g->has_feedback = true;

    // 窗口丢包率 → EMA 平滑。
    const double ratio = (double)lost / (double)total;
    // 按窗口样本量加权：小窗口（几包）权重小，大窗口权重大，
    // 避免小样本丢包率量化噪声主导 EMA。alpha = total/(total+40)，
    // 钳制在 [0.05, 0.5]。首窗口样本充足（>=5）时直接初始化以避
    // 冷启动迟钝；样本过少时按 alpha 从 0 递推，防止单包丢包把 EMA
    // 钉死在 1.0 并长时间锁死加性恢复模式。
    double alpha = (double)total / ((double)total + GCC_LOSS_EMA_DENOM);
    if (alpha < GCC_LOSS_EMA_ALPHA_MIN)
        alpha = GCC_LOSS_EMA_ALPHA_MIN;
    if (alpha > GCC_LOSS_EMA_ALPHA_MAX)
        alpha = GCC_LOSS_EMA_ALPHA_MAX;
    if (!g->loss_ema_inited && total >= GCC_LOSS_EMA_MIN_INIT_SAMPLES)
        alpha = 1.0;
    g->loss_ema_inited = true;
    g->loss_ratio_ema = alpha * ratio + (1.0 - alpha) * g->loss_ratio_ema;
    for (uint32_t i = 0; i < XRTC_GCC_LOSS_WINDOWS; ++i)
        g->loss_weight[i] *= 1.0 - alpha;
    g->loss_weight[g->loss_window % XRTC_GCC_LOSS_WINDOWS] = alpha / total;
    ++g->loss_window;

    // 两路估计各自给出候选目标码率并取 min（loss-based 封顶 delay-based）：
    //   delay 路：overuse → ×0.85；normal → 分阶段增长；underuse → 保持；
    //   loss 路：>10% → ×0.85；2%~10% → 封顶为当前值；≤2% → 分阶段增长。
    const uint32_t cur = g->target_bps;
    const uint32_t delay_cand =
        g->state == XRTC_GCC_STATE_OVERUSE ? gcc_decrease(cur)
        : (g->overuse_pending || g->state == XRTC_GCC_STATE_UNDERUSE)
            ? cur // 等待拥塞确认或队列消退：保持观察，不立即回升
            : gcc_increase_for(g, cur);
    uint32_t loss_cand;
    if (g->loss_ratio_ema > GCC_LOSS_DECREASE_THRESHOLD)
        loss_cand = gcc_decrease(cur);
    else if (g->loss_ratio_ema > GCC_LOSS_CLEAR_THRESHOLD)
        loss_cand = cur; // 封顶：带伤不允许爬升
    else
        loss_cand = gcc_increase_for(g, cur);
    uint32_t final_bps =
        delay_cand < loss_cand ? delay_cand : loss_cand;
    if (final_bps > cur && xrtc_probe_controller_active(&g->probe))
        final_bps = cur;
    // 确认吞吐升限：只封顶"升"，不得因此压出降码率。
    if (final_bps > cur && g->ack_bps > 0) {
        const uint32_t cap = gcc_saturate(
            (uint64_t)g->ack_bps * GCC_ACK_CAP_NUM / GCC_ACK_CAP_DEN);
        if (final_bps > cap)
            final_bps = cap > cur ? cap : cur;
    }
    // 先钳位再判方向：在 min/max 边界上无效的候选值不得被当成真实调整，
    // 否则会刷新 last_adjust_ms/adjust_dir 或 seen_congestion，使节流失真。
    if (final_bps < g->config.min_bps)
        final_bps = g->config.min_bps;
    if (final_bps > g->config.max_bps)
        final_bps = g->config.max_bps;

    const int direction = final_bps < cur ? -1 : final_bps > cur ? +1 : 0;
    if (direction != 0) {
        const bool same_dir_throttled =
            direction == g->last_adjust_dir &&
            now_ms - g->last_adjust_ms < GCC_ADJUST_INTERVAL_MS;
        const bool recovery_wait =
            direction > 0 && g->last_adjust_dir < 0 &&
            now_ms - g->last_adjust_ms < GCC_RECOVERY_WAIT_MS;
        if (!same_dir_throttled && !recovery_wait) {
            g->last_adjust_ms = now_ms;
            g->last_adjust_dir = direction;
            if (direction < 0)
                g->seen_congestion = true; // 之后进入加性恢复模式
            gcc_set_target(g, final_bps);
        }
    }
    gcc_probe_result(g, now_ms);
}

void xrtc_gcc_set_start_bps(XrtcGccController *g, uint32_t start_bps) {
    if (g == NULL || start_bps == 0)
        return;
    g->config.start_bps = start_bps;
    xrtc_psr_init(&g->send_log);
    gcc_reset_estimates(g);
    g->feedback_count = g->loss_window = 0;
    gcc_set_target(g, start_bps);
}

void xrtc_gcc_set_bitrate_limits(XrtcGccController *g, uint32_t min_bps,
                                 uint32_t max_bps) {
    if (g == NULL)
        return;
    // 0 = 恢复库默认（与公开 API 文档一致），min>max 时提升 max 规范化。
    g->config.min_bps = min_bps != 0 ? min_bps : GCC_DEFAULT_MIN_BPS;
    g->config.max_bps = max_bps != 0 ? max_bps : GCC_DEFAULT_MAX_BPS;
    if (g->config.min_bps > g->config.max_bps)
        g->config.max_bps = g->config.min_bps;
    if (xrtc_probe_controller_active(&g->probe)) {
        const XrtcProbeCluster *cluster = &g->probe.clusters[g->probe.active_index];
        if (cluster->estimator.target_bps > g->config.max_bps) {
            const uint64_t now_ms = g->last_feedback_ms > cluster->start_ms
                                        ? g->last_feedback_ms : cluster->start_ms;
            xrtc_probe_controller_abort(&g->probe, XRTC_PROBE_END_LIMIT_CHANGED, now_ms);
        }
    }
    gcc_set_target(g, g->target_bps); // 越界则立即钳位并回调
}

uint32_t xrtc_gcc_target_bps(const XrtcGccController *g) {
    return g != NULL ? g->target_bps : 0;
}

double xrtc_gcc_delay_trend(const XrtcGccController *g) {
    return g != NULL ? xrtc_trendline_modified_trend(&g->trendline) : 0.0;
}

double xrtc_gcc_loss_ratio(const XrtcGccController *g) {
    return g != NULL ? g->loss_ratio_ema : 0.0;
}
