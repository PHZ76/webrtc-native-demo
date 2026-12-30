// log.c — 日志实现（见 log.h）。
//
// 线程模型：xrtc_log_write 可从任意线程调用；格式化与输出在调用线程内
// 完成，级别/输出回调经互斥锁读取，保证 sink 替换的一致性。
// 所有权：sink 的 user 指针为 borrowed，生命周期归调用方。

#include "util/log.h"

#include <stdarg.h>
#include <stdio.h>
#include <time.h>

#include "platform/plat_thread.h"

static XrtcPlatMutex g_log_mu;
static bool g_log_mu_ready = false;
static XrtcLogLevel g_min_level = XRTC_LOG_INFO;
static XrtcLogSink g_sink = NULL;
static void *g_sink_user = NULL;

void xrtc_log_backend_init(void) {
    if (g_log_mu_ready)
        return;
    xrtc_plat_mutex_init(&g_log_mu);
    g_log_mu_ready = true;
}

void xrtc_log_set_level(XrtcLogLevel level) {
    xrtc_plat_mutex_lock(&g_log_mu);
    g_min_level = level;
    xrtc_plat_mutex_unlock(&g_log_mu);
}

void xrtc_log_set_sink(XrtcLogSink cb, void *user) {
    xrtc_plat_mutex_lock(&g_log_mu);
    g_sink = cb;
    g_sink_user = user;
    xrtc_plat_mutex_unlock(&g_log_mu);
}

static const char *level_tag(XrtcLogLevel level) {
    switch (level) {
    case XRTC_LOG_VERBOSE: return "V";
    case XRTC_LOG_DEBUG:   return "D";
    case XRTC_LOG_INFO:    return "I";
    case XRTC_LOG_WARN:    return "W";
    case XRTC_LOG_ERROR:   return "E";
    case XRTC_LOG_FATAL:   return "F";
    default:               return "?";
    }
}

void xrtc_log_write(XrtcLogLevel level, const char *file, int line,
                    const char *fmt, ...) {
    XrtcPlatMutex *mu = g_log_mu_ready ? &g_log_mu : NULL;
    XrtcLogSink sink;
    void *sink_user;
    XrtcLogLevel min_level;

    if (mu != NULL)
        xrtc_plat_mutex_lock(mu);
    min_level = g_min_level;
    sink = g_sink;
    sink_user = g_sink_user;
    if (mu != NULL)
        xrtc_plat_mutex_unlock(mu);

    if (level < min_level || min_level == XRTC_LOG_SILENT)
        return;

    // 文件名只取 basename，避免整段路径噪音。
    const char *base = file;
    for (const char *p = file; *p != '\0'; ++p) {
        if (*p == '/' || *p == '\\')
            base = p + 1;
    }

    char buf[1024];
    int off = 0;
    {
        struct timespec ts;
        struct tm tmv;
#ifdef _WIN32
        timespec_get(&ts, TIME_UTC);
        localtime_s(&tmv, &ts.tv_sec);
#else
        clock_gettime(CLOCK_REALTIME, &ts);
        localtime_r(&ts.tv_sec, &tmv);
#endif
        off = snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d.%03d [%s] %s:%d: ",
                       tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                       tmv.tm_hour, tmv.tm_min, tmv.tm_sec, (int)(ts.tv_nsec / 1000000),
                       level_tag(level), base, line);
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf + off, sizeof(buf) - (size_t)off, fmt, ap);
    va_end(ap);

    if (sink != NULL) {
        sink(level, buf, sink_user);
        return;
    }
    FILE *out = level >= XRTC_LOG_WARN ? stderr : stdout;
    fprintf(out, "%s\n", buf);
}
