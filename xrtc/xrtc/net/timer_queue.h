#ifndef XRTC_COMMON_TIMER_QUEUE_H_
#define XRTC_COMMON_TIMER_QUEUE_H_

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/select.h>
#endif

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace xrtc {

/// @brief 通用单线程定时器队列。
/// @note 网络 I/O 定时器优先使用 EventLoop；该队列适用于不依赖 I/O 线程的任务。
/// @details 调度循环固定使用 select 睡眠 + 唤醒 fd，不用条件变量：
/// 嵌入式平台上不同内核对 futex/调度器组合的实现差异大，select 超时
/// 的行为可预期性更好（GCC 5ms 节拍、ICE 编排定时器都依赖此队列）。
class TimerQueue {
 public:
    using TimerId = std::uint64_t;
    using Callback = std::function<void()>;

    TimerQueue();
    ~TimerQueue();

    TimerQueue(const TimerQueue&) = delete;
    TimerQueue& operator=(const TimerQueue&) = delete;

    /// @brief 添加定时器；delay 后首次触发，interval 为 0 时仅触发一次。
    TimerId AddTimer(std::chrono::milliseconds delay,
                     std::chrono::milliseconds interval,
                     Callback cb);

    /// @brief 取消定时器；已被调度的回调仍可能执行一次。
    bool Cancel(TimerId id);

    /// @brief 停止队列并等待调度线程退出。
    void Shutdown();

 private:
    struct Entry {
        TimerId id;
        std::chrono::steady_clock::time_point next_fire;
        std::chrono::milliseconds interval;
        Callback cb;
        bool canceled;

        // priority_queue 默认大根；用 > 比较实现"最早触发优先"。
        bool operator<(const Entry& other) const { return next_fire > other.next_fire; }
    };

    void Loop();
    bool CreateWakeup();
    void CloseWakeup();
    // 打断调度线程的 select 阻塞，使新增/取消/停止立即生效。
    void Wake();
    void DrainWakeup();

    std::mutex mu_;
    std::thread thread_;
    std::atomic<bool> running_{true};

    // priority_queue 不便于支持 cancel；改用排序 vector + linear find on cancel
    // （时间复杂度可接受，因为 cancel 频率低）。
    std::vector<Entry> heap_;
    TimerId next_id_ = 1;
    // 当前正在锁外执行回调的定时器 ID 及其取消标记：防止周期定时器在回调执行
    // 期间被 Cancel() 时因已出堆漏检而在回调返回后重新入堆"复活"。
    TimerId running_id_ = 0;
    bool running_canceled_ = false;

#ifdef _WIN32
    // Windows 的 select 只接受 socket：用环回 UDP 对做唤醒（同 EventLoop）。
    SOCKET wake_rx_ = INVALID_SOCKET;
    SOCKET wake_tx_ = INVALID_SOCKET;
    sockaddr_in wake_addr_{};
#else
    int wake_pipe_[2] = {-1, -1};
#endif
};

}  // namespace xrtc

#endif  // XRTC_COMMON_TIMER_QUEUE_H_
