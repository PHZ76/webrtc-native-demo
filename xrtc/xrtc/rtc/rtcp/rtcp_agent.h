#ifndef XRTC_RTC_RTCP_RTCP_AGENT_H_
#define XRTC_RTC_RTCP_RTCP_AGENT_H_

#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "rtc/rtcp/rtcp_handler.h"
#include "rtc/xrtc_api.h"

namespace xrtc {

class RtpReceiver;
class RtpSender;

/// @brief RTCP 编排器，驱动周期报告、NACK 扫描、反馈统计与 RTT 回灌。
/// @details 仅处理明文 RTCP，SRTCP 由 ICE 边界处理。Poll 每约 5 ms 调用一次；
/// Handler 回调、Poll 和统计读取可跨线程，注册表与统计由内部锁保护。
class RtcpAgent {
 public:
    RtcpAgent();
    ~RtcpAgent() = default;

    RtcpAgent(const RtcpAgent&) = delete;
    RtcpAgent& operator=(const RtcpAgent&) = delete;

    /// @brief 返回用于入站明文 RTCP 分流的处理器。
    RtcpHandler* Handler() { return &handler_; }

    /// @brief 设置明文 RTCP 出站通道，通常为 IceAgent::SendData。
    void SetPacketSendCallback(RtcpHandler::PacketSendCallback fn);
    // TWCC feedback 原始字节与远端 RR 统计转发（拥塞控制归 cc 模块，经 PC 中转）。
    void SetOnTwccFeedbackRaw(RtcpHandler::OnTwccFeedbackRawFn fn);
    void SetOnReceiverReport(RtcpHandler::OnReceiverReportFn fn);

    /// @brief 设置远端关键帧请求回调（入站 PLI/FIR 触发，参数为媒体 SSRC）。
    /// @details 回调在 RTCP I/O 线程触发、内部锁外执行；接收方据此让编码器
    /// 尽快产出 IDR。未设置时 PLI/FIR 仍计数（PliCountFor）但不上抛。
    void SetOnKeyFrameRequested(RtcpHandler::OnPictureLossFn fn);

    /// @brief 注册非拥有的发送或接收流。
    void AddSender(std::shared_ptr<RtpSender> sender);
    void RemoveSender(const RtpSender* sender);
    void AddReceiver(std::shared_ptr<RtpReceiver> receiver);
    void RemoveReceiver(const RtpReceiver* receiver);

    /// @brief 周期驱动；内部决定是否发送报告并扫描接收流 NACK。
    void Poll(std::uint64_t now_ms);

    /// @brief 追加远端 RR 统计并查询按 SSRC 计数的 NACK/PLI。
    void AppendRemoteInboundStats(std::vector<RtcStats>* out,
                                  std::uint64_t now_ms) const;
    std::uint32_t NackCountFor(std::uint32_t ssrc) const;
    std::uint32_t PliCountFor(std::uint32_t ssrc) const;

 private:
    void SendReports();
    void RecordSenderReport(std::uint32_t sender_ssrc, std::uint64_t ntp_timestamp);
    std::vector<RtcpDlrrReport> CollectDlrrReports();
    void OnReceiverReport(const RtcpReceiverReportStats& rr);

    RtcpHandler handler_;
    RtcpHandler::OnTwccFeedbackRawFn on_twcc_feedback_raw_;
    RtcpHandler::OnReceiverReportFn on_receiver_report_;
    RtcpHandler::OnPictureLossFn on_key_frame_requested_;

    mutable std::mutex mu_;
    std::vector<std::shared_ptr<RtpSender>> senders_;
    std::vector<std::shared_ptr<RtpReceiver>> receivers_;
    struct LastSenderReport {
        std::uint32_t sender_ssrc = 0;
        std::uint32_t lrr = 0;
        std::uint64_t received_at_ms = 0;
    };
    std::vector<LastSenderReport> last_sender_reports_;
    std::unordered_map<std::uint32_t, RtcStats> remote_inbound_stats_;
    std::unordered_map<std::uint32_t, std::uint32_t> nack_counts_;
    std::unordered_map<std::uint32_t, std::uint32_t> pli_counts_;
    std::uint64_t last_report_ms_ = 0;

    static constexpr std::uint64_t kReportIntervalMs = 1000;
    // 接收侧 REMB 上报值。固定 8 Mbps（局域网/演示充足值）；待 cc 模块的
    // 接收端带宽估计落地后替换为真实估值。
    static constexpr std::uint64_t kRembBitrateBps = 8'000'000;
};

}  // namespace xrtc

#endif  // XRTC_RTC_RTCP_RTCP_AGENT_H_
