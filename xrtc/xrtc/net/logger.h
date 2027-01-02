#ifndef XRTC_COMMON_LOGGER_H_
#define XRTC_COMMON_LOGGER_H_

#include <cstdarg>
#include <functional>
#include <string_view>

namespace xrtc {

/// @brief 日志严重级别，数值越大表示越严重。
enum class LogLevel : int {
    kVerbose = 1,
    kDebug   = 2,
    kInfo    = 3,
    kWarn    = 4,
    kError   = 5,
    kFatal   = 6,
    kSilent  = 7,
};

/// @brief 设置全局最低输出级别。
void SetLogLevel(LogLevel level);
LogLevel GetLogLevel();

/// @brief 已格式化日志行的输出钩子。
using LogPrinter = std::function<void(LogLevel level, std::string_view formatted_line)>;
void SetLogPrinter(LogPrinter fn);

/// @brief 阻塞至调用前已入队的日志全部写出。
void FlushLog();

/// @brief 按 printf 格式写入一条日志。
/// @param file/line 可选调用点信息。
void Log(LogLevel level, const char* file, int line, const char* fmt, ...);

namespace detail {
/// @internal va_list 版本，供日志宏转发。
void LogV(LogLevel level, const char* file, int line, const char* fmt, std::va_list args);
}  // namespace detail

}  // namespace xrtc

#define XRTC_LOGV(...) ::xrtc::Log(::xrtc::LogLevel::kVerbose, __FILE__, __LINE__, __VA_ARGS__)
#define XRTC_LOGD(...) ::xrtc::Log(::xrtc::LogLevel::kDebug,   __FILE__, __LINE__, __VA_ARGS__)
#define XRTC_LOGI(...) ::xrtc::Log(::xrtc::LogLevel::kInfo,    __FILE__, __LINE__, __VA_ARGS__)
#define XRTC_LOGW(...) ::xrtc::Log(::xrtc::LogLevel::kWarn,    __FILE__, __LINE__, __VA_ARGS__)
#define XRTC_LOGE(...) ::xrtc::Log(::xrtc::LogLevel::kError,   __FILE__, __LINE__, __VA_ARGS__)
#define XRTC_LOGF(...) ::xrtc::Log(::xrtc::LogLevel::kFatal,   __FILE__, __LINE__, __VA_ARGS__)

#endif  // XRTC_COMMON_LOGGER_H_
