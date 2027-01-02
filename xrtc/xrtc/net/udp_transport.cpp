// EventLoop 驱动的 UDP 传输实现。
//
// 收包在 I/O 线程读取后立即复制交给下行过滤器或上层；发包可从任意线程发起，
// 必要时切换到 I/O 线程。alive_ 令牌使已排队的延迟交付在 Close 后自动失效。
// 上下行过滤器为可选测试钩子（如弱网模拟），默认空即直通。

#include "net/udp_transport.h"

#include <cerrno>
#include <cstring>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using socklen_t = int;
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "net/logger.h"
#include "net/event_loop.h"
#include "net/time_utils.h"

namespace xrtc {

namespace {

constexpr std::uint32_t kRecvBufSize = 65536;

// SocketAddress → sockaddr_storage；返回应传给 bind/sendto 的地址长度。
socklen_t FillSockaddr(const SocketAddress& sa, sockaddr_storage* out) {
    std::memset(out, 0, sizeof(*out));
    if (sa.family == IpFamily::kIPv6) {
        auto* sin6 = reinterpret_cast<sockaddr_in6*>(out);
        sin6->sin6_family = AF_INET6;
        sin6->sin6_port = htons(sa.port);
        std::memcpy(&sin6->sin6_addr, sa.addr.data(), 16);
        return sizeof(sockaddr_in6);
    }
    auto* sin = reinterpret_cast<sockaddr_in*>(out);
    sin->sin_family = AF_INET;
    sin->sin_port = htons(sa.port);
    std::memcpy(&sin->sin_addr, sa.addr.data(), 4);
    return sizeof(sockaddr_in);
}

void ParseSockaddr(const sockaddr* sa, SocketAddress* out) {
    if (sa->sa_family == AF_INET6) {
        const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(sa);
        out->family = IpFamily::kIPv6;
        out->port = ntohs(sin6->sin6_port);
        std::memcpy(out->addr.data(), &sin6->sin6_addr, 16);
        return;
    }
    const auto* sin = reinterpret_cast<const sockaddr_in*>(sa);
    out->family = IpFamily::kIPv4;
    out->port = ntohs(sin->sin_port);
    out->addr.fill(0);
    std::memcpy(out->addr.data(), &sin->sin_addr, 4);
}

}  // namespace

bool SetSocketBufferSizeWithFallback(SocketHandle fd,
                                     int optname,
                                     int max_bytes,
                                     int min_bytes,
                                     int* actual_bytes) {
    if (actual_bytes != nullptr) {
        *actual_bytes = 0;
    }
    if (fd == kInvalidSocket || max_bytes <= 0) {
        return false;
    }
    if (min_bytes <= 0 || min_bytes > max_bytes) {
        min_bytes = max_bytes;
    }
    constexpr int kStepBytes = 64 * 1024;
    bool ok = false;
    for (int size = max_bytes;;) {
        if (setsockopt(fd, SOL_SOCKET, optname,
                       reinterpret_cast<const char*>(&size),
                       sizeof(size)) == 0) {
            ok = true;
            break;
        }
        if (size <= min_bytes) {
            break;
        }
        const int next = (size > kStepBytes) ? (size - kStepBytes) : (size / 2);
        size = (next < min_bytes) ? min_bytes : next;
    }
    if (actual_bytes != nullptr) {
        int actual = 0;
        socklen_t opt_len = sizeof(actual);
        if (getsockopt(fd, SOL_SOCKET, optname,
                       reinterpret_cast<char*>(&actual), &opt_len) == 0) {
            *actual_bytes = actual;
        }
    }
    return ok;
}

UdpTransport::UdpTransport() {
    recv_buf_.resize(kRecvBufSize);
}

UdpTransport::~UdpTransport() {
    Close();
}

bool UdpTransport::Bind(EventLoop* loop,
                        const SocketAddress& local_addr,
                        bool reuse_port) {
    if (loop == nullptr || !loop->IsInitialized()) {
        return false;
    }
    loop_ = loop;

    fd_ = socket(local_addr.family == IpFamily::kIPv6 ? AF_INET6 : AF_INET,
                 SOCK_DGRAM, 0);
    if (fd_ == kInvalidSocket) {
        XRTC_LOGE("udp: socket() failed");
        return false;
    }
    if (local_addr.family == IpFamily::kIPv6) {
        // ICE 按 (socket, remote addr) 管理候选对，v4-mapped 地址会造成
        // 匹配混乱；显式关闭 dual-stack（Windows/Linux 默认均允许 v4-mapped）。
        int only = 1;
        if (setsockopt(fd_, IPPROTO_IPV6, IPV6_V6ONLY,
                       reinterpret_cast<const char*>(&only), sizeof(only)) != 0) {
            XRTC_LOGW("udp: IPV6_V6ONLY failed");
        }
    }
    #ifdef _WIN32
    u_long enabled = 1;
    if (ioctlsocket(fd_, FIONBIO, &enabled) != 0) {
    #else
    const int flags = fcntl(fd_, F_GETFL, 0);
    if (flags < 0 || fcntl(fd_, F_SETFL, flags | O_NONBLOCK) != 0) {
    #endif
        XRTC_LOGE("udp: nonblocking failed");
        Close();
        return false;
    }
    if (reuse_port) {
        int yes = 1;
        if (setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR,
                       reinterpret_cast<const char*>(&yes), sizeof(yes)) != 0) {
            XRTC_LOGW("udp: SO_REUSEADDR failed");
        }
    }
    // 收发缓冲均从 512KB 起逐步向小尝试（至 64KB），兼容嵌入式设备较小的
    // 内核缓冲上限；既缓解整帧突发时的本机发送 EAGAIN 丢包，也避免大值失败。
    int sndbuf_actual = 0;
    int rcvbuf_actual = 0;
    if (!SetSocketBufferSizeWithFallback(fd_, SO_SNDBUF, 512 * 1024, 64 * 1024,
                                         &sndbuf_actual)) {
        XRTC_LOGW("udp: SO_SNDBUF fallback setup failed (actual=%d)", sndbuf_actual);
    }
    if (!SetSocketBufferSizeWithFallback(fd_, SO_RCVBUF, 512 * 1024, 64 * 1024,
                                         &rcvbuf_actual)) {
        XRTC_LOGW("udp: SO_RCVBUF fallback setup failed (actual=%d)", rcvbuf_actual);
    }

    sockaddr_storage bind_ss{};
    const socklen_t bind_len = FillSockaddr(local_addr, &bind_ss);
    if (bind(fd_, reinterpret_cast<sockaddr*>(&bind_ss), bind_len) != 0) {
        XRTC_LOGE("udp: bind() failed for %s:%u",
                  IpAddressToString(local_addr).c_str(),
                  static_cast<unsigned>(local_addr.port));
        Close();
        return false;
    }

    sockaddr_storage actual{};
    socklen_t actual_len = sizeof(actual);
    if (getsockname(fd_, reinterpret_cast<sockaddr*>(&actual),
                    &actual_len) != 0) {
        XRTC_LOGE("udp: getsockname() failed");
        Close();
        return false;
    }
    ParseSockaddr(reinterpret_cast<const sockaddr*>(&actual), &local_addr_);
    XRTC_LOGI("udp: port=%u SO_SNDBUF actual=%d SO_RCVBUF actual=%d",
              static_cast<unsigned>(local_addr_.port), sndbuf_actual, rcvbuf_actual);

    read_watch_id_ = loop_->AddReadWatch(fd_, [this]() { OnReadable(); });
    if (read_watch_id_ == 0) {
        XRTC_LOGE("udp: register read watcher failed");
        Close();
        return false;
    }
    return true;
}

bool UdpTransport::SetSendBufferSize(int max_bytes,
                                     int min_bytes,
                                     int* actual_bytes) {
    std::lock_guard<std::mutex> lock(state_mu_);
    return SetSocketBufferSizeWithFallback(fd_, SO_SNDBUF, max_bytes,
                                           min_bytes, actual_bytes);
}

bool UdpTransport::SetRecvBufferSize(int max_bytes,
                                     int min_bytes,
                                     int* actual_bytes) {
    std::lock_guard<std::mutex> lock(state_mu_);
    return SetSocketBufferSizeWithFallback(fd_, SO_RCVBUF, max_bytes,
                                           min_bytes, actual_bytes);
}

bool UdpTransport::SendTo(const std::uint8_t* data,
                          std::uint32_t len,
                          const SocketAddress& to) {
    if (data == nullptr || len == 0) {
        return false;
    }
    EventLoop* loop = nullptr;
    PacketFilterFn filter;
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        if (fd_ == kInvalidSocket) return false;
        // 无上行过滤器（生产默认路径）：零拷贝、零堆分配，直接持锁 sendto。
        if (!uplink_filter_) {
            return SendToNowLocked(data, len, to);
        }
        loop = loop_;
        filter = uplink_filter_;
    }
    std::vector<std::uint8_t> copy(data, data + len);
    const auto alive = alive_;
    auto deliver = [this, alive, copy = std::move(copy), to]() {
        if (!alive->load()) return;
        (void) SendToNow(copy.data(), static_cast<std::uint32_t>(copy.size()), to);
    };
    return filter(loop, len, std::move(deliver));
}

bool UdpTransport::SendToNow(const std::uint8_t* data,
                             std::uint32_t len,
                             const SocketAddress& to) {
    // 与 CloseOnLoop 串行，避免其他线程在 sendto 中使用已关闭的 fd。
    std::lock_guard<std::mutex> lock(state_mu_);
    return SendToNowLocked(data, len, to);
}

bool UdpTransport::SendToNowLocked(const std::uint8_t* data,
                                   std::uint32_t len,
                                   const SocketAddress& to) {
    if (fd_ == kInvalidSocket) return false;
    sockaddr_storage to_ss{};
    const socklen_t to_len = FillSockaddr(to, &to_ss);
    // 非阻塞 socket 在整帧突发下内核发送队列满会返回 EAGAIN：即时重试
    // kMaxSendAttempts 次，仍失败则放弃本包（实时媒体晚发不如丢，重试
    // 只会拉长突发），但必须计数+限频日志使本地丢包可观测。
    constexpr int kMaxSendAttempts = 3;
    bool would_block = false;
    for (int attempt = 1;; ++attempt) {
        const auto n = sendto(fd_, reinterpret_cast<const char*>(data),
                              static_cast<int>(len), 0,
                              reinterpret_cast<const sockaddr*>(&to_ss),
                              to_len);
        if (n == static_cast<int>(len)) return true;
#ifdef _WIN32
        would_block = WSAGetLastError() == WSAEWOULDBLOCK;
#else
        would_block = errno == EAGAIN || errno == EWOULDBLOCK;
#endif
        if (!would_block || attempt >= kMaxSendAttempts) break;
        tx_eagain_retries_.fetch_add(1);
    }
    if (would_block) {
        tx_drops_.fetch_add(1);
    } else {
        tx_errors_.fetch_add(1);
    }
    MaybeLogTxDrops();
    return false;
}

void UdpTransport::MaybeLogTxDrops() {
    const std::uint64_t now = NowUptimeMs();
    if (tx_drop_last_log_ms_ != 0 && now - tx_drop_last_log_ms_ < 2000) {
        return;
    }
    tx_drop_last_log_ms_ = now;
    XRTC_LOGW("udp tx drops: port=%u eagain_retries=%llu drops=%llu errors=%llu",
              static_cast<unsigned>(local_addr_.port),
              static_cast<unsigned long long>(tx_eagain_retries_.load()),
              static_cast<unsigned long long>(tx_drops_.load()),
              static_cast<unsigned long long>(tx_errors_.load()));
}

void UdpTransport::Close() {
    EventLoop* loop = nullptr;
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        loop = loop_;
    }
    if (loop != nullptr && loop->IsRunning() && !loop->IsInIoThread()) {
        // select 的 fd snapshot 和 close 必须在同一 IO 线程串行，不能让
        // 调用线程在 RemoveReadWatch 后直接 closesocket/close。
        if (loop->RunInLoopAndWait([this]() { CloseOnLoop(); })) return;
    }
    CloseOnLoop();
}

void UdpTransport::CloseOnLoop() {
    std::lock_guard<std::mutex> lock(state_mu_);
    alive_->store(false);
    if (loop_ != nullptr && read_watch_id_ != 0) {
        loop_->RemoveReadWatch(read_watch_id_);
        read_watch_id_ = 0;
    }
    if (fd_ != kInvalidSocket) {
        #ifdef _WIN32
        closesocket(fd_);
        #else
        close(fd_);
        #endif
        fd_ = kInvalidSocket;
    }
    loop_ = nullptr;
}

void UdpTransport::MaybeLogRxStats() {
    const std::uint64_t now = NowUptimeMs();
    if (rx_win_start_ms_ == 0) {
        rx_win_start_ms_ = now;
        return;
    }
    const std::uint64_t elapsed = now - rx_win_start_ms_;
    if (elapsed < 30000) {  // 30s 一行，避免刷屏；完全静默时无输出
        return;
    }
    // 仅在本次派发真正收到了包时才会走到这里；完全静默则无输出。
    XRTC_LOGI("udp rx stats: port=%u +%llu pkts (%.1f/s) +%llu bytes",
              static_cast<unsigned>(local_addr_.port),
              static_cast<unsigned long long>(rx_win_pkts_),
              rx_win_pkts_ * 1000.0 / static_cast<double>(elapsed),
              static_cast<unsigned long long>(rx_win_bytes_));
    rx_win_pkts_ = 0;
    rx_win_bytes_ = 0;
    rx_win_start_ms_ = now;
}

void UdpTransport::OnReadable() {
    constexpr std::uint32_t kMaxDatagramsPerDispatch = 64;
    for (std::uint32_t count = 0; count < kMaxDatagramsPerDispatch; ++count) {
        sockaddr_storage from{};
        socklen_t from_len = sizeof(from);
        int n = 0;
        PacketFilterFn filter;
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            if (fd_ == kInvalidSocket) return;
            n = recvfrom(fd_, reinterpret_cast<char*>(recv_buf_.data()),
                         static_cast<int>(recv_buf_.size()), 0,
                         reinterpret_cast<sockaddr*>(&from), &from_len);
            filter = downlink_filter_;
        }
        if (n <= 0) {
            break;
        }
        ++rx_win_pkts_;
        rx_win_bytes_ += static_cast<std::uint64_t>(n);
        SocketAddress sa;
        ParseSockaddr(reinterpret_cast<const sockaddr*>(&from), &sa);
        std::vector<std::uint8_t> copy(recv_buf_.begin(), recv_buf_.begin() + n);
        const auto alive = alive_;
        auto deliver = [this, alive, copy = std::move(copy), sa]() mutable {
            if (!alive->load()) return;
            DeliverIncoming(std::move(copy), sa);
        };
        if (filter) {
            (void) filter(loop_, static_cast<std::uint32_t>(n), std::move(deliver));
        } else {
            deliver();
        }
    }
    MaybeLogRxStats();
}

void UdpTransport::DeliverIncoming(std::vector<std::uint8_t> data, SocketAddress from) {
    if (on_packet_ && !data.empty()) {
        on_packet_(data.data(), static_cast<std::uint32_t>(data.size()), from);
    }
}

}  // namespace xrtc
