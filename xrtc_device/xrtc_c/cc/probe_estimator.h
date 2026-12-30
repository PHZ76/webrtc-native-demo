#ifndef XRTC_CC_PROBE_ESTIMATOR_H_
#define XRTC_CC_PROBE_ESTIMATOR_H_

#include "cc/packet_send_record.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum XrtcProbeEstimateStatus {
    XRTC_PROBE_ESTIMATE_WAITING = 0,
    XRTC_PROBE_ESTIMATE_SUCCESS,
    XRTC_PROBE_ESTIMATE_FAILED,
    XRTC_PROBE_ESTIMATE_INVALID,
    XRTC_PROBE_ESTIMATE_CLOSED,
} XrtcProbeEstimateStatus;

typedef enum XrtcProbeEstimateReason {
    XRTC_PROBE_REASON_NONE = 0,
    XRTC_PROBE_REASON_SENDING,
    XRTC_PROBE_REASON_SEND_SAMPLES,
    XRTC_PROBE_REASON_SEND_SPAN,
    XRTC_PROBE_REASON_SEND_RATE,
    XRTC_PROBE_REASON_FEEDBACK_COVERAGE,
    XRTC_PROBE_REASON_ACK_SAMPLES,
    XRTC_PROBE_REASON_ARRIVAL_SPAN,
    XRTC_PROBE_REASON_LOSS,
    XRTC_PROBE_REASON_RECEIVE_RATE,
    XRTC_PROBE_REASON_INVALIDATED,
    XRTC_PROBE_REASON_SEND_BURST,
    XRTC_PROBE_REASON_RECEIVE_COMPRESSION,
} XrtcProbeEstimateReason;

typedef struct XrtcProbeEstimate {
    uint16_t probe_id;
    XrtcProbeEstimateStatus status;
    XrtcProbeEstimateReason reason;
    uint32_t send_bps;
    uint32_t recv_bps;
    uint32_t estimated_bps;
} XrtcProbeEstimate;

typedef struct XrtcProbeEstimator {
    uint16_t probe_id;
    uint32_t target_bps;
    uint64_t first_send_us;
    uint64_t last_send_us;
    uint32_t last_send_bytes;
    uint64_t sent_bytes;
    uint32_t sent_packets;
    uint64_t padding_bytes;
    uint32_t padding_packets;
    int64_t first_arrival_us;
    int64_t last_arrival_us;
    uint32_t first_arrival_bytes;
    uint64_t acked_bytes;
    uint32_t acked_packets;
    uint32_t lost_packets;
    uint32_t feedback_packets;
    bool sending_finished;
    bool invalid;
    bool closed;
} XrtcProbeEstimator;

void xrtc_probe_estimator_init(XrtcProbeEstimator *e, uint16_t probe_id,
                                uint32_t target_bps);
void xrtc_probe_estimator_reset(XrtcProbeEstimator *e);
void xrtc_probe_estimator_on_sent(XrtcProbeEstimator *e,
                                   const XrtcSentPacket *sent);
// 输入须已由 PSR 配对去重；reported_lost 的迟到确认只纠正原丢包，不增加覆盖数。
void xrtc_probe_estimator_on_packet(XrtcProbeEstimator *e,
                                     const XrtcSentPacket *sent,
                                     bool received, int64_t arrival_us);
void xrtc_probe_estimator_finish_sending(XrtcProbeEstimator *e);
void xrtc_probe_estimator_invalidate(XrtcProbeEstimator *e);
// 由 controller 在消费或终止结果后关闭；保留迟到统计，但不再输出可应用结果。
void xrtc_probe_estimator_close(XrtcProbeEstimator *e);
XrtcProbeEstimate xrtc_probe_estimator_evaluate(const XrtcProbeEstimator *e);

#ifdef __cplusplus
}
#endif

#endif
