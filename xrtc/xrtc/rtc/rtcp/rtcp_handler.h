#ifndef XRTC_RTC_RTCP_RTCP_HANDLER_H_
#define XRTC_RTC_RTCP_RTCP_HANDLER_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

#include "rtc/rtcp/rtcp_packet.h"

namespace xrtc {

class IceAgent;

/// @brief 从远端 Receiver Report 提取的接收质量统计。
struct RtcpReceiverReportStats {
    std::uint32_t source_ssrc = 0;
    std::uint8_t fraction_lost = 0;
    std::uint32_t packets_lost = 0;
    std::uint32_t highest_sequence = 0;
    std::uint32_t jitter = 0;
    std::uint32_t rtt_ms = 0;
};

/// @brief 构造出站 Sender Report 所需的发送流统计快照。
struct RtcpSenderReportInfo {
    std::uint32_t ssrc = 0;
    std::uint32_t rtp_timestamp = 0;
    std::uint32_t packet_count = 0;
    std::uint32_t octet_count = 0;
};

/// @brief 构造出站 Receiver Report report block 所需的接收统计（RFC 3550 §6.4.1）。
struct RtcpReceiverReportInfo {
    std::uint32_t media_ssrc = 0;              ///< report block 的 source SSRC
    std::uint8_t fraction_lost = 0;            ///< 最近区间的丢包率（1/256 定点）
    std::int32_t cumulative_packets_lost = 0;  ///< 累计丢包，可为负（取低 24 位）
    std::uint32_t extended_highest_sequence = 0;
    std::uint32_t jitter = 0;                  ///< RTP 时间戳单位
    std::uint32_t last_sr = 0;                 ///< 最近 SR 的 NTP 中间 32 位；无 SR 为 0
    std::uint32_t delay_since_last_sr = 0;     ///< 1/65536 秒；无 SR 为 0
};

/// @brief 明文 RTCP 复合包解析器和报告构造器。
/// @details SRTCP 由 ICE 边界加解密。入站 NACK、PLI、RR、SR 与 TWCC
/// 通过回调上交；出站数据通过 PacketSendCallback 交给 IceAgent。
class RtcpHandler {
 public:
    using OnPictureLossFn = std::function<void(std::uint32_t media_ssrc)>;
    using OnNackFn = std::function<void(std::uint32_t media_ssrc,
                                        std::uint32_t sequence_count)>;
    using OnReceiverReportFn =
        std::function<void(const RtcpReceiverReportStats& stats)>;
    /// @brief 入站 TWCC feedback 原始字节回调（含 4 字节 RTCP 公共头的完整
    /// 单包视图）；拥塞控制模块自行解析，本类不再展开 chunk/delta。
    using OnTwccFeedbackRawFn =
        std::function<void(const std::uint8_t* data, std::uint32_t len)>;
    /// @brief 入站 NACK 处理回调；media_ssrc 为查找键（定位发送流），
    /// 返回成功入队的重发数。查找逻辑保留在回调内部，本类不感知重传器。
    using NackHandlerFn = std::function<std::uint32_t(
        std::uint32_t media_ssrc, const std::vector<std::uint16_t>& seqs)>;
    /// @brief 明文 RTCP 出站回调；通常绑定 IceAgent::SendData。
    using PacketSendCallback = std::function<bool(const std::uint8_t*, std::uint32_t)>;

    /// @brief 入站 Sender Report 回调，提供 NTP/RTP 映射以支持媒体同步。
    using OnSenderReportFn = std::function<void(std::uint32_t sender_ssrc,
                                                  std::uint64_t ntp_timestamp,
                                                  std::uint32_t rtp_timestamp,
                                                  std::uint32_t packet_count,
                                                  std::uint32_t octet_count)>;

    RtcpHandler();
    ~RtcpHandler() = default;

    RtcpHandler(const RtcpHandler&) = delete;
    RtcpHandler& operator=(const RtcpHandler&) = delete;

    void SetPacketSendCallback(PacketSendCallback fn) { packet_send_callback_ = std::move(fn); }
    void SetNackHandler(NackHandlerFn fn) { nack_handler_ = std::move(fn); }
    void SetOnPictureLoss(OnPictureLossFn fn) { on_pli_ = std::move(fn); }
    void SetOnNack(OnNackFn fn) { on_nack_ = std::move(fn); }
    void SetOnReceiverReport(OnReceiverReportFn fn) { on_rr_ = std::move(fn); }
    void SetOnTwccFeedbackRaw(OnTwccFeedbackRawFn fn) {
        on_twcc_raw_ = std::move(fn);
    }
    void SetOnSenderReport(OnSenderReportFn fn) { on_sr_ = std::move(fn); }

    /// @brief 处理 ICE 边界解密后的明文 RTCP 复合包。
    void HandleDecrypted(const std::uint8_t* data, std::uint32_t len);

    /// @brief 返回会话固定的本端 RTCP SSRC，用作 NACK/RR 的 sender SSRC。
    std::uint32_t LocalSsrc() const { return local_ssrc_; }

    /// @brief 发送接收侧 RFC 4585 NACK。
    void SendNack(std::uint32_t media_ssrc, const std::uint16_t* seqs,
                  std::uint32_t count);
    /// @brief 发送 REMB（PT=206、FMT=15）：向发送方声明可用接收带宽，
    /// 驱动其对端 GCC 爬升码率。media_ssrcs 为估计覆盖的接收流 SSRC。
    void SendRemb(std::uint64_t bitrate_bps,
                  const std::vector<std::uint32_t>& media_ssrcs);
    /// @brief 发送 PLI（PT=206、FMT=1，RFC 4585）：请求对端立即产出 IDR。
    /// @details ICE restart 新 SRTP 就绪后调用，把画面恢复时间压缩到一个 RTT。
    void SendPli(std::uint32_t media_ssrc);
    /// @brief 发送携带真实接收统计的 Receiver Report；复合包前置 SDES CNAME
    /// 以满足 RFC 3550 复合包规则。media_ssrc 为 0（尚无包）时不发送。
    void SendReceiverReport(const RtcpReceiverReportInfo& info);
    /// @brief 发送 SR、SDES CNAME 和 XR DLRR 组成的复合报告。
    void SendSenderReport(const RtcpSenderReportInfo& info,
                          const std::vector<RtcpDlrrReport>& dlrr_reports);

 private:
    // 明文 RTCP 经 packet_send_callback_ 发出（SRTCP 加密在 ICE 边界完成）。
    bool Transmit(std::uint8_t* buf, std::uint32_t len);

    // 在 buf[off] 处追加 SDES CNAME 项，返回新的偏移。
    std::uint32_t AppendSdesCname(std::uint8_t* buf, std::uint32_t off,
                                  std::uint32_t ssrc);

    void ParseCompound(const std::uint8_t* data, std::uint32_t len);
    void ProcessOnePacket(const RtcpPacket& pkt);
    void ProcessSenderReport(const RtcpPacket& pkt);
    void ProcessReceiverReport(const RtcpPacket& pkt);
    void ProcessTwccFeedback(const RtcpPacket& pkt);
    /// @brief PT=206 载荷特定反馈：目前仅处理 FMT=1（PLI，请求关键帧）。
    void ProcessPayloadSpecificFeedback(const RtcpPacket& pkt);
    void ProcessExtendedReport(const RtcpPacket& pkt);

    PacketSendCallback packet_send_callback_;
    std::uint32_t local_ssrc_ = 0;
    NackHandlerFn nack_handler_;
    OnPictureLossFn on_pli_;
    OnNackFn on_nack_;
    OnReceiverReportFn on_rr_;
    OnTwccFeedbackRawFn on_twcc_raw_;
    OnSenderReportFn on_sr_;
};

}  // namespace xrtc

#endif  // XRTC_RTC_RTCP_RTCP_HANDLER_H_
