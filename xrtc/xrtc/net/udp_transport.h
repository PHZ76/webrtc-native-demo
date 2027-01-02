#ifndef XRTC_NET_UDP_TRANSPORT_H_
#define XRTC_NET_UDP_TRANSPORT_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <atomic>
#include <vector>

#include "net/network.h"
#include "net/event_loop.h"

namespace xrtc {

class EventLoop;

/// @brief 为 UDP socket 设置 SO_SNDBUF / SO_RCVBUF：从 max_bytes 起逐步减半/递减
///        尝试至 min_bytes，以兼容嵌入式设备较小的内核缓冲上限。
/// @param fd           已创建的 socket 句柄。
/// @param optname      SO_SNDBUF 或 SO_RCVBUF。
/// @param max_bytes    起始最大字节数（默认 512KB）。
/// @param min_bytes    最小尝试字节数（默认 64KB）。
/// @param actual_bytes 非空时写出 getsockopt 读回的实际生效字节数。
/// @return 至少有一次 setsockopt 成功返回 true。
bool SetSocketBufferSizeWithFallback(SocketHandle fd,
                                     int optname,
                                     int max_bytes = 512 * 1024,
                                     int min_bytes = 64 * 1024,
                                     int* actual_bytes = nullptr);

/// @brief 绑定到 EventLoop 的 UDP socket 封装。
///
/// 入站回调在 EventLoop 的 I/O 线程执行；SendTo 可从任意线程调用。Close 后
/// 延迟交付回调会失效，确保不会访问已关闭的 socket。
class UdpTransport {
 public:
    using OnPacketFn = std::function<void(const std::uint8_t* data,
                                          std::uint32_t len,
                                          const SocketAddress& from)>;

    /// @brief 可选的数据报过滤器（测试钩子，如弱网模拟）。
    /// @details 过滤器接管一次数据报投递：可直接调用 deliver（直通）、延迟
    /// 调用（经 loop 定时器）或丢弃（模拟丢包）。返回 false 表示投递失败；
    /// 模拟丢包应返回 true（数据已交给模拟网络）。默认空：直通。
    using PacketFilterFn = std::function<bool(EventLoop* loop,
                                              std::uint32_t bytes,
                                              std::function<void()> deliver)>;

    UdpTransport();
    ~UdpTransport();

    UdpTransport(const UdpTransport&) = delete;
    UdpTransport& operator=(const UdpTransport&) = delete;

    /// @brief 在 I/O 线程绑定 UDP socket。
    /// @param local_addr 端口为 0 时由系统分配。
    /// @param reuse_port 多网卡复用端口时启用 SO_REUSEADDR。
    bool Bind(EventLoop* loop,
               const SocketAddress& local_addr,
               bool reuse_port = false);

    /// @brief 设置入站数据报回调；必须在 Bind 后调用。
    void SetOnPacket(OnPacketFn fn) { on_packet_ = std::move(fn); }

    /// @brief 注入上行（SendTo）数据报过滤器；空过滤器恢复直通。
    /// @note 应在 Bind/收发数据前装配；装配后过滤器对象须比本 transport 活得久。
    void SetUplinkPacketFilter(PacketFilterFn fn) {
        std::lock_guard<std::mutex> lock(state_mu_);
        uplink_filter_ = std::move(fn);
    }
    /// @brief 注入下行（收包）数据报过滤器；空过滤器恢复直通。
    void SetDownlinkPacketFilter(PacketFilterFn fn) {
        std::lock_guard<std::mutex> lock(state_mu_);
        downlink_filter_ = std::move(fn);
    }

    /// @brief 发送 UDP 数据报；可从任意线程调用。
    bool SendTo(const std::uint8_t* data,
                std::uint32_t len,
                const SocketAddress& to);

    /// @brief 按渐进回退策略设置发送缓冲区大小（默认 512KB → 64KB）。
    bool SetSendBufferSize(int max_bytes = 512 * 1024,
                           int min_bytes = 64 * 1024,
                           int* actual_bytes = nullptr);

    /// @brief 按渐进回退策略设置接收缓冲区大小（默认 512KB → 64KB）。
    bool SetRecvBufferSize(int max_bytes = 512 * 1024,
                           int min_bytes = 64 * 1024,
                           int* actual_bytes = nullptr);

    SocketAddress LocalAddress() const { return local_addr_; }
    SocketHandle Fd() const { return fd_; }

    /// @brief 关闭 socket 并注销 I/O 监视；可重复调用。
    void Close();

 private:
    void OnReadable();
    void CloseOnLoop();
    bool SendToNow(const std::uint8_t* data, std::uint32_t len,
                   const SocketAddress& to);
    bool SendToNowLocked(const std::uint8_t* data, std::uint32_t len,
                         const SocketAddress& to);
    void DeliverIncoming(std::vector<std::uint8_t> data, SocketAddress from);

    // 收包计数诊断：约每秒一行（仅 I/O 线程、有流量时输出），与对端 SR 的
    // pkts 增量对比可判断丢包发生在 OS 缓冲还是本层以上。
    void MaybeLogRxStats();
    // 发送失败（EAGAIN 放弃/硬错误）限频日志：每 2s 最多一条，带累计计数。
    void MaybeLogTxDrops();

    /// @brief 本地发送失败累计（EAGAIN 重试耗尽放弃的包数）。
    std::uint64_t SendDrops() const { return tx_drops_.load(); }

    EventLoop*      loop_ = nullptr;
    SocketHandle    fd_ = kInvalidSocket;
    EventLoop::WatchId read_watch_id_ = 0;
    SocketAddress   local_addr_;
    OnPacketFn      on_packet_;
    std::vector<std::uint8_t> recv_buf_;
    std::uint64_t   rx_win_pkts_ = 0;
    std::uint64_t   rx_win_bytes_ = 0;
    std::uint64_t   rx_win_start_ms_ = 0;
    // 发送失败计数（EAGAIN 重试次数/放弃包数/硬错误数）与限频日志时间戳。
    std::atomic<std::uint64_t> tx_eagain_retries_{0};
    std::atomic<std::uint64_t> tx_drops_{0};
    std::atomic<std::uint64_t> tx_errors_{0};
    std::uint64_t   tx_drop_last_log_ms_ = 0;
    std::mutex state_mu_;
    PacketFilterFn  uplink_filter_;    // state_mu_ 保护
    PacketFilterFn  downlink_filter_;  // state_mu_ 保护
    // 延迟交付回调在 IO 线程执行；Close 后使其成为无操作，避免触及已关闭 socket。
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
};

}  // namespace xrtc

#endif  // XRTC_NET_UDP_TRANSPORT_H_
