// rtc_session.h — 单个浏览器 viewer 的 PeerConnection 会话。
//
// 封装音视频本地轨、DataChannel、offer/answer 协商、trickle ICE
// （answer 到达前暂存远端候选）及远端 PLI/FIR 关键帧请求转发。
// 回调在 xrtc 内部线程触发，回调内不可直接销毁本会话。

#ifndef RTC_SESSION_H_
#define RTC_SESSION_H_

#include <stdbool.h>
#include <stdint.h>

#include "xrtc.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct RtcSession RtcSession;

typedef struct RtcSessionOpts {
    bool send_video;
    bool send_audio;
    bool enable_data_channel;
} RtcSessionOpts;

// 本地候选回调（已序列化为 RFC8829 JSON，由调用方经 WebSocket 发出）。
typedef void (*RtcSessionOnIceFn)(const char *candidate_json, void *user);
typedef void (*RtcSessionOnStateFn)(XrtcPeerConnectionState state,
                                     void *user);
// 远端关键帧请求（PLI/FIR），用于通知采集侧强制输出 IDR。
typedef void (*RtcSessionOnKeyframeFn)(XrtcMediaKind kind, void *user);

RtcSession *rtc_session_create(const RtcSessionOpts *opts);
void rtc_session_set_on_ice(RtcSession *s, RtcSessionOnIceFn fn,
                             void *user);
void rtc_session_set_on_state(RtcSession *s, RtcSessionOnStateFn fn,
                               void *user);
void rtc_session_set_on_keyframe(RtcSession *s, RtcSessionOnKeyframeFn fn,
                                  void *user);

// 生成 offer 并设为 local description。
bool rtc_rtc_session_create_offer(RtcSession *s, char *out_sdp,
                               uint32_t out_cap);
// 应用远端 answer，并 flush 暂存的远端 ICE 候选。
bool rtc_session_apply_answer(RtcSession *s, const char *sdp);
// 添加远端 ICE 候选（有无 "candidate:" 前缀均可）。
void rtc_session_add_ice(RtcSession *s, const char *candidate_line);

// 获取本地音视频轨（会话存活期间有效）。
XrtcMediaTrack *rtc_session_video_track(RtcSession *s);
XrtcMediaTrack *rtc_session_audio_track(RtcSession *s);

typedef struct RtcSessionStats {
    uint64_t inbound_video_frames;
    uint64_t inbound_video_bytes;
    uint64_t inbound_audio_frames;
    uint64_t inbound_audio_bytes;
} RtcSessionStats;
void rtc_session_stats_snapshot(RtcSession *s, RtcSessionStats *out);

void rtc_session_destroy(RtcSession *s);

#ifdef __cplusplus
}
#endif

#endif // RTC_SESSION_H_
