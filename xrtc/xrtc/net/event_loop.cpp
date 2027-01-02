// 单线程 I/O 事件循环实现。
//
// 通过唤醒 fd 打断 select 阻塞（POSIX 用 pipe，Windows 用本地 UDP 环回 socket），
// 使跨线程 PostTask、定时器变更和 Stop 能及时生效。任务、读回调和到期定时器
// 均在同一个 I/O 线程运行，避免 socket 监视表的并发访问。

#include "net/event_loop.h"

#include <algorithm>
#include <cerrno>
#include <cstring>

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "net/logger.h"

namespace xrtc {
namespace {

void CloseSocket(SocketHandle fd) {
    if (fd == kInvalidSocket) return;
#ifdef _WIN32
    closesocket(fd);
#else
    close(fd);
#endif
}

bool SetNonBlocking(SocketHandle fd) {
#ifdef _WIN32
    u_long enabled = 1;
    return ioctlsocket(fd, FIONBIO, &enabled) == 0;
#else
    const int flags = fcntl(fd, F_GETFL, 0);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}

#ifdef _WIN32
// Winsock 需要 WSAStartup 后才能创建 socket；进程级初始化一次即可，
// 余额由进程退出时回收，无需配对 WSACleanup。
bool EnsureWinsockInitialized() {
    static const bool ok = [] {
        WSADATA data;
        return WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    return ok;
}
#endif

bool WasInterrupted() {
#ifdef _WIN32
    const int error = WSAGetLastError();
    return error == WSAEINTR;
#else
    return errno == EINTR;
#endif
}

}  // namespace

EventLoop::EventLoop() = default;

EventLoop::~EventLoop() {
    Stop();
    CloseSocket(wakeup_rx_);
    CloseSocket(wakeup_tx_);
}

bool EventLoop::CreateWakeup() {
#ifndef _WIN32
    // POSIX 用 pipe 做唤醒：不依赖 loopback 网卡（精简嵌入式系统 lo 可能未启用，
    // UDP 环回 bind 127.0.0.1 会失败），也不占用 socket 配额。pipe fd 是小整数，
    // 天然满足 select 的 FD_SETSIZE 限制。
    int fds[2];
    if (::pipe(fds) != 0) {
        XRTC_LOGE("event_loop: pipe failed, errno=%d", errno);
        return false;
    }
    if (!SetNonBlocking(fds[0]) || !SetNonBlocking(fds[1])) {
        XRTC_LOGE("event_loop: set pipe nonblocking failed, errno=%d", errno);
        close(fds[0]);
        close(fds[1]);
        return false;
    }
    wakeup_rx_ = fds[0];
    wakeup_tx_ = fds[1];
    return true;
#else
    wakeup_rx_ = socket(AF_INET, SOCK_DGRAM, 0);
    if (wakeup_rx_ == kInvalidSocket || !SetNonBlocking(wakeup_rx_)) return false;
    sockaddr_in bind_addr{};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(wakeup_rx_, reinterpret_cast<sockaddr*>(&bind_addr), sizeof(bind_addr)) != 0) {
        return false;
    }
    wakeup_addr_ = {};
    int actual_len = sizeof(wakeup_addr_);
    if (getsockname(wakeup_rx_, reinterpret_cast<sockaddr*>(&wakeup_addr_), &actual_len) != 0) {
        return false;
    }
    wakeup_tx_ = socket(AF_INET, SOCK_DGRAM, 0);
    return wakeup_tx_ != kInvalidSocket && SetNonBlocking(wakeup_tx_);
#endif
}

bool EventLoop::Init() {
    if (initialized_.exchange(true)) return true;
#ifdef _WIN32
    if (!EnsureWinsockInitialized()) {
        XRTC_LOGE("event_loop: WSAStartup failed");
        initialized_.store(false);
        return false;
    }
#endif
    if (!CreateWakeup()) {
        XRTC_LOGE("event_loop: create wakeup failed");
        CloseSocket(wakeup_rx_); wakeup_rx_ = kInvalidSocket;
        CloseSocket(wakeup_tx_); wakeup_tx_ = kInvalidSocket;
        initialized_.store(false);
        return false;
    }
    return true;
}

bool EventLoop::Start() {
    if (!initialized_.load()) return false;
    if (running_.exchange(true)) return true;
    if (io_thread_.joinable()) {
        // 已退出但未被 Stop() 回收的线程不能被新的 std::thread 覆盖。
        running_.store(false);
        XRTC_LOGE("event_loop: Start() called before previous IO thread was joined");
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mu_);
        accepting_tasks_ = true;
    }
    io_thread_ = std::thread(&EventLoop::RunIo, this);
    return true;
}

void EventLoop::Wake() {
    if (wakeup_tx_ == kInvalidSocket || wakeup_rx_ == kInvalidSocket) return;
    const char byte = 1;
#ifndef _WIN32
    // 非阻塞写；管道已满（唤醒字节尚未消费）时 EAGAIN 可忽略——I/O 线程醒来
    // 后 DrainWakeup 会清空管道并处理全部待办，不需要重复唤醒字节。
    if (::write(wakeup_tx_, &byte, 1) < 0 && errno != EAGAIN) {
        XRTC_LOGW("event_loop: wakeup write failed, errno=%d", errno);
    }
#else
    const int len = sizeof(wakeup_addr_);
    const int sent = sendto(wakeup_tx_, &byte, 1, 0,
                            reinterpret_cast<const sockaddr*>(&wakeup_addr_), len);
    if (sent < 0) {
        XRTC_LOGW("event_loop: wakeup sendto failed, error=%d", WSAGetLastError());
    }
#endif
}

bool EventLoop::EnqueueTask(Task task) {
    if (!task || !initialized_.load()) return false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!accepting_tasks_) return false;
        pending_tasks_.push_back(std::move(task));
    }
    Wake();
    return true;
}

bool EventLoop::PostTask(Task task) {
    return EnqueueTask(std::move(task));
}

bool EventLoop::RunInLoopAndWait(Task task) {
    if (!task || !initialized_.load()) return false;
    if (IsInIoThread()) {
        task();
        return true;
    }
    struct Completion {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
    };
    auto completion = std::make_shared<Completion>();
    if (!EnqueueTask([task = std::move(task), completion]() mutable {
            try {
                task();
            } catch (...) {
                XRTC_LOGE("event_loop: synchronous task threw an exception");
            }
            {
                std::lock_guard<std::mutex> lock(completion->mu);
                completion->done = true;
            }
            completion->cv.notify_one();
        })) {
        return false;
    }
    std::unique_lock<std::mutex> lock(completion->mu);
    completion->cv.wait(lock, [&completion] { return completion->done; });
    return true;
}

bool EventLoop::IsInIoThread() const {
    std::lock_guard<std::mutex> lock(io_thread_mu_);
    return io_thread_id_ == std::this_thread::get_id();
}

EventLoop::WatchId EventLoop::AddReadWatch(SocketHandle fd, ReadCallback callback) {
    if (fd == kInvalidSocket || !callback || !initialized_.load()) return 0;
#ifndef _WIN32
    // POSIX 下 fd 是小于 FD_SETSIZE 的小整数，超出则 select/FD_SET 无法处理。
    // Windows 的 SOCKET 是不透明句柄，数值可以任意大；FD_SETSIZE 限制的
    // 是 fd_set 中句柄的“数量”而非句柄值，不能按数值检查。
    if (fd >= FD_SETSIZE) {
        XRTC_LOGE("event_loop: fd exceeds FD_SETSIZE");
        return 0;
    }
#endif
    std::lock_guard<std::mutex> lock(mu_);
#ifdef _WIN32
    // Windows 下 fd_set 最多容纳 FD_SETSIZE 个句柄（含 wakeup 套接字）。
    if (watches_.size() + 1 >= static_cast<size_t>(FD_SETSIZE)) {
        XRTC_LOGE("event_loop: too many watched sockets (FD_SETSIZE=%d)", FD_SETSIZE);
        return 0;
    }
#endif
    const WatchId id = next_watch_id_++;
    watches_.emplace(id, Watch{fd, std::move(callback)});
    Wake();
    return id;
}

void EventLoop::RemoveReadWatch(WatchId id) {
    if (id == 0) return;
    std::lock_guard<std::mutex> lock(mu_);
    watches_.erase(id);
    Wake();
}

EventLoop::TimerId EventLoop::AddTimer(std::chrono::milliseconds delay,
                                        std::chrono::milliseconds interval,
                                        Task callback) {
    if (!callback || !initialized_.load()) return 0;
    if (delay.count() < 0) delay = std::chrono::milliseconds(0);
    if (interval.count() < 0) interval = std::chrono::milliseconds(0);
    std::lock_guard<std::mutex> lock(mu_);
    const TimerId id = next_timer_id_++;
    const auto deadline = Clock::now() + delay;
    timers_.emplace(id, Timer{deadline, interval, std::move(callback)});
    timer_heap_.push(TimerNode{deadline, id});
    Wake();
    return id;
}

bool EventLoop::CancelTimer(TimerId id) {
    std::lock_guard<std::mutex> lock(mu_);
    const bool erased = timers_.erase(id) != 0;
    if (erased) Wake();
    return erased;
}

void EventLoop::DrainWakeup() {
    char buffer[128];
#ifdef _WIN32
    while (recv(wakeup_rx_, buffer, sizeof(buffer), 0) > 0) {}
#else
    while (::read(wakeup_rx_, buffer, sizeof(buffer)) > 0) {}
#endif
}

void EventLoop::DrainTasks() {
    std::vector<Task> tasks;
    {
        std::lock_guard<std::mutex> lock(mu_);
        tasks.swap(pending_tasks_);
    }
    for (auto& task : tasks) {
        try {
            task();
        } catch (...) {
            XRTC_LOGE("event_loop: task threw an exception");
        }
    }
}

std::chrono::milliseconds EventLoop::NextTimeout() {
    std::lock_guard<std::mutex> lock(mu_);
    const auto now = Clock::now();
    while (!timer_heap_.empty()) {
        const auto node = timer_heap_.top();
        const auto it = timers_.find(node.id);
        if (it == timers_.end() || it->second.deadline != node.deadline) {
            timer_heap_.pop();
            continue;
        }
        if (node.deadline <= now) return std::chrono::milliseconds(0);
        return std::chrono::ceil<std::chrono::milliseconds>(node.deadline - now);
    }
    return std::chrono::milliseconds(1000);
}

void EventLoop::RunDueTimers() {
    while (true) {
        Task callback;
        TimerId id = 0;
        std::chrono::milliseconds interval{0};
        {
            std::lock_guard<std::mutex> lock(mu_);
            const auto now = Clock::now();
            while (!timer_heap_.empty()) {
                const auto node = timer_heap_.top();
                const auto it = timers_.find(node.id);
                if (it == timers_.end() || it->second.deadline != node.deadline) {
                    timer_heap_.pop();
                    continue;
                }
                if (node.deadline > now) return;
                id = node.id;
                interval = it->second.interval;
                callback = it->second.callback;
                timer_heap_.pop();
                if (interval.count() == 0) timers_.erase(it);
                break;
            }
            if (!callback) return;
        }
        try {
            callback();
        } catch (...) {
            XRTC_LOGE("event_loop: timer callback threw an exception");
        }
        if (interval.count() > 0) {
            std::lock_guard<std::mutex> lock(mu_);
            const auto it = timers_.find(id);
            if (it != timers_.end()) {
                it->second.deadline = Clock::now() + interval;
                timer_heap_.push(TimerNode{it->second.deadline, id});
            }
        }
    }
}

void EventLoop::RunIo() {
    {
        std::lock_guard<std::mutex> lock(io_thread_mu_);
        io_thread_id_ = std::this_thread::get_id();
    }
    while (running_.load()) {
        fd_set read_set;
        FD_ZERO(&read_set);
        if (wakeup_rx_ == kInvalidSocket) break;
        FD_SET(wakeup_rx_, &read_set);
#ifndef _WIN32
        // nfds 仅 POSIX 需要；Windows select 忽略第一个参数。
        SocketHandle max_fd = wakeup_rx_;
#endif
        std::vector<std::pair<WatchId, SocketHandle>> snapshot;
        {
            std::lock_guard<std::mutex> lock(mu_);
            snapshot.reserve(watches_.size());
            for (const auto& [id, watch] : watches_) {
                FD_SET(watch.fd, &read_set);
#ifndef _WIN32
                if (watch.fd > max_fd) max_fd = watch.fd;
#endif
                snapshot.emplace_back(id, watch.fd);
            }
        }
        const auto timeout = NextTimeout();
        timeval tv{};
        tv.tv_sec = static_cast<long>(timeout.count() / 1000);
        tv.tv_usec = static_cast<long>((timeout.count() % 1000) * 1000);
#ifdef _WIN32
        const int result = select(0, &read_set, nullptr, nullptr, &tv);
#else
        const int result = select(max_fd + 1, &read_set, nullptr, nullptr, &tv);
#endif
        if (result < 0) {
            if (WasInterrupted()) continue;
            XRTC_LOGW("event_loop: select failed");
            break;
        }
        if (FD_ISSET(wakeup_rx_, &read_set)) {
            DrainWakeup();
            DrainTasks();
        }
        for (const auto& [id, fd] : snapshot) {
            if (!FD_ISSET(fd, &read_set)) continue;
            ReadCallback callback;
            {
                std::lock_guard<std::mutex> lock(mu_);
                const auto it = watches_.find(id);
                if (it != watches_.end() && it->second.fd == fd) callback = it->second.callback;
            }
            if (callback) {
                try {
                    callback();
                } catch (...) {
                    XRTC_LOGE("event_loop: read callback threw an exception");
                }
            }
        }
        RunDueTimers();
    }
    {
        std::lock_guard<std::mutex> lock(mu_);
        accepting_tasks_ = false;
    }
    DrainTasks();
    running_.store(false);
    {
        std::lock_guard<std::mutex> lock(io_thread_mu_);
        io_thread_id_ = {};
    }
    XRTC_LOGD("event_loop: io thread exit");
}

void EventLoop::Stop() {
    std::lock_guard<std::mutex> stop_lock(stop_mu_);
    if (IsInIoThread()) {
        XRTC_LOGW("event_loop: Stop() called from IO thread; deferred join is required");
        running_.store(false);
        {
            std::lock_guard<std::mutex> lock(mu_);
            accepting_tasks_ = false;
        }
        Wake();
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mu_);
        accepting_tasks_ = false;
    }
    const bool was_running = running_.exchange(false);
    if (!was_running && !io_thread_.joinable()) return;
    Wake();
    if (io_thread_.joinable()) io_thread_.join();
}

bool IoTimer::Start(EventLoop* loop, std::chrono::milliseconds interval,
                    Callback callback, bool periodic) {
    Cancel();
    if (loop == nullptr || !loop->IsInitialized() || !callback) return false;
    loop_ = loop;
    timer_id_ = loop_->AddTimer(interval, periodic ? interval : std::chrono::milliseconds(0),
                                std::move(callback));
    return timer_id_ != 0;
}

void IoTimer::Cancel() {
    if (loop_ != nullptr && timer_id_ != 0) loop_->CancelTimer(timer_id_);
    timer_id_ = 0;
    loop_ = nullptr;
}

}  // namespace xrtc
