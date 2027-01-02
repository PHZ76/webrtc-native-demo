// xrtc GoogCC 内核日志与断言适配头。
// - 核心状态日志（XRTC_GCC_LOG_*）统一汇入 xrtc 日志系统（[xrtc][gcc]）；
// - 细粒度调试追踪（XRTC_GCC_TRACE_*）默认空展开，避免高频路径刷屏；
// - 断言（XRTC_GCC_DCHECK / XRTC_GCC_UNREACHABLE）映射到标准 assert，无异常。

#ifndef XRTC_RTC_CC_GOOG_CC_COMPAT_CC_LOG_H_
#define XRTC_RTC_CC_GOOG_CC_COMPAT_CC_LOG_H_

#include <cassert>
#include <cinttypes>

#include "net/logger.h"

#ifndef XRTC_GCC_LOGD
#define XRTC_GCC_LOGD(...) XRTC_LOGD(__VA_ARGS__)
#endif
#ifndef XRTC_GCC_LOGI
#define XRTC_GCC_LOGI(...) XRTC_LOGI(__VA_ARGS__)
#endif
#ifndef XRTC_GCC_LOGW
#define XRTC_GCC_LOGW(...) XRTC_LOGW(__VA_ARGS__)
#endif
#ifndef XRTC_GCC_LOGE
#define XRTC_GCC_LOGE(...) XRTC_LOGE(__VA_ARGS__)
#endif

// 高频/内部跟踪宏（保持默认静默）。
#define XRTC_GCC_TRACE_DEV(...) ((void)0)
#define XRTC_GCC_TRACE_DEBUG(...) ((void)0)
#define XRTC_GCC_TRACE_WARN(...) ((void)0)
#define XRTC_GCC_TRACE_ERROR(...) ((void)0)

#define XRTC_GCC_DCHECK(condition) assert((condition))
#define XRTC_GCC_UNREACHABLE(msg) \
    do {                          \
        assert(false && (msg));   \
    } while (0)

#endif  // XRTC_RTC_CC_GOOG_CC_COMPAT_CC_LOG_H_
