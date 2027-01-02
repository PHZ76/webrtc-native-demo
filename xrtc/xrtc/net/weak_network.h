#ifndef XRTC_NET_WEAK_NETWORK_H_
#define XRTC_NET_WEAK_NETWORK_H_

#include <cstdint>
#include <functional>


namespace xrtc {

class EventLoop;

/// @brief 单方向链路劣化参数。
struct WeakNetworkLinkConfig {
    bool enabled = false;
    double loss_rate = 0.0;           // [0, 1] 的独立随机丢包率
    uint32_t base_delay_ms = 0;
    uint32_t jitter_ms = 0;           // 均匀分布 [-jitter, +jitter]
    double duplicate_rate = 0.0;      // [0, 1]，额外复制一份报文
    uint64_t bandwidth_bps = 0;       // 0 表示不限速；该方向独享的整形器
    uint32_t max_queue_packets = 256;
    uint32_t max_queue_bytes = 1u << 20;
};

/// @brief 进程级 UDP 弱网配置。
/// @details 上下行拥有独立配置、统计、随机流和整形队列。该设置作用于全部
/// xrtc UDP socket，因此 STUN、DTLS、SRTP/SRTCP 和 SCTP/DTLS 都会受影响；
/// 更新只影响后续报文。
struct WeakNetworkConfig {
    WeakNetworkLinkConfig uplink;     // 本端发出方向（上行）
    WeakNetworkLinkConfig downlink;   // 本端接收方向（下行）
    uint64_t random_seed = 0;         // 0 表示随机种子；非 0 可复现实验（两个方向使用不同派生种子）
};

struct WeakNetworkLinkStats {
    uint64_t packets = 0;
    uint64_t bytes = 0;
    uint64_t dropped = 0;                  // 随机丢包
    uint64_t delayed = 0;
    uint64_t duplicated = 0;
    uint64_t queue_overflow_dropped = 0;
    uint64_t queued_packets = 0;           // 快照：当前延迟队列中的报文数
    uint64_t queued_bytes = 0;             // 快照：当前延迟队列中的字节数
};

struct WeakNetworkStats {
    WeakNetworkLinkStats uplink;
    WeakNetworkLinkStats downlink;
};

/// @brief 数据报相对本端的传输方向。
enum class WeakNetworkDirection : std::uint8_t { kDownlink, kUplink };

/// @brief 全局、线程安全的 UDP 数据报劣化器。
/// @details 它不解析 ICE/RTP，模拟网卡外侧链路；上下行可独立模拟丢包、延迟、
/// 抖动、复制、限速和有界队列。
class WeakNetwork final {
 public:
    using DeliverFn = std::function<void()>;

    /// @brief 返回全局实例。
    static WeakNetwork& Instance();
    /// @brief 原子更新后续数据报使用的配置。
    void Configure(const WeakNetworkConfig& config);
    /// @brief 返回上下行统计快照。
    WeakNetworkStats Stats() const;
    /// @brief 清零统计，不影响当前配置或已排队数据报。
    void ResetStats();

    /// @brief 依据配置处理一次数据报并在适当时机调用 deliver。
    /// @return 仅在无法将延迟交付任务投递到 EventLoop 时返回 false；模拟丢包
    /// 仍返回 true，因为数据已经交给模拟网络。
    bool Process(EventLoop* loop, WeakNetworkDirection direction,
                 std::uint32_t bytes, DeliverFn deliver);

 private:
    WeakNetwork() = default;
};

}  // namespace xrtc

#endif  // XRTC_NET_WEAK_NETWORK_H_
