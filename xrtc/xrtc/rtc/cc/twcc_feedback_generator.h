#ifndef XRTC_RTC_CC_TWCC_FEEDBACK_GENERATOR_H_
#define XRTC_RTC_CC_TWCC_FEEDBACK_GENERATOR_H_

#include <cstdint>
#include <functional>
#include <mutex>
#include <utility>
#include <vector>

namespace xrtc {

/// @brief 接收端 TWCC 反馈生成器（draft-holmer-rmcat-transport-wide-cc）。
/// @details 记录入站 RTP 的 transport-wide 序号与到达时刻，周期性地把到达
/// 时间增量编码为 RTCP transport-cc feedback（PT=205、FMT=15）交给发送通道，
/// 供对端 GCC 做 delay-based 带宽估计。
///
/// 编码策略（简化但合法）：
/// - 状态全部相同 → run length chunk；
/// - 存在大增量/负增量 → 2-bit status vector chunk（7 符号/块）；
/// - 其余 → 1-bit status vector chunk（14 符号/块）；
/// - 序号缺口编码为 "packet not received"。
///
/// 线程模型：AddPacket 由 ICE I/O 线程调用，MaybeGenerate 由 TimerQueue 线程
/// 调用，内部由互斥锁保护；发送回调在 MaybeGenerate 线程同步触发。
class TwccFeedbackGenerator {
 public:
    /// @brief 明文 RTCP 出站回调，通常绑定 IceAgent::SendData。
    using PacketSendCallback =
        std::function<bool(const std::uint8_t* data, std::uint32_t len)>;

    TwccFeedbackGenerator() = default;
    ~TwccFeedbackGenerator() = default;

    TwccFeedbackGenerator(const TwccFeedbackGenerator&) = delete;
    TwccFeedbackGenerator& operator=(const TwccFeedbackGenerator&) = delete;

    void SetPacketSendCallback(PacketSendCallback fn);
    /// @brief feedback 的 RTCP sender SSRC（通常取 RtcpHandler::LocalSsrc）。
    void SetSenderSsrc(std::uint32_t ssrc);

    /// @brief 记录一条到达的包（带 transport-wide 序号）。ICE I/O 线程调用。
    /// @param arrival_us 到达时刻（µs 精度单调钟，见 NowUptimeUs）。
    /// @param media_ssrc 包的媒体 SSRC；feedback 的 media source SSRC 字段
    /// 取最近收到包的 SSRC（对齐 libwebrtc 行为）。
    /// Chrome 的 RTCPReceiver 只转发 media SSRC 匹配本端发送流的 feedback，
    /// 填 0 会被静默丢弃，对端 GCC 因收不到反馈触发 RTT backoff 持续降码率。
    void AddPacket(std::uint16_t sequence, std::uint64_t arrival_us,
                   std::uint32_t media_ssrc);

    /// @brief 周期驱动：满足触发条件（距上次反馈 >= 50ms，或缓冲 >= 20 包，
    /// 或窗口已满）时构造并发送一条 feedback。TimerQueue 线程调用。
    void MaybeGenerate(std::uint64_t now_ms);

 private:
    /// @brief 在锁内构造一条 feedback；pending_ 为空时返回 false。
    /// @note 成功构造后会从 pending_ 移除已覆盖的条目。
    bool BuildPacketLocked(std::vector<std::uint8_t>* out);

    // 诊断：每秒汇总回报给对端的到达增量形态（mu_ 内维护）。
    void MaybeLogStatsLocked();
    std::uint64_t stat_feedbacks_ = 0;
    std::uint64_t stat_packets_ = 0;
    std::uint64_t stat_neg_ = 0;
    double stat_max_delta_ms_ = 0.0;
    double stat_sum_delta_ms_ = 0.0;
    std::uint64_t stat_start_ms_ = 0;

    static constexpr std::uint64_t kFeedbackIntervalMs = 50;
    static constexpr std::size_t kFeedbackPacketThreshold = 20;
    /// 单条 feedback 覆盖的最大状态数（也决定大包增量时的最大包体）。
    static constexpr std::uint32_t kMaxWindow = 200;
    /// 相邻到达序号前向跳变超过该值视为源重启，丢弃旧缓冲重新建立基准。
    static constexpr std::uint32_t kMaxSeqJump = 1000;

    std::mutex mu_;
    PacketSendCallback packet_send_callback_;
    std::uint32_t sender_ssrc_ = 0;
    /// feedback 的 media source SSRC：取最近收到包的 SSRC（见 AddPacket）。
    std::uint32_t media_ssrc_ = 0;
    std::uint8_t feedback_count_ = 0;
    std::uint64_t last_feedback_ms_ = 0;
    bool has_feedback_time_ = false;
    /// 未上报的到达记录（seq, arrival_us），按到达先后追加，大体序号递增。
    std::vector<std::pair<std::uint16_t, std::uint64_t>> pending_;
};

}  // namespace xrtc

#endif  // XRTC_RTC_CC_TWCC_FEEDBACK_GENERATOR_H_
