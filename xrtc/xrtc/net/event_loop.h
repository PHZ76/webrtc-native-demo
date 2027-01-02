#ifndef XRTC_NET_EVENT_LOOP_H_
#define XRTC_NET_EVENT_LOOP_H_

#ifdef _WIN32
#include <winsock2.h>
#else
#include <sys/select.h>
#endif

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <queue>
#include <thread>
#include <unordered_map>
#include <vector>

namespace xrtc {

#ifdef _WIN32
using SocketHandle = SOCKET;
inline constexpr SocketHandle kInvalidSocket = INVALID_SOCKET;
#else
using SocketHandle = int;
inline constexpr SocketHandle kInvalidSocket = -1;
#endif

/// @brief 单线程 I/O 事件循环，负责 socket 可读事件、任务和定时器。
///
/// 注册、投递和停止可从任意线程调用；ReadCallback、Task 和 Timer 回调均在
/// I/O 线程执行。Stop 返回后该线程已退出，不再执行待处理任务。
class EventLoop {
 public:
    using Task = std::function<void()>;
    using ReadCallback = std::function<void()>;
    using WatchId = std::uint64_t;
    using TimerId = std::uint64_t;

    EventLoop();
    ~EventLoop();
    EventLoop(const EventLoop&) = delete;
    EventLoop& operator=(const EventLoop&) = delete;

    /// @brief 创建唤醒 fd（POSIX pipe / Windows UDP 环回 socket）；必须在 Start 前调用。
    bool Init();
    /// @brief 启动专属 I/O 线程。
    bool Start();
    /// @brief 异步投递任务到 I/O 线程。
    /// @return 事件循环已停止或不再接收任务时为 false。
    bool PostTask(Task task);
    /// @brief 在 I/O 线程执行任务并等待完成。
    /// @warning 不得从 I/O 线程调用，否则会死锁。
    bool RunInLoopAndWait(Task task);
    /// @brief 停止 I/O 线程并释放其监视和定时器。
    void Stop();
    bool IsInitialized() const { return initialized_.load(); }
    bool IsRunning() const { return running_.load(); }
    bool IsInIoThread() const;

    /// @brief 注册 socket 可读回调；回调在 I/O 线程执行。
    WatchId AddReadWatch(SocketHandle fd, ReadCallback callback);
    /// @brief 注销一个可读监视；允许从任意线程调用。
    void RemoveReadWatch(WatchId id);
    /// @brief 添加定时器；interval 为零时只触发一次。
    TimerId AddTimer(std::chrono::milliseconds delay,
                     std::chrono::milliseconds interval,
                     Task callback);
    /// @brief 取消定时器；已经开始执行的回调不会被中断。
    bool CancelTimer(TimerId id);

 private:
    using Clock = std::chrono::steady_clock;
    struct Watch { SocketHandle fd; ReadCallback callback; };
    struct Timer { Clock::time_point deadline; std::chrono::milliseconds interval; Task callback; };
    struct TimerNode {
        Clock::time_point deadline;
        TimerId id;
        bool operator<(const TimerNode& other) const { return deadline > other.deadline; }
    };

    bool CreateWakeup();
    bool EnqueueTask(Task task);
    void Wake();
    void DrainWakeup();
    void DrainTasks();
    void RunDueTimers();
    std::chrono::milliseconds NextTimeout();
    void RunIo();

    SocketHandle wakeup_rx_ = kInvalidSocket;
    SocketHandle wakeup_tx_ = kInvalidSocket;
#ifdef _WIN32
    // Windows 唤醒用 UDP 环回 socket 对的目标地址；POSIX 用 pipe 不需要。
    sockaddr_in wakeup_addr_{};
#endif
    std::atomic<bool> initialized_{false};
    std::atomic<bool> running_{false};
    std::thread io_thread_;
    mutable std::mutex io_thread_mu_;
    std::thread::id io_thread_id_;
    std::mutex stop_mu_;

    std::mutex mu_;
    bool accepting_tasks_ = false;
    std::vector<Task> pending_tasks_;
    std::unordered_map<WatchId, Watch> watches_;
    std::unordered_map<TimerId, Timer> timers_;
    std::priority_queue<TimerNode> timer_heap_;
    WatchId next_watch_id_ = 1;
    TimerId next_timer_id_ = 1;
};

/// @brief RAII 定时器包装，生命周期绑定到一个 EventLoop 定时器。
class IoTimer {
 public:
    using Callback = std::function<void()>;
    ~IoTimer() { Cancel(); }
    IoTimer() = default;
    IoTimer(const IoTimer&) = delete;
    IoTimer& operator=(const IoTimer&) = delete;

    /// @brief 启动或替换定时器；periodic 为 false 时仅触发一次。
    bool Start(EventLoop* loop, std::chrono::milliseconds interval,
               Callback cb, bool periodic);
    /// @brief 取消关联定时器；可重复调用。
    void Cancel();

 private:
    EventLoop* loop_ = nullptr;
    EventLoop::TimerId timer_id_ = 0;
};

}  // namespace xrtc
#endif  // XRTC_NET_EVENT_LOOP_H_
