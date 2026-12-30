#include "cc/probe_estimator.h"

#include <string.h>

#define PROBE_MIN_ACKED_PACKETS 6u
#define PROBE_MIN_ACKED_BYTES 1500u
#define PROBE_MIN_SPAN_US 10000u

void xrtc_probe_estimator_reset(XrtcProbeEstimator *e) {
    memset(e, 0, sizeof(*e));
}

void xrtc_probe_estimator_init(XrtcProbeEstimator *e, uint16_t probe_id,
                                uint32_t target_bps) {
    xrtc_probe_estimator_reset(e);
    e->probe_id = probe_id;
    e->target_bps = target_bps;
}

void xrtc_probe_estimator_on_sent(XrtcProbeEstimator *e,
                                   const XrtcSentPacket *sent) {
    if (sent->probe_id == XRTC_PROBE_ID_NONE || sent->probe_id != e->probe_id)
        return;
    if (e->sent_packets == 0 || sent->send_time_us < e->first_send_us)
        e->first_send_us = sent->send_time_us;
    if (e->sent_packets == 0 || sent->send_time_us > e->last_send_us) {
        e->last_send_us = sent->send_time_us;
        e->last_send_bytes = sent->size_bytes;
    } else if (sent->send_time_us == e->last_send_us &&
               sent->size_bytes > e->last_send_bytes) {
        e->last_send_bytes = sent->size_bytes;
    }
    ++e->sent_packets;
    e->sent_bytes += sent->size_bytes;
    if (sent->is_padding) {
        ++e->padding_packets;
        e->padding_bytes += sent->size_bytes;
    }
}

void xrtc_probe_estimator_on_packet(XrtcProbeEstimator *e,
                                     const XrtcSentPacket *sent,
                                     bool received, int64_t arrival_us) {
    if (sent->probe_id == XRTC_PROBE_ID_NONE || sent->probe_id != e->probe_id)
        return;
    if (sent->reported_lost) {
        if (e->lost_packets > 0u)
            --e->lost_packets;
    } else {
        ++e->feedback_packets;
    }
    if (!received) {
        ++e->lost_packets;
        return;
    }
    if (e->acked_packets == 0 || arrival_us < e->first_arrival_us) {
        e->first_arrival_us = arrival_us;
        e->first_arrival_bytes = sent->size_bytes;
    } else if (arrival_us == e->first_arrival_us &&
               sent->size_bytes > e->first_arrival_bytes) {
        e->first_arrival_bytes = sent->size_bytes;
    }
    if (e->acked_packets == 0 || arrival_us > e->last_arrival_us)
        e->last_arrival_us = arrival_us;
    ++e->acked_packets;
    e->acked_bytes += sent->size_bytes;
}

void xrtc_probe_estimator_finish_sending(XrtcProbeEstimator *e) {
    e->sending_finished = true;
}

void xrtc_probe_estimator_invalidate(XrtcProbeEstimator *e) {
    e->invalid = true;
}

void xrtc_probe_estimator_close(XrtcProbeEstimator *e) {
    e->closed = true;
}

static uint32_t probe_rate(uint64_t bytes, uint64_t span_us) {
    if (span_us == 0)
        return 0;
    const double bps = (double)bytes * 8000000.0 / (double)span_us;
    return bps >= UINT32_MAX ? UINT32_MAX : (uint32_t)bps;
}

XrtcProbeEstimate xrtc_probe_estimator_evaluate(const XrtcProbeEstimator *e) {
    XrtcProbeEstimate result = {0};
    result.probe_id = e->probe_id;
    const uint64_t send_span = e->last_send_us - e->first_send_us;
    const uint64_t arrival_span =
        (uint64_t)e->last_arrival_us - (uint64_t)e->first_arrival_us;
    result.send_bps = probe_rate(e->sent_bytes - e->last_send_bytes, send_span);
    result.recv_bps = probe_rate(e->acked_bytes - e->first_arrival_bytes, arrival_span);
    if (e->closed) {
        result.status = XRTC_PROBE_ESTIMATE_CLOSED;
        return result;
    }
    result.status = XRTC_PROBE_ESTIMATE_INVALID;
    if (e->invalid || e->probe_id == XRTC_PROBE_ID_NONE || e->target_bps == 0) {
        result.reason = XRTC_PROBE_REASON_INVALIDATED;
        return result;
    }
    if (!e->sending_finished) {
        result.status = XRTC_PROBE_ESTIMATE_WAITING;
        result.reason = XRTC_PROBE_REASON_SENDING;
        return result;
    }
    if (e->sent_packets < PROBE_MIN_ACKED_PACKETS ||
        e->sent_bytes < PROBE_MIN_ACKED_BYTES) {
        result.reason = XRTC_PROBE_REASON_SEND_SAMPLES;
        return result;
    }
    if (send_span < PROBE_MIN_SPAN_US) {
        result.reason = XRTC_PROBE_REASON_SEND_SPAN;
        return result;
    }
    if ((uint64_t)result.send_bps * 5u < (uint64_t)e->target_bps * 4u) {
        result.reason = XRTC_PROBE_REASON_SEND_RATE;
        return result;
    }
    // 无独立媒体 pacer 时，窗口内落入单帧视频可能使瞬时发送率高于名义目标；
    // 放宽至 2.0× 仅拦截极端巨帧尖峰，且最终估计仍由 min(target, send, recv) 封顶。
    if ((uint64_t)result.send_bps > (uint64_t)e->target_bps * 2u) {
        result.reason = XRTC_PROBE_REASON_SEND_BURST;
        return result;
    }
    if (e->feedback_packets < e->sent_packets) {
        result.status = XRTC_PROBE_ESTIMATE_WAITING;
        result.reason = XRTC_PROBE_REASON_FEEDBACK_COVERAGE;
        return result;
    }
    if ((uint64_t)e->lost_packets * 100u > (uint64_t)e->feedback_packets * 2u) {
        result.reason = XRTC_PROBE_REASON_LOSS;
        return result;
    }
    if (e->acked_packets < PROBE_MIN_ACKED_PACKETS ||
        e->acked_bytes < PROBE_MIN_ACKED_BYTES) {
        result.reason = XRTC_PROBE_REASON_ACK_SAMPLES;
        return result;
    }
    if (arrival_span < PROBE_MIN_SPAN_US) {
        result.reason = XRTC_PROBE_REASON_ARRIVAL_SPAN;
        return result;
    }
    if ((uint64_t)result.recv_bps * 100u < (uint64_t)e->target_bps * 85u) {
        result.status = XRTC_PROBE_ESTIMATE_FAILED;
        result.reason = XRTC_PROBE_REASON_RECEIVE_RATE;
        return result;
    }
    // 公网短窗口微突发可使接收跨度略窄于发送跨度，对齐 WebRTC
    // ProbeBitrateEstimator 使用 2.0× 作为接收时间压缩拦截门限。
    if ((uint64_t)result.recv_bps > (uint64_t)result.send_bps * 2u) {
        result.reason = XRTC_PROBE_REASON_RECEIVE_COMPRESSION;
        return result;
    }
    result.status = XRTC_PROBE_ESTIMATE_SUCCESS;
    uint32_t proven_bps = result.recv_bps < e->target_bps
                             ? result.recv_bps : e->target_bps;
    if (proven_bps > result.send_bps)
        proven_bps = result.send_bps;
    result.estimated_bps = (uint32_t)((uint64_t)proven_bps * 9u / 10u);
    return result;
}
