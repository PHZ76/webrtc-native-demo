#ifndef XRTC_CC_PROBE_CONTROLLER_H_
#define XRTC_CC_PROBE_CONTROLLER_H_

#include "cc/probe_estimator.h"

#define XRTC_PROBE_CLUSTER_CAPACITY 4u
#define XRTC_PROBE_MAX_TICK_PACKETS 64u

typedef enum XrtcProbeStatus {
    XRTC_PROBE_UNUSED = 0,
    XRTC_PROBE_SENDING,
    XRTC_PROBE_WAIT_FEEDBACK,
    XRTC_PROBE_COMPLETE,
    XRTC_PROBE_FAILED,
} XrtcProbeStatus;

typedef enum XrtcProbeEndReason {
    XRTC_PROBE_END_ESTIMATE = 0,
    XRTC_PROBE_END_TIMEOUT,
    XRTC_PROBE_END_SEND_ERROR,
    XRTC_PROBE_END_UNAVAILABLE,
    XRTC_PROBE_END_CONGESTION,
    XRTC_PROBE_END_LOCAL_LIMIT,
    XRTC_PROBE_END_LIMIT_CHANGED,
} XrtcProbeEndReason;

typedef struct XrtcProbeCluster {
    XrtcProbeEstimator estimator;
    XrtcProbeStatus status;
    uint64_t start_ms;
    uint64_t start_us;
    uint64_t end_ms;
    uint64_t feedback_deadline_ms;
    uint32_t send_failures;
    uint32_t reserved_bytes;
    uint32_t base_bps;
    bool final_plan_issued;
} XrtcProbeCluster;

typedef struct XrtcProbePlan {
    uint16_t probe_id;
    uint32_t bytes;
    bool finish_sending;
} XrtcProbePlan;

typedef struct XrtcProbeInput {
    uint32_t target_bps;
    uint32_t max_bps;
    bool ready;
    bool normal;
    bool congested;
    bool recovery_wait;
} XrtcProbeInput;

typedef struct XrtcProbeSnapshot {
    uint32_t started;
    uint32_t succeeded;
    uint32_t failed;
    uint32_t timed_out;
    uint64_t packets;
    uint64_t bytes;
    uint64_t padding_packets;
    uint64_t padding_bytes;
    uint64_t send_failures;
    uint64_t unavailable_ticks;
    uint32_t target_bps;
    XrtcProbeEstimate last_estimate;
    XrtcProbeEndReason last_reason;
} XrtcProbeSnapshot;

typedef struct XrtcProbeController {
    XrtcProbeCluster clusters[XRTC_PROBE_CLUSTER_CAPACITY];
    uint32_t active_index;
    uint32_t next_index;
    uint16_t next_id;
    uint64_t next_allowed_ms;
    uint64_t first_feedback_ms;
    uint64_t last_feedback_ms;
    uint32_t consecutive_failures;
    bool has_feedback;
    uint64_t media_ack_window_start_ms;
    uint64_t media_ack_window_bytes;
    uint32_t media_ack_bps;
    uint32_t alr_windows;
    XrtcProbeSnapshot snapshot;
} XrtcProbeController;

void xrtc_probe_controller_init(XrtcProbeController *c);
void xrtc_probe_controller_reset(XrtcProbeController *c);
bool xrtc_probe_controller_active(const XrtcProbeController *c);
uint16_t xrtc_probe_controller_on_sent(XrtcProbeController *c,
                                      XrtcSentPacket *sent);
void xrtc_probe_controller_on_packet(XrtcProbeController *c,
                                    const XrtcSentPacket *sent, bool received,
                                    int64_t arrival_us, uint64_t now_ms);
XrtcProbePlan xrtc_probe_controller_tick(XrtcProbeController *c,
                                        const XrtcProbeInput *input,
                                        uint64_t now_ms);
uint32_t xrtc_probe_controller_reserve(XrtcProbeController *c, uint16_t probe_id,
                                       uint32_t min_bytes, uint32_t max_bytes,
                                       uint64_t now_ms);
void xrtc_probe_controller_release(XrtcProbeController *c, uint16_t probe_id,
                                   uint32_t bytes);
uint64_t xrtc_probe_controller_remaining_budget(const XrtcProbeController *c,
                                                uint16_t probe_id);
void xrtc_probe_controller_send_deferred(XrtcProbeController *c, uint16_t probe_id,
                                         uint64_t now_ms);
bool xrtc_probe_controller_finish_sending(XrtcProbeController *c,
                                         uint16_t probe_id);
void xrtc_probe_controller_send_failed(XrtcProbeController *c,
                                      uint16_t probe_id, bool final_batch,
                                      uint64_t now_ms);
void xrtc_probe_controller_abort(XrtcProbeController *c,
                                XrtcProbeEndReason reason, uint64_t now_ms);
XrtcProbeEstimate xrtc_probe_controller_evaluate(const XrtcProbeController *c);
void xrtc_probe_controller_complete(XrtcProbeController *c, bool success,
                                   uint64_t now_ms);

#endif
