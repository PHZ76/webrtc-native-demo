#include "cc/probe_controller.h"

#include <string.h>

#include "util/log.h"

#define PROBE_FIRST_DELAY_MS 1000u
#define PROBE_PERIOD_MS 5000u
#define PROBE_FEEDBACK_FRESH_MS 2000u
#define PROBE_FEEDBACK_WAIT_MS 500u
#define PROBE_SUCCESS_COOLDOWN_MS 1000u
#define PROBE_TICK_MS 5u
// 40ms 基础窗口兼顾 Linux 5ms 与 Windows 15.6ms 节拍，降低公网抖动敏感度。
#define PROBE_MIN_DURATION_MS 40u
#define PROBE_MAX_DURATION_MS 80u
// 规划总字节高于 estimator 的 1500B 样本下限，避免 600kbps 陷入 [1500,1500] 死锁。
#define PROBE_TARGET_MIN_BYTES 2000u
// 补偿 estimator 计算 send_bps 时扣除末包产生的边界余量（≈1 个满 padding 包）。
#define PROBE_END_SLACK_BYTES 279u
#define PROBE_SEND_FAILURE_LIMIT 3u

static uint64_t probe_cluster_budget_bytes(const XrtcProbeCluster *cluster,
                                           uint64_t now_ms) {
    const uint64_t duration = cluster->end_ms - cluster->start_ms;
    uint64_t span = duration;
    // 若末拍因系统定时器粒度（如 Windows 15.6ms）晚于 end_ms，按实际跨度
    // （最多延长 20ms）补齐字节，防止实际发送速率被拉低至 <85% target。
    if (now_ms > cluster->end_ms) {
        const uint64_t actual = now_ms - cluster->start_ms;
        const uint64_t max_span = duration + 20u;
        span = actual < max_span ? actual : max_span;
    }
    return (uint64_t)cluster->estimator.target_bps * span / 8000u +
           PROBE_END_SLACK_BYTES;
}

static uint64_t probe_expected_bytes(const XrtcProbeCluster *cluster,
                                     uint64_t now_ms) {
    const uint64_t duration = cluster->end_ms - cluster->start_ms;
    const uint64_t raw_elapsed =
        now_ms > cluster->start_ms ? now_ms - cluster->start_ms : 0u;
    if (now_ms >= cluster->end_ms)
        return probe_cluster_budget_bytes(cluster, now_ms);
    // 首拍（t=0）即预支 1 拍预算，避免第 0 拍空转导致后续全量压缩进剩余窗口。
    const uint64_t paced = raw_elapsed + PROBE_TICK_MS;
    if (paced >= duration)
        return probe_cluster_budget_bytes(cluster, cluster->end_ms);
    return (uint64_t)cluster->estimator.target_bps * paced / 8000u;
}

static uint32_t probe_saturate(uint64_t value) {
    return value > UINT32_MAX ? UINT32_MAX : (uint32_t)value;
}

void xrtc_probe_controller_init(XrtcProbeController *c) {
    memset(c, 0, sizeof(*c));
    c->active_index = XRTC_PROBE_CLUSTER_CAPACITY;
    c->next_id = 1;
}

void xrtc_probe_controller_reset(XrtcProbeController *c) {
    const uint16_t next_id = c->next_id;
    xrtc_probe_controller_init(c);
    c->next_id = next_id != 0 ? next_id : 1;
}

bool xrtc_probe_controller_active(const XrtcProbeController *c) {
    return c->active_index < XRTC_PROBE_CLUSTER_CAPACITY;
}

static XrtcProbeCluster *probe_find(XrtcProbeController *c, uint16_t id) {
    if (id == XRTC_PROBE_ID_NONE)
        return NULL;
    for (uint32_t i = 0; i < XRTC_PROBE_CLUSTER_CAPACITY; ++i) {
        if (c->clusters[i].status != XRTC_PROBE_UNUSED &&
            c->clusters[i].estimator.probe_id == id)
            return &c->clusters[i];
    }
    return NULL;
}

uint16_t xrtc_probe_controller_on_sent(XrtcProbeController *c,
                                      XrtcSentPacket *sent) {
    if (sent->probe_id == XRTC_PROBE_ID_NONE &&
        xrtc_probe_controller_active(c)) {
        XrtcProbeCluster *cluster = &c->clusters[c->active_index];
        // 只要 cluster 仍处于 SENDING（含末毫秒内与 deferred 延后收尾），
        // 窗口起点之后发出的媒体/RTX 都归入该 cluster，与 padding 共账。
        if (cluster->status == XRTC_PROBE_SENDING &&
            sent->send_time_us >= cluster->start_us)
            sent->probe_id = cluster->estimator.probe_id;
    }
    XrtcProbeCluster *cluster = probe_find(c, sent->probe_id);
    if (cluster != NULL) {
        if (sent->is_padding)
            xrtc_probe_controller_release(c, sent->probe_id, sent->size_bytes);
        xrtc_probe_estimator_on_sent(&cluster->estimator, sent);
        cluster->send_failures = 0;
        ++c->snapshot.packets;
        c->snapshot.bytes += sent->size_bytes;
        if (sent->is_padding) {
            ++c->snapshot.padding_packets;
            c->snapshot.padding_bytes += sent->size_bytes;
        }
    }
    return sent->probe_id;
}

void xrtc_probe_controller_on_packet(XrtcProbeController *c,
                                    const XrtcSentPacket *sent, bool received,
                                    int64_t arrival_us, uint64_t now_ms) {
    if (!sent->reported_lost) {
        if (!c->has_feedback) {
            c->has_feedback = true;
            c->first_feedback_ms = now_ms;
            c->media_ack_window_start_ms = now_ms;
        }
        c->last_feedback_ms = now_ms;
    }
    if (received && !sent->is_padding)
        c->media_ack_window_bytes += sent->size_bytes;
    XrtcProbeCluster *cluster = probe_find(c, sent->probe_id);
    if (cluster != NULL)
        xrtc_probe_estimator_on_packet(&cluster->estimator, sent, received,
                                       arrival_us);
}

XrtcProbeEstimate xrtc_probe_controller_evaluate(const XrtcProbeController *c) {
    XrtcProbeEstimate result = {0};
    result.status = XRTC_PROBE_ESTIMATE_CLOSED;
    if (xrtc_probe_controller_active(c))
        result = xrtc_probe_estimator_evaluate(
            &c->clusters[c->active_index].estimator);
    return result;
}

static void probe_end(XrtcProbeController *c, bool success,
                      XrtcProbeEndReason reason, uint64_t now_ms) {
    if (!xrtc_probe_controller_active(c))
        return;
    XrtcProbeCluster *cluster = &c->clusters[c->active_index];
    const XrtcProbeEstimate result =
        xrtc_probe_estimator_evaluate(&cluster->estimator);
    c->snapshot.last_estimate = result;
    c->snapshot.last_reason = reason;
    cluster->status = success ? XRTC_PROBE_COMPLETE : XRTC_PROBE_FAILED;
    xrtc_probe_estimator_close(&cluster->estimator);
    if (success) {
        ++c->snapshot.succeeded;
        c->consecutive_failures = 0;
        const bool growing = (uint64_t)result.estimated_bps * 100u >
                             (uint64_t)cluster->base_bps * 105u;
        c->next_allowed_ms = now_ms + (growing ? PROBE_SUCCESS_COOLDOWN_MS
                                              : PROBE_PERIOD_MS);
    } else if (reason == XRTC_PROBE_END_LOCAL_LIMIT ||
               reason == XRTC_PROBE_END_LIMIT_CHANGED) {
        ++c->snapshot.failed;
        c->next_allowed_ms = now_ms + PROBE_SUCCESS_COOLDOWN_MS;
    } else {
        ++c->snapshot.failed;
        if (reason == XRTC_PROBE_END_TIMEOUT)
            ++c->snapshot.timed_out;
        if (c->consecutive_failures < 5)
            ++c->consecutive_failures;
        uint32_t backoff = 2000u << (c->consecutive_failures - 1u);
        if (backoff > 30000u)
            backoff = 30000u;
        c->next_allowed_ms = now_ms + backoff;
    }
    XRTC_LOGI("gcc probe result: id=%u success=%u reason=%u estimate_reason=%u send=%u recv=%u sent=%llu ack=%llu lost=%u backoff=%llu",
              result.probe_id, success ? 1u : 0u, (unsigned)reason,
              (unsigned)result.reason, result.send_bps, result.recv_bps,
              (unsigned long long)cluster->estimator.sent_bytes,
              (unsigned long long)cluster->estimator.acked_bytes,
              cluster->estimator.lost_packets,
              (unsigned long long)(c->next_allowed_ms - now_ms));
    c->active_index = XRTC_PROBE_CLUSTER_CAPACITY;
}

void xrtc_probe_controller_complete(XrtcProbeController *c, bool success,
                                   uint64_t now_ms) {
    probe_end(c, success, XRTC_PROBE_END_ESTIMATE, now_ms);
}

void xrtc_probe_controller_abort(XrtcProbeController *c,
                                XrtcProbeEndReason reason, uint64_t now_ms) {
    if (!xrtc_probe_controller_active(c))
        return;
    // 先记录真实 estimate_reason 再置 invalid，避免日志与快照被覆写为 INVALIDATED。
    XrtcProbeCluster *cluster = &c->clusters[c->active_index];
    probe_end(c, false, reason, now_ms);
    xrtc_probe_estimator_invalidate(&cluster->estimator);
}

uint64_t xrtc_probe_controller_remaining_budget(const XrtcProbeController *c,
                                                uint16_t probe_id) {
    if (!xrtc_probe_controller_active(c))
        return 0u;
    const XrtcProbeCluster *cluster = &c->clusters[c->active_index];
    if (cluster->estimator.probe_id != probe_id)
        return 0u;
    const uint64_t budget = probe_cluster_budget_bytes(cluster, cluster->end_ms);
    const uint64_t used = cluster->estimator.sent_bytes + cluster->reserved_bytes;
    return budget > used ? budget - used : 0u;
}

uint32_t xrtc_probe_controller_reserve(XrtcProbeController *c, uint16_t probe_id,
                                       uint32_t min_bytes, uint32_t max_bytes,
                                       uint64_t now_ms) {
    if (!xrtc_probe_controller_active(c))
        return 0;
    XrtcProbeCluster *cluster = &c->clusters[c->active_index];
    if (cluster->status != XRTC_PROBE_SENDING || cluster->estimator.invalid ||
        cluster->estimator.probe_id != probe_id || now_ms < cluster->start_ms)
        return 0;
    const uint64_t expected = probe_expected_bytes(cluster, now_ms);
    const uint64_t used = cluster->estimator.sent_bytes + cluster->reserved_bytes;
    const uint64_t available = expected > used ? expected - used : 0;
    const uint32_t bytes = available < max_bytes ? (uint32_t)available : max_bytes;
    if (bytes < min_bytes)
        return 0;
    cluster->reserved_bytes += bytes;
    return bytes;
}

void xrtc_probe_controller_release(XrtcProbeController *c, uint16_t probe_id,
                                   uint32_t bytes) {
    XrtcProbeCluster *cluster = probe_find(c, probe_id);
    if (cluster != NULL)
        cluster->reserved_bytes = cluster->reserved_bytes > bytes
                                      ? cluster->reserved_bytes - bytes : 0;
}

void xrtc_probe_controller_send_deferred(XrtcProbeController *c, uint16_t probe_id,
                                         uint64_t now_ms) {
    if (!xrtc_probe_controller_active(c))
        return;
    XrtcProbeCluster *cluster = &c->clusters[c->active_index];
    if (cluster->estimator.probe_id != probe_id || cluster->status != XRTC_PROBE_SENDING)
        return;
    cluster->final_plan_issued = false;
    if (now_ms >= cluster->end_ms + 10u)
        xrtc_probe_controller_abort(c, XRTC_PROBE_END_LOCAL_LIMIT, now_ms);
}

bool xrtc_probe_controller_finish_sending(XrtcProbeController *c,
                                         uint16_t probe_id) {
    if (!xrtc_probe_controller_active(c))
        return false;
    XrtcProbeCluster *cluster = &c->clusters[c->active_index];
    if (cluster->estimator.probe_id != probe_id ||
        cluster->status != XRTC_PROBE_SENDING || !cluster->final_plan_issued ||
        cluster->reserved_bytes != 0)
        return false;
    xrtc_probe_estimator_finish_sending(&cluster->estimator);
    cluster->status = XRTC_PROBE_WAIT_FEEDBACK;
    XRTC_LOGI("gcc probe sent: id=%u bytes=%llu packets=%u padding=%u media=%u",
              probe_id, (unsigned long long)cluster->estimator.sent_bytes,
              cluster->estimator.sent_packets, cluster->estimator.padding_packets,
              cluster->estimator.sent_packets - cluster->estimator.padding_packets);
    return true;
}

void xrtc_probe_controller_send_failed(XrtcProbeController *c,
                                      uint16_t probe_id, bool final_batch,
                                      uint64_t now_ms) {
    ++c->snapshot.send_failures;
    if (!xrtc_probe_controller_active(c))
        return;
    XrtcProbeCluster *cluster = &c->clusters[c->active_index];
    if (cluster->estimator.probe_id != probe_id)
        return;
    if (++cluster->send_failures >= PROBE_SEND_FAILURE_LIMIT || final_batch)
        xrtc_probe_controller_abort(c, XRTC_PROBE_END_SEND_ERROR, now_ms);
}

static void probe_media_window(XrtcProbeController *c, uint32_t target_bps,
                               uint64_t now_ms) {
    if (!c->has_feedback || now_ms - c->media_ack_window_start_ms < 1000u)
        return;
    const uint64_t elapsed = now_ms - c->media_ack_window_start_ms;
    c->media_ack_bps = probe_saturate(
        c->media_ack_window_bytes * 8000u / elapsed);
    if ((uint64_t)c->media_ack_bps * 2u < target_bps) {
        if (c->alr_windows < 2u)
            ++c->alr_windows;
    } else {
        c->alr_windows = 0;
    }
    c->media_ack_window_start_ms = now_ms;
    c->media_ack_window_bytes = 0;
}

XrtcProbePlan xrtc_probe_controller_tick(XrtcProbeController *c,
                                        const XrtcProbeInput *input,
                                        uint64_t now_ms) {
    XrtcProbePlan plan = {0};
    probe_media_window(c, input->target_bps, now_ms);
    if (!input->ready)
        ++c->snapshot.unavailable_ticks;
    if (xrtc_probe_controller_active(c)) {
        XrtcProbeCluster *cluster = &c->clusters[c->active_index];
        if (cluster->estimator.invalid) {
            xrtc_probe_controller_abort(c, XRTC_PROBE_END_LOCAL_LIMIT, now_ms);
            return plan;
        }
        if (!input->ready || input->congested ||
            !c->has_feedback || now_ms - c->last_feedback_ms >= PROBE_FEEDBACK_FRESH_MS) {
            xrtc_probe_controller_abort(c, input->congested
                ? XRTC_PROBE_END_CONGESTION : XRTC_PROBE_END_UNAVAILABLE, now_ms);
            return plan;
        }
        if (now_ms >= cluster->feedback_deadline_ms ||
            (cluster->status == XRTC_PROBE_SENDING && cluster->final_plan_issued)) {
            xrtc_probe_controller_abort(c, XRTC_PROBE_END_TIMEOUT, now_ms);
            return plan;
        }
        if (cluster->status == XRTC_PROBE_WAIT_FEEDBACK)
            return plan;
    } else {
        if (!input->ready || !input->normal || input->congested ||
            input->recovery_wait || !c->has_feedback ||
            now_ms - c->last_feedback_ms >= PROBE_FEEDBACK_FRESH_MS ||
            now_ms - c->first_feedback_ms < PROBE_FIRST_DELAY_MS ||
            now_ms < c->next_allowed_ms || c->alr_windows >= 2u ||
            input->target_bps >= input->max_bps)
            return plan;
        uint64_t candidate = (uint64_t)input->target_bps * 2u;
        if (candidate < (uint64_t)input->target_bps + 100000u)
            candidate = (uint64_t)input->target_bps + 100000u;
        if (candidate > input->max_bps)
            candidate = input->max_bps;
        if (candidate == 0)
            return plan;
        uint64_t duration = ((uint64_t)PROBE_TARGET_MIN_BYTES * 8000u + candidate - 1u) / candidate;
        if (duration < PROBE_MIN_DURATION_MS)
            duration = PROBE_MIN_DURATION_MS;
        if (duration > PROBE_MAX_DURATION_MS) {
            c->next_allowed_ms = now_ms + PROBE_PERIOD_MS;
            return plan;
        }
        while (c->next_id == 0 || probe_find(c, c->next_id) != NULL)
            ++c->next_id;
        c->active_index = c->next_index;
        c->next_index = (c->next_index + 1u) % XRTC_PROBE_CLUSTER_CAPACITY;
        XrtcProbeCluster *cluster = &c->clusters[c->active_index];
        memset(cluster, 0, sizeof(*cluster));
        xrtc_probe_estimator_init(&cluster->estimator, c->next_id++, (uint32_t)candidate);
        cluster->status = XRTC_PROBE_SENDING;
        cluster->base_bps = input->target_bps;
        cluster->start_ms = now_ms;
        cluster->start_us = now_ms * 1000u;
        cluster->end_ms = now_ms + duration;
        cluster->feedback_deadline_ms = cluster->end_ms + PROBE_FEEDBACK_WAIT_MS;
        ++c->snapshot.started;
        c->snapshot.target_bps = (uint32_t)candidate;
        XRTC_LOGI("gcc probe start: id=%u target=%u duration=%llu ms",
                  cluster->estimator.probe_id, (uint32_t)candidate,
                  (unsigned long long)duration);
    }
    XrtcProbeCluster *cluster = &c->clusters[c->active_index];
    const uint64_t expected = probe_expected_bytes(cluster, now_ms);
    const uint64_t used = cluster->estimator.sent_bytes + cluster->reserved_bytes;
    const uint64_t deficit = expected > used ? expected - used : 0;
    // 单拍追赶上限放宽至 20ms 预算（兼顾 Windows 15.6ms 节拍），仍受 64 包封顶。
    uint64_t cap = (uint64_t)cluster->estimator.target_bps * 20u / 8000u;
    if (cap < PROBE_END_SLACK_BYTES)
        cap = PROBE_END_SLACK_BYTES;
    if (cap > XRTC_PROBE_MAX_TICK_PACKETS * 279u)
        cap = XRTC_PROBE_MAX_TICK_PACKETS * 279u;
    plan.probe_id = cluster->estimator.probe_id;
    plan.bytes = (uint32_t)(deficit < cap ? deficit : cap);
    plan.finish_sending = now_ms >= cluster->end_ms;
    if (plan.finish_sending)
        cluster->final_plan_issued = true;
    return plan;
}
