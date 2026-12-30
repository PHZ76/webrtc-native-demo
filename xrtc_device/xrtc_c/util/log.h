// log.h — 内部日志接口。
//
// 用法：XRTC_LOGD("msg %d", n)。级别过滤见 xrtc_set_log_level；
// 输出默认 stdout/stderr，可经 xrtc_set_log_sink 接管（见 xrtc.h）。

#ifndef XRTC_UTIL_LOG_H_
#define XRTC_UTIL_LOG_H_

#include "xrtc.h"

// 输出一条日志（内部接口；业务用下方宏）。
void xrtc_log_write(XrtcLogLevel level, const char *file, int line,
                    const char *fmt, ...);

// 日志后端初始化（内部接口；由 xrtc_init 调用）。
void xrtc_log_backend_init(void);
void xrtc_log_set_level(XrtcLogLevel level);
void xrtc_log_set_sink(XrtcLogSink cb, void *user);

#define XRTC_LOGV(fmt, ...) xrtc_log_write(XRTC_LOG_VERBOSE, __FILE__, __LINE__, fmt, ##__VA_ARGS__)
#define XRTC_LOGD(fmt, ...) xrtc_log_write(XRTC_LOG_DEBUG, __FILE__, __LINE__, fmt, ##__VA_ARGS__)
#define XRTC_LOGI(fmt, ...) xrtc_log_write(XRTC_LOG_INFO, __FILE__, __LINE__, fmt, ##__VA_ARGS__)
#define XRTC_LOGW(fmt, ...) xrtc_log_write(XRTC_LOG_WARN, __FILE__, __LINE__, fmt, ##__VA_ARGS__)
#define XRTC_LOGE(fmt, ...) xrtc_log_write(XRTC_LOG_ERROR, __FILE__, __LINE__, fmt, ##__VA_ARGS__)

#endif // XRTC_UTIL_LOG_H_
