// 通用定时器队列实现。
//
// 调度循环固定使用 select 睡眠：依据 steady_clock 计算最近期限作为 select
// 超时，新增/取消/停止经唤醒 fd（POSIX 管道 / Windows 环回 UDP 对）打断
// 阻塞。不使用条件变量——嵌入式平台不同内核的 futex 与调度器组合行为差异
// 大，select 超时的跨设备表现更可预期。取消只标记条目，堆清理在取顶时完成。

#include "net/timer_queue.h"

#include <algorithm>
#include <cerrno>
#include <cstring>

#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

#include "net/logger.h"

namespace xrtc {

namespace {

#ifdef _WIN32
// Winsock 需要 WSAStartup 后才能创建 socket；进程级初始化一次即可。
bool EnsureWinsockInitialized() {
    static const bool ok = [] {
        WSADATA data;
        return WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    return ok;
}
#endif

}  // namespace

TimerQueue::TimerQueue() {
    if (!CreateWakeup()) {
        XRTC_LOGE("timer_queue: create wakeup failed");
        running_.store(false, std::memory_order_release);
        return;
    }
    thread_ = std::thread(&TimerQueue::Loop, this);
}

TimerQueue::~TimerQueue() {
    Shutdown();
    CloseWakeup();
}

bool TimerQueue::CreateWakeup() {
#ifdef _WIN32
    if (!EnsureWinsockInitialized()) return false;
    wake_rx_ = socket(AF_INET, SOCK_DGRAM, 0);
    if (wake_rx_ == INVALID_SOCKET) return false;
    u_long enabled = 1;
    if (ioctlsocket(wake_rx_, FIONBIO, &enabled) != 0) {
        CloseWakeup();
        return false;
    }
    sockaddr_in bind_addr{};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(wake_rx_, reinterpret_cast<sockaddr*>(&bind_addr),
             sizeof(bind_addr)) != 0) {
        CloseWakeup();
        return false;
    }
    wake_addr_ = {};
    int actual_len = sizeof(wake_addr_);
    if (getsockname(wake_rx_, reinterpret_cast<sockaddr*>(&wake_addr_),
                    &actual_len) != 0) {
        CloseWakeup();
        return false;
    }
    wake_tx_ = socket(AF_INET, SOCK_DGRAM, 0);
    if (wake_tx_ == INVALID_SOCKET) {
        CloseWakeup();
        return false;
    }
    enabled = 1;
    if (ioctlsocket(wake_tx_, FIONBIO, &enabled) != 0) {
        CloseWakeup();
        return false;
    }
    return true;
#else
    if (::pipe(wake_pipe_) != 0) return false;
    for (int i = 0; i < 2; ++i) {
        const int flags = fcntl(wake_pipe_[i], F_GETFL, 0);
        if (flags < 0 || fcntl(wake_pipe_[i], F_SETFL, flags | O_NONBLOCK) != 0) {
            CloseWakeup();
            return false;
        }
    }
    return true;
#endif
}

void TimerQueue::CloseWakeup() {
#ifdef _WIN32
    if (wake_rx_ != INVALID_SOCKET) { closesocket(wake_rx_); wake_rx_ = INVALID_SOCKET; }
    if (wake_tx_ != INVALID_SOCKET) { closesocket(wake_tx_); wake_tx_ = INVALID_SOCKET; }
#else
    for (int i = 0; i < 2; ++i) {
        if (wake_pipe_[i] >= 0) { ::close(wake_pipe_[i]); wake_pipe_[i] = -1; }
    }
#endif
}

void TimerQueue::Wake() {
#ifdef _WIN32
    if (wake_tx_ == INVALID_SOCKET) return;
    const char byte = 1;
    (void)sendto(wake_tx_, &byte, 1, 0,
                 reinterpret_cast<const sockaddr*>(&wake_addr_),
                 sizeof(wake_addr_));
#else
    if (wake_pipe_[1] < 0) return;
    const char byte = 1;
    // 管道满（连续多次 Wake 未排水）时写失败无妨：读端已有数据，select 必醒。
    (void)!::write(wake_pipe_[1], &byte, 1);
#endif
}

void TimerQueue::DrainWakeup() {
    char buffer[64];
#ifdef _WIN32
    while (recv(wake_rx_, buffer, sizeof(buffer), 0) > 0) {}
#else
    while (::read(wake_pipe_[0], buffer, sizeof(buffer)) > 0) {}
#endif
}

TimerQueue::TimerId TimerQueue::AddTimer(std::chrono::milliseconds delay,
                                          std::chrono::milliseconds interval,
                                          Callback cb) {
    if (!cb) return 0;
    TimerId id = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!running_.load(std::memory_order_acquire)) return 0;

        Entry e;
        e.id = next_id_++;
        id = e.id;
        e.next_fire = std::chrono::steady_clock::now() + delay;
        e.interval = interval;
        e.cb = std::move(cb);
        e.canceled = false;
        heap_.push_back(std::move(e));
        std::push_heap(heap_.begin(), heap_.end());
    }
    // 锁外唤醒：新定时器可能早于当前 select 的截止时间。
    Wake();
    return id;
}

bool TimerQueue::Cancel(TimerId id) {
    if (id == 0) return false;
    bool found = false;
    Callback released_cb;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (std::size_t i = 0; i < heap_.size(); ++i) {
            if (heap_[i].id == id && !heap_[i].canceled) {
                released_cb = std::move(heap_[i].cb);
                heap_[i] = std::move(heap_.back());
                heap_.pop_back();
                std::make_heap(heap_.begin(), heap_.end());
                found = true;
                break;
            }
        }
        if (running_id_ == id && !running_canceled_) {
            running_canceled_ = true;
            found = true;
        }
    }
    // 锁外析构被移除的闭包，避免闭包析构重入 TimerQueue 造成死锁。
    released_cb = nullptr;
    if (found) Wake();
    return found;
}

void TimerQueue::Shutdown() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        // store 只能用 relaxed/release/seq_cst（acq_rel 是非法的 store 序，
        // MSVC Debug CRT 会断言 "Invalid memory order"）。
        running_.store(false, std::memory_order_release);
    }
    Wake();
    if (thread_.joinable()) thread_.join();
    std::lock_guard<std::mutex> lk(mu_);
    heap_.clear();
}

void TimerQueue::Loop() {
    for (;;) {
        Entry due{};
        bool has_due = false;
        long wait_ms = -1;  // -1 = 无限等待，直到 Wake()
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!running_.load(std::memory_order_acquire)) return;
            // 移除已取消项（堆顶）
            while (!heap_.empty() && heap_.front().canceled) {
                std::pop_heap(heap_.begin(), heap_.end());
                heap_.pop_back();
            }
            if (!heap_.empty()) {
                const auto now = std::chrono::steady_clock::now();
                if (heap_.front().next_fire <= now) {
                    due = std::move(heap_.front());
                    std::pop_heap(heap_.begin(), heap_.end());
                    heap_.pop_back();
                    running_id_ = due.id;
                    running_canceled_ = false;
                    has_due = true;
                } else {
                    const auto diff_ms =
                        std::chrono::ceil<std::chrono::milliseconds>(
                            heap_.front().next_fire - now).count();
                    constexpr auto kMaxSelectWaitMs =
                        std::chrono::milliseconds(3600 * 1000).count();
                    wait_ms = static_cast<long>(
                        std::clamp(diff_ms, decltype(diff_ms){0}, kMaxSelectWaitMs));
                }
            }
        }

        if (has_due) {
            // 出堆后执行（不持锁），避免回调阻塞队列。
            if (due.cb) due.cb();
            {
                std::lock_guard<std::mutex> lk(mu_);
                const bool canceled = due.canceled ||
                                      (running_id_ == due.id && running_canceled_);
                running_id_ = 0;
                running_canceled_ = false;
                if (!running_.load(std::memory_order_acquire)) return;
                if (due.interval.count() > 0 && !canceled) {
                    due.next_fire = std::chrono::steady_clock::now() + due.interval;
                    heap_.push_back(std::move(due));
                    std::push_heap(heap_.begin(), heap_.end());
                }
            }
            continue;
        }

        // 固定 select 睡眠：超时即最近定时器期限；唤醒 fd 可读说明有新
        // 定时器/取消/停止，排水后回到循环头部重新计算。
#ifdef _WIN32
        const SOCKET wake_fd = wake_rx_;
        const int nfds = 0;  // Windows select 忽略第一个参数
#else
        const int wake_fd = wake_pipe_[0];
        const int nfds = wake_fd + 1;
#endif
        fd_set read_set;
        FD_ZERO(&read_set);
        FD_SET(wake_fd, &read_set);
        timeval tv{};
        timeval* ptv = nullptr;
        if (wait_ms >= 0) {
            tv.tv_sec = wait_ms / 1000;
            tv.tv_usec = (wait_ms % 1000) * 1000;
            ptv = &tv;
        }
        const int rc = select(nfds, &read_set, nullptr, nullptr, ptv);
        if (rc > 0 && FD_ISSET(wake_fd, &read_set)) {
            DrainWakeup();
        }
        // 超时与 EINTR 都直接回到循环头部重新计算期限。
    }
}

}  // namespace xrtc
