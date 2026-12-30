// ms_publisher.c — xrtc_sfu 发布会话实现（见 ms_publisher.h）。

#include "ms_publisher.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rtc_capture.h"
#include "rtc_bitrate.h"

#include "util/log.h"

struct MsPublisher {
    MsPublisherOpts opts;
    XrtcPeerConnection *pc;    // owned（create_offer 建立）
    XrtcMediaTrack *v_track;   // owned 引用
    XrtcMediaTrack *a_track;   // owned 引用
    XrtcRtpTransceiver *v_tx;  // owned 引用
    XrtcRtpTransceiver *a_tx;  // owned 引用
    RtcCapture *capture;       // owned（start_capture 建立）
    volatile int conn_state;   // XrtcPeerConnectionState
};

// ---- PC 回调（库内部线程触发） ----

static void on_conn_state(XrtcPeerConnectionState state, void *user) {
    MsPublisher *p = (MsPublisher *)user;
    p->conn_state = (int)state;
    XRTC_LOGI("[pub] pc state -> %d", (int)state);
}

// 远端（mediasoup 转发的订阅者 PLI/FIR）→ 编码器强制 IDR。
static void on_keyframe(XrtcMediaKind kind, uint32_t media_ssrc, void *user) {
    MsPublisher *p = (MsPublisher *)user;
    XRTC_LOGI("[pub] keyframe requested kind=%d ssrc=%u", (int)kind,
              media_ssrc);
    if (kind == XRTC_MEDIA_VIDEO && p->capture != NULL)
        rtc_capture_request_keyframe(p->capture);
}

static void on_target_bitrate(uint32_t target_bps, void *user) {
    MsPublisher *p = (MsPublisher *)user;
    if (p->capture == NULL)
        return;
    const uint32_t video_bps = rtc_video_budget(target_bps, p->opts.send_audio);
    rtc_capture_set_bitrate(p->capture, video_bps);
}

// ---- 采集回调（采集线程触发） ----

static void on_video_frame(const uint8_t *data, uint32_t size, bool keyframe,
                           uint64_t pts_ms, void *user) {
    (void)pts_ms; // 发送时间戳由库内部生成（timestamp=0）
    MsPublisher *p = (MsPublisher *)user;
    if (data == NULL || size == 0 || p->v_track == NULL)
        return;
    XrtcFrame f;
    memset(&f, 0, sizeof(f));
    f.kind = XRTC_MEDIA_VIDEO;
    f.data = data;
    f.size = size;
    f.is_keyframe = keyframe;
    (void)xrtc_track_write_frame(p->v_track, &f);
}

static void on_audio_frame(const uint8_t *data, uint32_t size,
                           uint64_t pts_ms, uint64_t duration_ms,
                           void *user) {
    (void)pts_ms;
    MsPublisher *p = (MsPublisher *)user;
    if (data == NULL || size == 0 || p->a_track == NULL)
        return;
    XrtcFrame f;
    memset(&f, 0, sizeof(f));
    f.kind = XRTC_MEDIA_AUDIO;
    f.duration = duration_ms;
    f.data = data;
    f.size = size;
    (void)xrtc_track_write_frame(p->a_track, &f);
}

// ---- 公开接口 ----

MsPublisher *ms_publisher_create(const MsPublisherOpts *opts) {
    if (opts == NULL)
        return NULL;
    MsPublisher *p = (MsPublisher *)calloc(1, sizeof(*p));
    if (p == NULL)
        return NULL;
    p->opts = *opts;
    return p;
}

bool ms_publisher_create_offer(MsPublisher *p, char *out_sdp, uint32_t cap) {
    if (p == NULL || out_sdp == NULL)
        return false;

    p->pc = xrtc_pc_create(NULL); // 无 STUN：host candidate 直连
    if (p->pc == NULL) {
        XRTC_LOGE("[pub] xrtc_pc_create failed");
        return false;
    }
    p->conn_state = XRTC_PC_NEW;
    xrtc_pc_on_connection_state(p->pc, on_conn_state, p);
    xrtc_pc_on_key_frame_requested(p->pc, on_keyframe, p);
    // GCC 码率联动：目标码率回调 → 采集编码器重建；上限 2.5Mbps 防
    // 无 probe 的 AIMD 在理想链路上无限爬升。
    const uint32_t reserve = rtc_bitrate_reserve(p->opts.send_audio);
    const uint32_t start =
        reserve + (p->opts.send_video ? RTC_CAPTURE_VIDEO_BITRATE_BPS : 0u);
    const uint32_t min_bps =
        reserve + (p->opts.send_video ? RTC_VIDEO_MIN_BPS : 0u);
    xrtc_pc_set_send_bitrate_limits(p->pc, min_bps,
                                    p->opts.send_video ? 2500000u : start);
    xrtc_pc_set_send_bitrate_start(p->pc, start);
    if (p->opts.send_video) {
        xrtc_pc_on_target_bitrate(p->pc, on_target_bitrate, p);
        p->v_track =
            xrtc_pc_create_local_track(p->pc, XRTC_MEDIA_VIDEO, "v0");
        if (p->v_track == NULL)
            return false;
        // add_track 产生 sendonly transceiver。
        p->v_tx = xrtc_pc_add_track(p->pc, p->v_track, "s0");
        if (p->v_tx == NULL)
            return false;
    }
    if (p->opts.send_audio) {
        p->a_track =
            xrtc_pc_create_local_track(p->pc, XRTC_MEDIA_AUDIO, "a0");
        if (p->a_track == NULL)
            return false;
        p->a_tx = xrtc_pc_add_track(p->pc, p->a_track, "s0");
        if (p->a_tx == NULL)
            return false;
    }

    if (!xrtc_pc_create_offer(p->pc, out_sdp, cap)) {
        XRTC_LOGE("[pub] create_offer failed");
        return false;
    }
    if (!xrtc_pc_set_local_description(p->pc, XRTC_SDP_OFFER, out_sdp)) {
        XRTC_LOGE("[pub] set_local_description(offer) failed");
        return false;
    }
    return true;
}

bool ms_publisher_set_answer(MsPublisher *p, const char *answer_sdp) {
    if (p == NULL || p->pc == NULL || answer_sdp == NULL)
        return false;
    if (!xrtc_pc_set_remote_description(p->pc, XRTC_SDP_ANSWER, answer_sdp)) {
        XRTC_LOGE("[pub] set_remote_description(answer) failed");
        return false;
    }
    return true;
}

bool ms_publisher_start_capture(MsPublisher *p) {
    if (p == NULL || p->capture != NULL)
        return false;
    RtcCaptureOpts copts;
    memset(&copts, 0, sizeof(copts));
    copts.input_file = p->opts.input_file;
    copts.use_real_devices = false;
    p->capture = rtc_capture_create(&copts);
    if (p->capture == NULL)
        return false;
    return rtc_capture_start(p->capture, on_video_frame, p, on_audio_frame,
                             p);
}

void ms_publisher_stop_capture(MsPublisher *p) {
    if (p == NULL)
        return;
    // 先断开 PC 的异步码率回调并摘下指针，再销毁 capture——防止
    // user_queue 中尚未消费的回调访问已释放对象。
    if (p->pc != NULL)
        xrtc_pc_on_target_bitrate(p->pc, NULL, NULL);
    RtcCapture *old = p->capture;
    p->capture = NULL;
    if (old != NULL)
        rtc_capture_destroy(old);
}

XrtcPeerConnectionState ms_publisher_state(MsPublisher *p) {
    return p != NULL ? (XrtcPeerConnectionState)p->conn_state
                     : XRTC_PC_CLOSED;
}

void ms_publisher_send_stats(MsPublisher *p, uint64_t *packets,
                             uint64_t *bytes) {
    *packets = 0;
    *bytes = 0;
    if (p == NULL || p->pc == NULL)
        return;
    XrtcStats stats[16];
    const uint32_t n = xrtc_pc_get_stats(p->pc, stats, 16);
    for (uint32_t i = 0; i < n; ++i) {
        if (stats[i].type == XRTC_STATS_OUTBOUND_RTP) {
            *packets += stats[i].packets_sent;
            *bytes += stats[i].bytes_sent;
        }
    }
}

void ms_publisher_destroy(MsPublisher *p) {
    if (p == NULL)
        return;
    ms_publisher_stop_capture(p);
    if (p->pc != NULL) {
        xrtc_pc_destroy(p->pc);
        p->pc = NULL;
    }
    if (p->v_tx != NULL)
        xrtc_transceiver_unref(p->v_tx);
    if (p->a_tx != NULL)
        xrtc_transceiver_unref(p->a_tx);
    if (p->v_track != NULL)
        xrtc_track_unref(p->v_track);
    if (p->a_track != NULL)
        xrtc_track_unref(p->a_track);
    free(p);
}
