// GoogCC 发送端拥塞控制的 xrtc 控制器实现。
//
// 时间基准统一为 NowUptimeMs() 单调时钟；GccEngine 各入口在内部将时间注入
// 时钟源，算法内核只读取该时间源。媒体包保持直发，内部 PacedSender 仅做发送
// 记账与探测调度。

#include "rtc/cc/gcc_controller.h"

#include <algorithm>

#include "net/logger.h"
#include "net/time_utils.h"

namespace xrtc {

GccController::GccController(GccEngine::Config config)
    : engine_(this, config) {}

GccController::~GccController() = default;

void GccController::OnTransportConnected() {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    engine_.TransportConnected(NowUptimeMs());
}

void GccController::OnTransportDisconnected() {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    engine_.TransportDisconnected(NowUptimeMs());
}

void GccController::OnPacketSent(std::uint16_t twcc_seq, std::uint32_t bytes) {
    // GccEngine 输入接口内部入队（自带锁），此处无需 mu_。
    engine_.OnRtpPacketSent(twcc_seq, bytes, NowUptimeMs());
}

void GccController::OnTwccFeedbackRaw(const std::uint8_t* data,
                                      std::uint32_t len) {
    if (data == nullptr || len == 0) {
        return;
    }
    engine_.OnTwccFeedback(data, len, NowUptimeMs());
}

void GccController::OnReceiverReport(const RtcpReceiverReportStats& stats) {
    GccEngine::RtcpReceiverReportBlock block;
    block.source_ssrc = stats.source_ssrc;
    block.fraction_lost = stats.fraction_lost;
    block.packets_lost = static_cast<std::int32_t>(stats.packets_lost);
    block.extended_highest_sequence_number = stats.highest_sequence;
    block.jitter = stats.jitter;
    block.last_sender_report_timestamp = 0;
    block.delay_since_last_sender_report = 0;
    engine_.OnRtcpReceiverReport(0, &block, 1,
                                 static_cast<float>(stats.rtt_ms),
                                 NowUptimeMs());
}

void GccController::Process() {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    const std::uint64_t now = NowUptimeMs();
    // 实际调度间隔统计：设计 5ms 一拍，嵌入式平台的定时器精度/调度延迟
    // 会让实际间隔漂移，这里用数据呈现真实分布。
    if (proc_last_ms_ != 0) {
        const std::uint64_t interval =
            now >= proc_last_ms_ ? now - proc_last_ms_ : 0;
        ++proc_count_;
        proc_sum_ms_ += interval;
        if (interval < proc_min_ms_) proc_min_ms_ = interval;
        if (interval > proc_max_ms_) proc_max_ms_ = interval;
    }
    proc_last_ms_ = now;
    if (proc_win_start_ms_ == 0) proc_win_start_ms_ = now;
    if (now - proc_win_start_ms_ >= 60000 && proc_count_ > 0) {
        XRTC_LOGI("gcc: process interval avg=%.1fms min=%llums max=%llums "
                  "(%llu ticks / 60s)",
                  static_cast<double>(proc_sum_ms_) /
                      static_cast<double>(proc_count_),
                  static_cast<unsigned long long>(proc_min_ms_),
                  static_cast<unsigned long long>(proc_max_ms_),
                  static_cast<unsigned long long>(proc_count_));
        proc_count_ = 0;
        proc_sum_ms_ = 0;
        proc_min_ms_ = ~0ULL;
        proc_max_ms_ = 0;
        proc_win_start_ms_ = now;
    }
    engine_.Process(now);
}

void GccController::SetDesiredBitrate(std::uint32_t bitrate_bps) {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    engine_.SetDesiredBitrate(bitrate_bps, NowUptimeMs());
}

void GccController::SetBitrateLimits(std::uint32_t min_bps,
                                     std::uint32_t max_bps) {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    if (min_bps > 0) {
        engine_.SetMinOutgoingBitrate(min_bps);
    }
    if (max_bps > 0) {
        engine_.SetMaxOutgoingBitrate(max_bps);
    }
}

void GccController::PushSenderBitrateHint(std::uint32_t floor_bitrate_bps) {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    engine_.PushSenderBitrateHint(floor_bitrate_bps, NowUptimeMs());
}

std::uint32_t GccController::TargetBitrateBps() const {
    return engine_.GetTargetBitrateBps();
}

double GccController::PacketLoss() const {
    return engine_.GetPacketLoss();
}

GccEngine::Bitrates GccController::Bitrates() const {
    return engine_.GetBitrates();
}

void GccController::OnTargetBitrateChanged(
        GccEngine* /*engine*/, const GccEngine::Bitrates& bitrates) {
    OnTargetBitrateFn cb;
    {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        cb = on_target_bitrate_;
    }
    if (cb) {
        cb(bitrates.available_bitrate);
    }
}

std::uint32_t ComputeProbeBurstBytes(
        const GccEngine::ProbePacketInfo& info, std::uint32_t min_bytes) {
    std::uint32_t burst =
        std::max(min_bytes, static_cast<std::uint32_t>(info.size));
    if (info.probe_min_packets > 0 && info.probe_min_bytes > 0) {
        const std::uint32_t avg =
            (static_cast<std::uint32_t>(info.probe_min_bytes) +
             static_cast<std::uint32_t>(info.probe_min_packets) - 1u) /
            static_cast<std::uint32_t>(info.probe_min_packets);
        burst = std::max(burst, avg);
    }
    if (info.pacing_send_bitrate_bps > 0) {
        const std::uint64_t tick_bytes =
            static_cast<std::uint64_t>(info.pacing_send_bitrate_bps) *
            kRtcTickMs / 8000ULL;
        burst = static_cast<std::uint32_t>(
            std::max<std::uint64_t>(burst, tick_bytes));
    }
    return burst;
}

void GccController::OnSendProbePacket(
        GccEngine* /*engine*/, const GccEngine::ProbePacketInfo& info) {
    // 只在 Process() 线程触发，mu_ 已被 Process 持有（recursive）。
    if (probe_send_callback_) {
        // PC 每 5ms 驱动一次 Process（kRtcTickMs）。只发 info.size 指定的一个小包无法
        // 达到 pacing_send_bitrate_bps；按调度间隔补足本拍字节数，并拆成 MTU 包。
        const std::uint32_t burst_bytes = ComputeProbeBurstBytes(info, 0);
        constexpr std::uint32_t kProbeMtuBytes = 1200;
        std::uint32_t remaining = burst_bytes;
        while (remaining > 0) {
            const std::uint32_t chunk = std::min(remaining, kProbeMtuBytes);
            if (!probe_send_callback_(chunk)) break;
            remaining -= chunk;
        }
    }
}

}  // namespace xrtc
