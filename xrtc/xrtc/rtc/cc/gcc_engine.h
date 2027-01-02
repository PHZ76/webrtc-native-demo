// xrtc GoogCC 发送端拥塞控制引擎封装。
//
// 纯 C++20 封装，无内部线程、无平台时钟依赖，所有状态推进均由外部注入单调时间
// 驱动。底层采用 Google WebRTC GoogCC 算法内核（xrtc_goog_cc），外层提供：
//   - 线程安全输入队列（发包记账 / TWCC 反馈 / RTCP RR）；
//   - 期望码率平滑与目标上限迟滞；
//   - 探测包调度回调与目标码率事件节流。

#ifndef XRTC_RTC_CC_GCC_ENGINE_H_
#define XRTC_RTC_CC_GCC_ENGINE_H_

#include <cstddef>
#include <cstdint>
#include <memory>

namespace xrtc {

class GccEngine {
 public:
    struct Config {
        std::uint32_t initial_bitrate_bps = 300'000;
        std::uint32_t min_bitrate_bps = 30'000;
        std::uint32_t max_bitrate_bps = 10'000'000;
    };

    struct Bitrates {
        std::uint32_t available_bitrate = 0;
        std::uint32_t desired_bitrate = 0;
        std::uint32_t effective_desired_bitrate = 0;
        std::uint32_t min_bitrate = 0;
        std::uint32_t max_bitrate = 0;
        std::uint32_t max_padding_bitrate = 0;
        std::uint32_t start_bitrate = 0;
    };

    struct ProbePacketInfo {
        /// 建议整包长度（含 RTP 固定头 + 载荷/填充，4 字节对齐且在 [12, 1400]）。
        std::size_t size = 0;
        /// 探测簇元数据（对应 PacedPacketInfo）。
        int probe_cluster_id = -1;
        int probe_min_bytes = 0;
        int probe_min_packets = 0;
        /// 探测目标发送速率（bps）；非探测时为 -1。
        int pacing_send_bitrate_bps = -1;
    };

    struct RtcpReceiverReportBlock {
        std::uint32_t source_ssrc = 0;
        std::uint8_t fraction_lost = 0;
        std::int32_t packets_lost = 0;
        std::uint32_t extended_highest_sequence_number = 0;
        std::uint32_t jitter = 0;
        std::uint32_t last_sender_report_timestamp = 0;
        std::uint32_t delay_since_last_sender_report = 0;
    };

    class Listener {
     public:
        virtual ~Listener() = default;

        /// 目标可用码率变化（或周期刷新）时触发。
        virtual void OnTargetBitrateChanged(
            GccEngine* engine, const Bitrates& bitrates) = 0;

        /// 算法需要发送探测/填充包时触发；实际发出后须通过 OnRtpPacketSent 回流闭环。
        virtual void OnSendProbePacket(
            GccEngine* engine, const ProbePacketInfo& info) = 0;
    };

    GccEngine(Listener* listener, const Config& config);
    ~GccEngine();

    GccEngine(const GccEngine&) = delete;
    GccEngine& operator=(const GccEngine&) = delete;

    /// 传输建立/断开通知（须在收发处理前调用 TransportConnected）。
    void TransportConnected(std::uint64_t now_ms);
    void TransportDisconnected(std::uint64_t now_ms);

    /// 上报已发送的 RTP 包（媒体/RTX/探测），内部入队，线程安全。
    void OnRtpPacketSent(std::uint16_t transport_wide_seq,
                         std::size_t size,
                         std::uint64_t now_ms);

    /// 投递原始 TWCC feedback RTCP 字节流（含 4 字节 RTCP 公共头），线程安全。
    void OnTwccFeedback(const std::uint8_t* data,
                        std::size_t len,
                        std::uint64_t now_ms);

    /// 投递 RTCP Receiver Report（支持多 report block），线程安全。
    void OnRtcpReceiverReport(std::uint32_t rtcp_sender_ssrc,
                              const RtcpReceiverReportBlock* blocks,
                              std::size_t block_count,
                              float rtt_ms,
                              std::uint64_t now_ms);

    /// 单 block 简化接口（LSR/DLSR 置 0）。
    void OnReceiverReport(std::uint8_t fraction_lost,
                          std::int32_t total_lost,
                          std::uint32_t last_seq,
                          std::uint32_t jitter,
                          float rtt_ms,
                          std::uint64_t now_ms);

    /// 周期推进算法状态（建议 5~25ms 调用一次）；返回建议下次调用间隔（ms）。
    std::uint64_t Process(std::uint64_t now_ms);

    /// 设置编码器期望发送码率（各媒体流之和），用于上限计算与 ALR/探测调度。
    void SetDesiredBitrate(std::uint32_t desired_bitrate_bps,
                           std::uint64_t now_ms);

    /// 运行时调整最大/最小发送码率约束（max 为 0 表示不额外封顶）。
    void SetMaxOutgoingBitrate(std::uint32_t max_bitrate_bps);
    void SetMinOutgoingBitrate(std::uint32_t min_bitrate_bps);

    /// 主动抬升探测起始码率提示（用于链路解除限速后加速向上试探）。
    void PushSenderBitrateHint(std::uint32_t floor_bitrate_bps,
                               std::uint64_t now_ms);

    std::uint32_t GetTargetBitrateBps() const;
    double GetPacketLoss() const;
    Bitrates GetBitrates() const;

 private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace xrtc

#endif  // XRTC_RTC_CC_GCC_ENGINE_H_
