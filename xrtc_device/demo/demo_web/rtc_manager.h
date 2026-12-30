// rtc_manager.h — viewer 注册表、采集帧广播与异步会话回收。
//
// 线程安全：add/remove/push 可在任意线程调用；连接进入 FAILED/CLOSED
// 终态后，由专用移除线程异步销毁会话，避免在回调线程中直接析构。

#ifndef RTC_MANAGER_H_
#define RTC_MANAGER_H_

#include <stdbool.h>
#include <stdint.h>

#include "rtc_session.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RTC_MANAGER_MAX_VIEWERS 16

typedef struct RtcManager RtcManager;

// 向指定 viewer 的 WebSocket 发送 JSON 文本。
typedef void (*RtcManagerSendFn)(const char *json, void *user);
// 远端关键帧请求回调（通知采集侧强制 IDR）。
typedef void (*RtcManagerKeyframeFn)(XrtcMediaKind kind, void *user);

RtcManager *rtc_manager_create(void);
void rtc_manager_destroy(RtcManager *m);

// 新建 viewer 会话并生成 offer SDP，返回分配的 viewer id。
bool rtc_manager_add_viewer(RtcManager *m, RtcManagerSendFn send_fn,
                             void *send_user, const RtcSessionOpts *opts,
                             RtcManagerKeyframeFn kf_fn, void *kf_user,
                             char *vid_out, uint32_t vid_cap, char *offer_out,
                             uint32_t offer_cap);
// 应用远端 answer SDP。
bool rtc_manager_set_answer(RtcManager *m, const char *vid, const char *sdp);
// 添加远端 ICE 候选。
void rtc_manager_add_ice(RtcManager *m, const char *vid,
                          const char *candidate_line);
// 移除指定 viewer（幂等）。
void rtc_manager_remove_viewer(RtcManager *m, const char *vid);

// 向所有活跃 viewer 广播编码后的音视频帧。
void rtc_manager_push_video(RtcManager *m, const uint8_t *data,
                             uint32_t size, bool keyframe);
void rtc_manager_push_audio(RtcManager *m, const uint8_t *data,
                             uint32_t size, uint64_t duration_ms);

uint32_t rtc_manager_viewer_count(RtcManager *m);
void rtc_manager_stats_snapshot(RtcManager *m, RtcSessionStats *out);

#ifdef __cplusplus
}
#endif

#endif // RTC_MANAGER_H_
