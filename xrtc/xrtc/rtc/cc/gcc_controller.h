#ifndef XRTC_RTC_CC_GCC_CONTROLLER_H_
#define XRTC_RTC_CC_GCC_CONTROLLER_H_

#include <cstdint>
#include <functional>
#include <mutex>

#include "rtc/cc/gcc_engine.h"
#include "rtc/rtcp/rtcp_handler.h"

namespace xrtc {

/// @brief PC 驱动 RTC 节拍（RtcpAgent::Poll / GccController::Process）的间隔
/// （ms）。GCC 探测字节数按此拍长折算，调整节拍必须同步修改此常量。
inline constexpr std::uint32_t kRtcTickMs = 5;

/// @brief 计算一个 RTC 节拍（kRtcTickMs）内应发探测字节数（供控制器与自测共用）。
std::uint32_t ComputeProbeBurstBytes(
    const GccEngine::ProbePacketInfo& info, std::uint32_t min_bytes);

/// @brief GoogCC 发送端拥塞控制的 xrtc 控制器。
/// @details 驱动底层 GccEngine：
/// - 输入：每包 (twcc_seq, bytes)、原始 TWCC feedback 字节、RTCP RR + RTT；
/// - 驱动：Process() 由 PC 的 TimerQueue 周期调用（kRtcTickMs = 5ms）；
/// - 输出：目标码率经回调上抛（最终到 OnTargetBitrateChangeCallback），
///   探测/padding 经 ProbeSendCallback 委托给一路媒体 RtpSender（复用其
///   SSRC/PT/序号空间直发，发送记录经 on_twcc_packet_sent 回流闭环）。
/// 线程模型：GccEngine 的输入接口内部入队（线程安全），
/// 其余控制调用与 Process 由 mu_ 串行化；Listener 回调只在 Process 线程触发。
class GccController : public GccEngine::Listener {
 public:
    using OnTargetBitrateFn = std::function<void(std::uint32_t bitrate_bps)>;

    /// @param config GCC 探测范围（initial/min/max，bps）；传默认值即
    /// 30k/300k/10M（对应 kMin/Initial/MaxBitrateBps 常量）。
    explicit GccController(GccEngine::Config config = GccEngine::Config{});
    ~GccController() override;

    GccController(const GccController&) = delete;
    GccController& operator=(const GccController&) = delete;

    void SetOnTargetBitrate(OnTargetBitrateFn fn) {
        on_target_bitrate_ = std::move(fn);
    }

    /// @brief 探测/padding 发包委托：参数为目标整包长度（含 RTP 头）。
    /// 由上层路由到一路媒体 RtpSender::SendProbePadding，使探测包复用
    /// 该流的 SSRC/PT/序号空间（避免 SRTP replay 冲突）。返回发送是否成功。
    using ProbeSendCallback = std::function<bool(std::uint32_t total_bytes)>;
    void SetProbeSendCallback(ProbeSendCallback fn) {
        probe_send_callback_ = std::move(fn);
    }

    /// @brief 传输连通/断开（DTLS kConnected / 关闭）。非线程安全状态经 mu_ 串行化。
    void OnTransportConnected();
    void OnTransportDisconnected();

    /// @brief 记录一条已发送的 RTP（媒体/RTX/探测），内部入队，线程安全。
    void OnPacketSent(std::uint16_t twcc_seq, std::uint32_t bytes);
    /// @brief 消费对端发来的原始 TWCC feedback RTCP 包（含 4 字节头），线程安全。
    void OnTwccFeedbackRaw(const std::uint8_t* data, std::uint32_t len);
    /// @brief 消费远端 Receiver Report 统计（丢包/抖动/RTT），线程安全。
    void OnReceiverReport(const RtcpReceiverReportStats& stats);

    /// @brief 周期驱动；应在 PC 的 TimerQueue 线程以 5-25ms 间隔调用。
    void Process();

    /// @brief 告知编码器目标码率（各媒体流之和），供 ALR 判定与探测调度。
    void SetDesiredBitrate(std::uint32_t bitrate_bps);

    /// @brief 运行时调整 GCC 总探测范围；传 0 的维保持不变。
    void SetBitrateLimits(std::uint32_t min_bps, std::uint32_t max_bps);

    /// @brief 主动抬升探测起始码率提示（解除限速后加速爬坡）。
    void PushSenderBitrateHint(std::uint32_t floor_bitrate_bps);

    std::uint32_t TargetBitrateBps() const;
    double PacketLoss() const;
    GccEngine::Bitrates Bitrates() const;

 private:
    // GccEngine::Listener；均在 Process() 调用线程触发。
    void OnTargetBitrateChanged(
        GccEngine* engine, const GccEngine::Bitrates& bitrates) override;
    void OnSendProbePacket(
        GccEngine* engine, const GccEngine::ProbePacketInfo& info) override;

    std::recursive_mutex mu_;
    GccEngine engine_;
    OnTargetBitrateFn on_target_bitrate_;
    ProbeSendCallback probe_send_callback_;

    // Process 实际调度间隔统计（mu_ 保护）：验证 5ms 节拍在目标平台
    // （定时器精度/调度延迟）上的真实漂移，每 60s 汇总一条日志后清零窗口。
    std::uint64_t proc_last_ms_ = 0;
    std::uint64_t proc_win_start_ms_ = 0;
    std::uint64_t proc_count_ = 0;
    std::uint64_t proc_sum_ms_ = 0;
    std::uint64_t proc_min_ms_ = ~0ULL;
    std::uint64_t proc_max_ms_ = 0;
};

}  // namespace xrtc

#endif  // XRTC_RTC_CC_GCC_CONTROLLER_H_
