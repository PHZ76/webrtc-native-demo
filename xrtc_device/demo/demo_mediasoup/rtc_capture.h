// rtc_capture.h — 基于 FFmpeg 的音视频采集与编码模块（H.264 + Opus）。
// 视频、音频各自独立线程，默认使用 lavfi 虚拟源，支持本地文件循环回放及真实采集设备。
// 线程模型：编码回调在采集线程触发；request_keyframe / set_bitrate 可由任意线程安全调用。
// 所有权：create 返回 owned，与 destroy 配对（= stop + 释放）。

#ifndef RTC_CAPTURE_H_
#define RTC_CAPTURE_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct RtcCapture RtcCapture;

/// @brief Annex-B H.264 编码帧回调；data 仅回调期间有效。
typedef void (*RtcCaptureVideoFn)(const uint8_t *data, uint32_t size,
                                  bool keyframe, uint64_t pts_ms, void *user);
/// @brief Opus 编码帧回调；data 仅回调期间有效。
typedef void (*RtcCaptureAudioFn)(const uint8_t *data, uint32_t size,
                                  uint64_t pts_ms, uint64_t duration_ms,
                                  void *user);

typedef struct RtcCaptureOpts {
    const char *input_file; // NULL = 不使用文件源
    bool use_real_devices;  // false = 强制 lavfi 虚拟源（默认，推荐）
} RtcCaptureOpts;

/// @brief 创建采集器（owned）。
RtcCapture *rtc_capture_create(const RtcCaptureOpts *opts);
/// @brief 启动视频/音频采集线程；回调立即生效。
bool rtc_capture_start(RtcCapture *c, RtcCaptureVideoFn vfn, void *vuser,
                       RtcCaptureAudioFn afn, void *auser);

/// @brief 视频/音频源就绪（编码管线已建立）。
bool rtc_capture_has_video(RtcCapture *c);
bool rtc_capture_has_audio(RtcCapture *c);

/// @brief 远端 PLI/FIR：视频线程下一帧强制 IDR（无需重建编码器）。
void rtc_capture_request_keyframe(RtcCapture *c);
/// @brief GCC 目标码率入口：任意线程可调，视频线程下一帧边界生效。
void rtc_capture_set_bitrate(RtcCapture *c, uint32_t bitrate_bps);

/// @brief 停线程 + 释放。
void rtc_capture_destroy(RtcCapture *c);

#ifdef __cplusplus
}
#endif

#endif // RTC_CAPTURE_H_
