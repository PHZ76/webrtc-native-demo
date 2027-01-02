// Logger implementation for xrtc — see logger.h for design notes.

#include "net/logger.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace xrtc {

namespace {

constexpr std::size_t kMaxFormatLength = 1024;
// 待写队列上限。日志洪峰（如对端高频打日志的调试开关）下超出部分直接丢弃，
// 换取调用线程（通常是 ICE IO 线程）永不阻塞；丢弃数会补发一条提示行。
constexpr std::size_t kMaxPendingLines = 4096;

std::atomic<int> g_level_{static_cast<int>(LogLevel::kInfo)};
thread_local bool g_is_logger_worker = false;

const char* LevelStr(LogLevel level) {
    switch (level) {
        case LogLevel::kVerbose: return "VRB";
        case LogLevel::kDebug:   return "DBG";
        case LogLevel::kInfo:    return "INF";
        case LogLevel::kWarn:    return "WRN";
        case LogLevel::kError:   return "ERR";
        case LogLevel::kFatal:   return "FTL";
        case LogLevel::kSilent:  return "SLN";
    }
    return "SLN";
}

// 当前时间戳格式化为 "YYYY-MM-DD HH:MM:SS.mmm "（含尾随空格）。
// 写入到 buf；返回写入字符数（不含 \0）。
std::size_t FormatTimestamp(char* buf, std::size_t buf_len) {
    using namespace std::chrono;
    auto now = system_clock::now();
    std::time_t secs = system_clock::to_time_t(now);
    auto millis = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;

    std::tm tm_buf{};
#if defined(_WIN32)
    localtime_s(&tm_buf, &secs);
#else
    localtime_r(&secs, &tm_buf);
#endif

    int written = std::snprintf(buf, buf_len, "%04d-%02d-%02d %02d:%02d:%02d.%03d ",
                                 tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday,
                                 tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec,
                                 static_cast<int>(millis.count()));
    if (written < 0) {
        return 0;
    }
    std::size_t n = static_cast<std::size_t>(written);
    return (n < buf_len) ? n : (buf_len - 1);
}

// 后台日志线程核心。Meyers singleton：首次使用时构造（并启动线程），
// 进程退出时析构——置停止位、唤醒线程、等待剩余日志冲刷完毕后 join。
class LoggerCore {
public:
    static LoggerCore& Instance() {
        static LoggerCore core;
        return core;
    }

    void SetHook(LogPrinter fn) {
        std::lock_guard<std::mutex> lk(mu_);
        hook_ = std::move(fn);
    }

    // 调用线程路径：仅入队，绝不触碰 IO。队列满则丢弃并计数。
    void Enqueue(LogLevel level, const char* data, std::size_t len) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (queue_.size() >= kMaxPendingLines) {
                dropped_.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            queue_.emplace_back(level, std::string(data, len));
        }
        cv_.notify_one();
    }

    // 阻塞直到当前已入队的日志全部写出（含正在写的那批）。
    void Flush() {
        std::unique_lock<std::mutex> lk(mu_);
        drained_cv_.wait(lk, [this] { return queue_.empty() && !writing_; });
    }

    // 防止 hook 内部再打日志时，fatal 路径的 Flush 自锁。
    bool IsWorkerThread() const {
        return g_is_logger_worker;
    }

private:
    struct Item {
        Item(LogLevel lvl, std::string text) : level(lvl), line(std::move(text)) {}
        LogLevel level;
        std::string line;
    };

    LoggerCore() : worker_([this] { Run(); }) {}

    ~LoggerCore() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
        }
        cv_.notify_one();
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    // 仅在工作线程调用（持锁外）。hook 本身可能做 IO（写文件/网络），
    // 这正是要挪到后台线程的原因。
    void WriteLine(LogLevel level, std::string_view line) {
        LogPrinter hook;
        {
            std::lock_guard<std::mutex> lk(mu_);
            hook = hook_;
        }
        if (hook) {
            hook(level, line);
        } else {
            std::FILE* out = (level >= LogLevel::kWarn) ? stderr : stdout;
            std::fwrite(line.data(), 1, line.size(), out);
            std::fflush(out);
        }
    }

    void Run() {
        g_is_logger_worker = true;
        std::deque<Item> batch;
        for (;;) {
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [this] { return stop_ || !queue_.empty(); });
                if (stop_ && queue_.empty()) {
                    return;
                }
                writing_ = true;
                batch.swap(queue_);
            }

            // 队列曾溢出：补发一条丢弃提示，避免静默丢日志。
            const unsigned long long dropped =
                dropped_.exchange(0, std::memory_order_relaxed);
            if (dropped > 0) {
                char notice[128];
                const int n = std::snprintf(notice, sizeof(notice),
                                            "[logger] dropped %llu line(s): queue full\n",
                                            dropped);
                if (n > 0) {
                    WriteLine(LogLevel::kWarn,
                              std::string_view(notice, static_cast<std::size_t>(n)));
                }
            }

            for (const Item& item : batch) {
                WriteLine(item.level, item.line);
            }
            batch.clear();

            {
                std::lock_guard<std::mutex> lk(mu_);
                writing_ = false;
            }
            drained_cv_.notify_all();
        }
    }

    std::mutex mu_;
    std::condition_variable cv_;
    std::condition_variable drained_cv_;
    std::deque<Item> queue_;
    LogPrinter hook_;
    bool writing_ = false;
    bool stop_ = false;
    std::thread worker_;
    std::atomic<unsigned long long> dropped_{0};
};

}  // namespace

void SetLogLevel(LogLevel level) {
    g_level_.store(static_cast<int>(level), std::memory_order_relaxed);
}

LogLevel GetLogLevel() {
    return static_cast<LogLevel>(g_level_.load(std::memory_order_relaxed));
}

void SetLogPrinter(LogPrinter fn) {
    LoggerCore::Instance().SetHook(std::move(fn));
}

void FlushLog() {
    LoggerCore::Instance().Flush();
}

void Log(LogLevel level, const char* file, int line, const char* fmt, ...) {
    std::va_list args;
    va_start(args, fmt);
    detail::LogV(level, file, line, fmt, args);
    va_end(args);
}

namespace detail {

void LogV(LogLevel level, const char* file, int line, const char* fmt, std::va_list args) {
    if (static_cast<int>(level) < g_level_.load(std::memory_order_relaxed) ||
        level == LogLevel::kSilent) {
        return;
    }

    // 以下格式化全部发生在调用线程：时间戳反映真实打日志时刻，
    // 且调用方只做纯 CPU 的 snprintf，不触碰任何 IO。
    char buf[kMaxFormatLength];
    std::size_t off = FormatTimestamp(buf, sizeof(buf));

    // 级别 + 可选 file:line。
    int header = std::snprintf(buf + off, sizeof(buf) - off, "%s ", LevelStr(level));
    if (header > 0) {
        off += static_cast<std::size_t>(header);
        if (off >= sizeof(buf)) {
            off = sizeof(buf) - 1;
        }
    }

    if (file != nullptr && off + 4 < sizeof(buf)) {
        // 仅取文件名末段。
        const char* base = std::strrchr(file, '/');
        const char* base2 = std::strrchr(file, '\\');
        if (base2 != nullptr && (base == nullptr || base2 > base)) {
            base = base2;
        }
        const char* short_name = (base != nullptr) ? base + 1 : file;
        int n = std::snprintf(buf + off, sizeof(buf) - off, "[%s:%d] ", short_name, line);
        if (n > 0) {
            off += static_cast<std::size_t>(n);
            if (off >= sizeof(buf)) {
                off = sizeof(buf) - 1;
            }
        }
    }

    // 用户消息。
    if (off < sizeof(buf)) {
        int n = std::vsnprintf(buf + off, sizeof(buf) - off, fmt, args);
        if (n > 0) {
            off += static_cast<std::size_t>(n);
            if (off >= sizeof(buf)) {
                off = sizeof(buf) - 1;
            }
        }
    }

    // 末尾换行（如未自带）。
    if (off + 1 < sizeof(buf) && (off == 0 || buf[off - 1] != '\n')) {
        buf[off++] = '\n';
    }
    if (off >= sizeof(buf)) {
        off = sizeof(buf) - 1;
    }
    buf[off] = '\0';

    LoggerCore& core = LoggerCore::Instance();
    core.Enqueue(level, buf, off);
    if (level == LogLevel::kFatal && !core.IsWorkerThread()) {
        // Fatal 通常伴随进程退出/abort，同步等写出，保证最后一行不丢。
        core.Flush();
    }
}

}  // namespace detail

}  // namespace xrtc
