// xrtc GoogCC 发送端拥塞控制引擎实现。

#include "rtc/cc/gcc_engine.h"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <vector>

#include "api/transport/goog_cc_factory.h"
#include "api/transport/network_types.h"
#include "call/rtp_transport_controller_send.h"
#include "cc_clock.h"
#include "modules/pacing/packet_router.h"
#include "modules/rtp_rtcp/source/rtp_packet/transport_feedback.h"
#include "rtc/cc/twcc_feedback_parser.h"

namespace xrtc {
namespace {

constexpr float kMaxBitrateMarginFactor = 0.1f;
constexpr float kMaxBitrateIncrementFactor = 1.35f;
constexpr float kMaxPaddingBitrateFactor = 0.85f;
constexpr std::uint64_t kAvailableBitrateEventIntervalMs = 1000u;
constexpr std::size_t kPacketLossHistogramLength = 24u;
constexpr std::uint32_t kMinOutgoingBitrateBps = 30'000u;
constexpr std::size_t kMaxQueueSize = 1024u;

constexpr std::size_t kProbePacketMinBytes = 12u;
constexpr std::size_t kProbePacketMaxBytes = 1400u;

inline std::size_t AlignProbePacketSize(std::size_t len) {
    // 4 字节向上对齐并钳位到 [12, 1400]，与 RTP 最小头长及 MTU 上限保持一致。
    const std::size_t padded = (len + 3u) & ~std::size_t{3u};
    return std::clamp(padded, kProbePacketMinBytes, kProbePacketMaxBytes);
}

// 期望码率峰值缓慢衰减器（5%/s），避免编码器短时静止/低码率帧导致目标上限骤降。
class DesiredBitrateSmoother {
 public:
    static constexpr float kDefaultDecreaseFactor = 0.05f;

    explicit DesiredBitrateSmoother(
        float decrease_factor = kDefaultDecreaseFactor)
        : decrease_factor_(decrease_factor) {}

    std::uint32_t GetValue() const { return value_; }

    void Update(std::uint32_t value, std::uint64_t now_ms) {
        if (value_ == 0u) {
            value_ = value;
            highest_value_ = value;
            highest_updated_at_ms_ = now_ms;
            return;
        }
        if (value >= value_) {
            value_ = value;
            highest_value_ = value;
            highest_updated_at_ms_ = now_ms;
        } else {
            const std::uint64_t elapsed_ms = now_ms - highest_updated_at_ms_;
            const auto subtraction = static_cast<std::uint32_t>(
                highest_value_ * decrease_factor_ * (elapsed_ms / 1000.0));
            value_ = std::max<std::uint32_t>(
                value,
                highest_value_ > subtraction ? (highest_value_ - subtraction)
                                             : value);
        }
    }

    void ForceUpdate(std::uint32_t value, std::uint64_t now_ms) {
        value_ = value;
        highest_value_ = value;
        highest_updated_at_ms_ = now_ms;
    }

 private:
    float decrease_factor_ = kDefaultDecreaseFactor;
    std::uint32_t value_ = 0u;
    std::uint32_t highest_value_ = 0u;
    std::uint64_t highest_updated_at_ms_ = 0u;
};

struct RtpPacketItem {
    std::uint16_t transport_wide_seq;
    std::size_t size;
    std::uint64_t now_ms;
};

struct TwccFeedbackItem {
    std::shared_ptr<const std::vector<std::uint8_t>> data;
    std::uint64_t now_ms;
};

struct RtcpReceiverReportItem {
    std::uint32_t rtcp_sender_ssrc;
    std::vector<GccEngine::RtcpReceiverReportBlock> blocks;
    float rtt_ms;
    std::uint64_t now_ms;
};

}  // namespace

class GccEngine::Impl : public webrtc::PacketRouter,
                        public webrtc::TargetTransferRateObserver {
 public:
    Impl(GccEngine* owner,
         GccEngine::Listener* listener,
         const GccEngine::Config& config)
        : owner_(owner),
          listener_(listener),
          initial_available_bitrate_(
              std::max(config.initial_bitrate_bps, kMinOutgoingBitrateBps)),
          max_outgoing_bitrate_(config.max_bitrate_bps),
          min_outgoing_bitrate_(config.min_bitrate_bps) {
        webrtc::GoogCcFactoryConfig cc_config;
        cc_config.feedback_only = true;
        controller_factory_ =
            std::make_unique<webrtc::GoogCcNetworkControllerFactory>(
                std::move(cc_config));
    }

    ~Impl() override { DestroyController(); }

    void InitializeController() {
        webrtc::BitrateConstraints bitrate_config;
        bitrate_config.start_bitrate_bps =
            static_cast<int>(initial_available_bitrate_);

        transport_controller_ =
            std::make_unique<webrtc::RtpTransportControllerSend>(
                this, nullptr, controller_factory_.get(), bitrate_config);
        transport_controller_->RegisterTargetTransferRateObserver(this);
        transport_controller_->EnablePeriodicAlrProbing(true);

        process_interval_ms_ = std::min(
            transport_controller_->packet_sender()->TimeUntilNextProcess(),
            controller_factory_->GetProcessInterval().ms());
    }

    void DestroyController() { transport_controller_.reset(); }

    void TransportConnected() {
        if (!transport_controller_) {
            InitializeController();
        }
        transport_controller_->OnNetworkAvailability(true);
    }

    void TransportDisconnected() {
        const auto now_ms = cc::Clock::GetTimeMs();
        bitrates_.desired_bitrate = 0u;
        bitrates_.effective_desired_bitrate = 0u;
        desired_bitrate_smoother_.ForceUpdate(0u, now_ms);
        if (transport_controller_) {
            transport_controller_->OnNetworkAvailability(false);
        }
    }

    void OnRtpPacketSent(std::uint16_t transport_wide_seq,
                         std::size_t size,
                         std::uint64_t now_ms) {
        std::lock_guard<std::mutex> lk(queue_mu_);
        if (rtp_queue_.size() >= kMaxQueueSize) {
            rtp_queue_.pop_front();
        }
        rtp_queue_.push_back({transport_wide_seq, size, now_ms});
    }

    void OnTwccFeedback(const std::uint8_t* data,
                        std::size_t len,
                        std::uint64_t now_ms) {
        std::lock_guard<std::mutex> lk(queue_mu_);
        if (twcc_queue_.size() >= kMaxQueueSize) {
            twcc_queue_.pop_front();
        }
        twcc_queue_.push_back(
            {std::make_shared<const std::vector<std::uint8_t>>(data, data + len),
             now_ms});
    }

    void OnRtcpReceiverReport(std::uint32_t rtcp_sender_ssrc,
                              const GccEngine::RtcpReceiverReportBlock* blocks,
                              std::size_t block_count,
                              float rtt_ms,
                              std::uint64_t now_ms) {
        if (blocks == nullptr || block_count == 0) {
            return;
        }
        std::lock_guard<std::mutex> lk(queue_mu_);
        if (rtcp_queue_.size() >= kMaxQueueSize) {
            rtcp_queue_.pop_front();
        }
        rtcp_queue_.push_back(
            {rtcp_sender_ssrc,
             std::vector<GccEngine::RtcpReceiverReportBlock>(
                 blocks, blocks + block_count),
             rtt_ms,
             now_ms});
    }

    void OnReceiverReport(std::uint8_t fraction_lost,
                          std::int32_t total_lost,
                          std::uint32_t last_seq,
                          std::uint32_t jitter,
                          float rtt_ms,
                          std::uint64_t now_ms) {
        GccEngine::RtcpReceiverReportBlock block;
        block.source_ssrc = 0;
        block.fraction_lost = fraction_lost;
        block.packets_lost = total_lost;
        block.extended_highest_sequence_number = last_seq;
        block.jitter = jitter;
        block.last_sender_report_timestamp = 0;
        block.delay_since_last_sender_report = 0;
        OnRtcpReceiverReport(0, &block, 1, rtt_ms, now_ms);
    }

    std::uint64_t Process(std::uint64_t now_ms) {
        if (!transport_controller_) {
            return 25u;
        }

        const std::uint32_t previous_available_bitrate =
            bitrates_.available_bitrate;

        ProcessQueuedItems();

        // 队列项会按各自事件时间临时更新时钟，周期推进使用本次 Process 时刻。
        cc::Clock::SetCurrentTimeMs(now_ms);
        transport_controller_->Process();
        transport_controller_->packet_sender()->Process();

        const std::uint64_t next_interval = std::min<std::uint64_t>(
            static_cast<std::uint64_t>(
                transport_controller_->packet_sender()->TimeUntilNextProcess()),
            static_cast<std::uint64_t>(
                controller_factory_->GetProcessInterval().ms()));

        MayEmitAvailableBitrateEvent(previous_available_bitrate, now_ms);
        return next_interval;
    }

    void SetDesiredBitrate(std::uint32_t desired_bitrate, bool force) {
        const auto now_ms = cc::Clock::GetTimeMs();
        if (!force) {
            desired_bitrate_smoother_.Update(desired_bitrate, now_ms);
        } else {
            desired_bitrate_smoother_.ForceUpdate(desired_bitrate, now_ms);
        }

        bitrates_.desired_bitrate = desired_bitrate;
        bitrates_.effective_desired_bitrate =
            desired_bitrate_smoother_.GetValue();
        bitrates_.min_bitrate =
            std::max(min_outgoing_bitrate_, kMinOutgoingBitrateBps);

        // TWCC 尚未产出可用估计时为 0：此时保留 initial_available_bitrate_ 作为起点，
        // 避免首帧 SetDesiredBitrate 把探测起点压回 kMinOutgoingBitrateBps。
        if (bitrates_.available_bitrate > 0u) {
            bitrates_.start_bitrate =
                std::max(kMinOutgoingBitrateBps, bitrates_.available_bitrate);
        } else {
            bitrates_.start_bitrate =
                std::max(kMinOutgoingBitrateBps, initial_available_bitrate_);
        }

        ApplyBitrateUpdates();
    }

    void SetMaxOutgoingBitrate(std::uint32_t max_bitrate) {
        max_outgoing_bitrate_ = max_bitrate;
        ApplyBitrateUpdates();
        if (max_outgoing_bitrate_ > 0u) {
            bitrates_.available_bitrate =
                std::min(max_outgoing_bitrate_, bitrates_.available_bitrate);
        }
    }

    void SetMinOutgoingBitrate(std::uint32_t min_bitrate) {
        min_outgoing_bitrate_ = min_bitrate;
        ApplyBitrateUpdates();
        bitrates_.min_bitrate =
            std::max(min_outgoing_bitrate_, kMinOutgoingBitrateBps);
    }

    void PushSenderBitrateHint(std::uint32_t floor_bps) {
        if (!transport_controller_) {
            return;
        }
        std::uint32_t hard_max =
            (max_outgoing_bitrate_ > 0u)
                ? max_outgoing_bitrate_
                : std::numeric_limits<std::uint32_t>::max();
        if (bitrates_.max_bitrate > 0u) {
            hard_max = std::min(hard_max, bitrates_.max_bitrate);
        }

        std::uint32_t want = std::max(
            {floor_bps, bitrates_.available_bitrate, kMinOutgoingBitrateBps});
        if (hard_max > 0u) {
            want = std::min(want, hard_max);
        }

        bitrates_.start_bitrate = want;
        ApplyBitrateUpdates();
    }

    std::uint32_t GetTargetBitrateBps() const {
        return bitrates_.available_bitrate;
    }

    double GetPacketLoss() const { return packet_loss_; }

    GccEngine::Bitrates GetBitrates() const { return bitrates_; }

    // webrtc::TargetTransferRateObserver
    void OnTargetTransferRate(
        webrtc::TargetTransferRate target_transfer_rate) override {
        const std::uint32_t previous_available_bitrate =
            bitrates_.available_bitrate;

        if (target_transfer_rate.target_rate.bps() >
            std::numeric_limits<std::uint32_t>::max()) {
            bitrates_.available_bitrate =
                std::numeric_limits<std::uint32_t>::max();
        } else {
            bitrates_.available_bitrate = static_cast<std::uint32_t>(
                target_transfer_rate.target_rate.bps());
        }

        MayEmitAvailableBitrateEvent(previous_available_bitrate,
                                     cc::Clock::GetTimeMs());
    }

    // webrtc::PacketRouter
    std::size_t SendPadding(
        std::size_t target_size_bytes,
        const webrtc::PacedPacketInfo& pacing_info) override {
        const std::size_t aligned_size = AlignProbePacketSize(target_size_bytes);
        if (listener_ != nullptr) {
            GccEngine::ProbePacketInfo info;
            info.size = aligned_size;
            info.probe_cluster_id = pacing_info.probe_cluster_id;
            info.probe_min_bytes = pacing_info.probe_cluster_min_bytes;
            info.probe_min_packets = pacing_info.probe_cluster_min_probes;
            info.pacing_send_bitrate_bps = pacing_info.send_bitrate_bps;
            listener_->OnSendProbePacket(owner_, info);
        }
        return aligned_size;
    }

 private:
    void ProcessQueuedItems() {
        std::deque<RtpPacketItem> rtp_items;
        std::deque<TwccFeedbackItem> twcc_items;
        std::deque<RtcpReceiverReportItem> rtcp_items;
        {
            std::lock_guard<std::mutex> lk(queue_mu_);
            rtp_items.swap(rtp_queue_);
            twcc_items.swap(twcc_queue_);
            rtcp_items.swap(rtcp_queue_);
        }

        for (const auto& item : rtp_items) {
            cc::Clock::SetCurrentTimeMs(item.now_ms);
            ProcessRtpPacketSent(item.transport_wide_seq, item.size);
        }

        for (const auto& item : twcc_items) {
            cc::Clock::SetCurrentTimeMs(item.now_ms);
            ProcessTwccFeedback(item.data->data(), item.data->size());
        }

        for (const auto& item : rtcp_items) {
            cc::Clock::SetCurrentTimeMs(item.now_ms);
            ProcessRtcpReceiverReport(item.rtcp_sender_ssrc,
                                      item.blocks.data(),
                                      item.blocks.size(),
                                      item.rtt_ms);
        }
    }

    void ProcessRtpPacketSent(std::uint16_t transport_wide_seq,
                              std::size_t size) {
        if (!transport_controller_) {
            return;
        }
        webrtc::RtpPacketSendInfo packet_info;
        packet_info.transport_sequence_number = transport_wide_seq;
        packet_info.length = size;
        packet_info.pacing_info =
            transport_controller_->packet_sender()->GetPacingInfo();

        transport_controller_->packet_sender()->InsertPacket(size);
        transport_controller_->OnAddPacket(packet_info);

        const rtc::SentPacket sent_packet(transport_wide_seq,
                                          cc::Clock::GetTimeMsInt64());
        transport_controller_->OnSentPacket(sent_packet, size);
    }

    void ProcessTwccFeedback(const std::uint8_t* data, std::size_t len) {
        TwccFeedbackPacket parsed;
        if (!ParseTwccFeedback(data, len, &parsed)) {
            return;
        }

        const std::size_t expected_packets = parsed.packet_status_count;
        std::size_t lost_packets = 0;

        webrtc::rtcp::TransportFeedback feedback;
        feedback.SetBase(parsed.base_sequence_number,
                         parsed.packet_status_count,
                         parsed.reference_time);
        for (const auto& result : parsed.results) {
            if (result.received) {
                feedback.AddReceivedPacket(result.sequence_number,
                                           result.delta_ticks);
            } else {
                ++lost_packets;
            }
        }

        if (expected_packets > 0) {
            UpdatePacketLoss(static_cast<double>(lost_packets) /
                             static_cast<double>(expected_packets));
        }

        if (transport_controller_) {
            transport_controller_->OnTransportFeedback(feedback);
        }
    }

    void ProcessRtcpReceiverReport(
        std::uint32_t rtcp_sender_ssrc,
        const GccEngine::RtcpReceiverReportBlock* blocks,
        std::size_t block_count,
        float rtt_ms) {
        if (!transport_controller_ || blocks == nullptr || block_count == 0) {
            return;
        }

        webrtc::ReportBlockList report_block_list;
        for (std::size_t i = 0; i < block_count; ++i) {
            const auto& b = blocks[i];
            report_block_list.emplace_back(rtcp_sender_ssrc,
                                           b.source_ssrc,
                                           b.fraction_lost,
                                           b.packets_lost,
                                           b.extended_highest_sequence_number,
                                           b.jitter,
                                           b.last_sender_report_timestamp,
                                           b.delay_since_last_sender_report);
        }

        transport_controller_->OnReceivedRtcpReceiverReport(
            report_block_list,
            static_cast<std::int64_t>(rtt_ms),
            cc::Clock::GetTimeMsInt64());
    }

    void UpdatePacketLoss(double packet_loss) {
        if (packet_loss_history_.size() == kPacketLossHistogramLength) {
            packet_loss_history_.pop_front();
        }
        packet_loss_history_.push_back(packet_loss);

        std::size_t weight = 0;
        std::size_t samples = 0;
        double total_loss = 0.0;
        for (double entry : packet_loss_history_) {
            ++weight;
            samples += weight;
            total_loss += static_cast<double>(weight) * entry;
        }
        packet_loss_ = total_loss / static_cast<double>(samples);
    }

    void ApplyBitrateUpdates() {
        const std::uint32_t current_max_bitrate = bitrates_.max_bitrate;
        std::uint32_t new_max_bitrate = 0;

        if (desired_bitrate_smoother_.GetValue() > 0u) {
            new_max_bitrate = std::max(
                initial_available_bitrate_,
                static_cast<std::uint32_t>(
                    desired_bitrate_smoother_.GetValue() *
                    kMaxBitrateIncrementFactor));

            const float margin = new_max_bitrate * kMaxBitrateMarginFactor;
            if (current_max_bitrate > new_max_bitrate - margin &&
                current_max_bitrate < new_max_bitrate + margin) {
                new_max_bitrate = current_max_bitrate;
            }
        } else {
            new_max_bitrate = initial_available_bitrate_;
        }

        if (max_outgoing_bitrate_ > 0u) {
            new_max_bitrate = std::min(max_outgoing_bitrate_, new_max_bitrate);
        }

        if (new_max_bitrate != current_max_bitrate) {
            bitrates_.max_padding_bitrate = static_cast<std::uint32_t>(
                new_max_bitrate * kMaxPaddingBitrateFactor);
            bitrates_.max_bitrate = new_max_bitrate;
        }

        bitrates_.min_bitrate =
            std::max(min_outgoing_bitrate_, kMinOutgoingBitrateBps);

        if (!transport_controller_) {
            return;
        }

        transport_controller_->SetAllocatedSendBitrateLimits(
            static_cast<int>(bitrates_.min_bitrate),
            static_cast<int>(bitrates_.max_padding_bitrate),
            static_cast<int>(bitrates_.max_bitrate));

        webrtc::TargetRateConstraints constraints;
        constraints.at_time = webrtc::Timestamp::ms(cc::Clock::GetTimeMsInt64());
        constraints.min_data_rate =
            webrtc::DataRate::bps(bitrates_.min_bitrate);
        constraints.max_data_rate =
            webrtc::DataRate::bps(bitrates_.max_bitrate);
        constraints.starting_rate =
            webrtc::DataRate::bps(bitrates_.start_bitrate);

        transport_controller_->SetClientBitratePreferences(constraints);
    }

    void MayEmitAvailableBitrateEvent(std::uint32_t previous_available_bitrate,
                                      std::uint64_t now_ms) {
        const std::uint32_t now_avail = bitrates_.available_bitrate;
        const bool changed = (now_avail != previous_available_bitrate);

        if (!event_time_initialized_) {
            event_time_initialized_ = true;
            last_event_at_ms_ = now_ms;
        }

        bool notify = false;
        if (!event_called_) {
            event_called_ = true;
            notify = true;
        } else {
            const std::uint64_t elapsed =
                (now_ms >= last_event_at_ms_) ? (now_ms - last_event_at_ms_)
                                              : 0u;
            if (!changed) {
                notify = (elapsed >= kAvailableBitrateEventIntervalMs);
            } else if (elapsed >= kAvailableBitrateEventIntervalMs) {
                notify = true;
            } else if (now_avail < previous_available_bitrate * 0.95) {
                notify = true;
            } else if (static_cast<double>(now_avail) >
                       static_cast<double>(previous_available_bitrate) * 1.20) {
                notify = true;
            }
        }

        if (notify) {
            last_event_at_ms_ = now_ms;
            if (listener_ != nullptr) {
                listener_->OnTargetBitrateChanged(owner_, GetBitrates());
            }
        }
    }

    GccEngine* owner_ = nullptr;
    GccEngine::Listener* listener_ = nullptr;

    std::unique_ptr<webrtc::NetworkControllerFactoryInterface>
        controller_factory_;
    std::unique_ptr<webrtc::RtpTransportControllerSend> transport_controller_;

    std::uint32_t initial_available_bitrate_ = 0u;
    std::uint32_t max_outgoing_bitrate_ = 0u;
    std::uint32_t min_outgoing_bitrate_ = 0u;

    GccEngine::Bitrates bitrates_;

    bool event_called_ = false;
    bool event_time_initialized_ = false;
    std::uint64_t last_event_at_ms_ = 0u;
    DesiredBitrateSmoother desired_bitrate_smoother_;
    std::deque<double> packet_loss_history_;
    double packet_loss_ = 0.0;
    std::int64_t process_interval_ms_ = 25;

    std::mutex queue_mu_;
    std::deque<RtpPacketItem> rtp_queue_;
    std::deque<TwccFeedbackItem> twcc_queue_;
    std::deque<RtcpReceiverReportItem> rtcp_queue_;
};

// --- GccEngine public API ---

GccEngine::GccEngine(Listener* listener, const Config& config)
    : impl_(std::make_unique<Impl>(this, listener, config)) {}

GccEngine::~GccEngine() = default;

void GccEngine::TransportConnected(std::uint64_t now_ms) {
    cc::Clock::SetCurrentTimeMs(now_ms);
    impl_->TransportConnected();
}

void GccEngine::TransportDisconnected(std::uint64_t now_ms) {
    cc::Clock::SetCurrentTimeMs(now_ms);
    impl_->TransportDisconnected();
}

void GccEngine::OnRtpPacketSent(std::uint16_t transport_wide_seq,
                                std::size_t size,
                                std::uint64_t now_ms) {
    impl_->OnRtpPacketSent(transport_wide_seq, size, now_ms);
}

void GccEngine::OnTwccFeedback(const std::uint8_t* data,
                               std::size_t len,
                               std::uint64_t now_ms) {
    impl_->OnTwccFeedback(data, len, now_ms);
}

void GccEngine::OnRtcpReceiverReport(std::uint32_t rtcp_sender_ssrc,
                                     const RtcpReceiverReportBlock* blocks,
                                     std::size_t block_count,
                                     float rtt_ms,
                                     std::uint64_t now_ms) {
    impl_->OnRtcpReceiverReport(rtcp_sender_ssrc, blocks, block_count, rtt_ms,
                                now_ms);
}

void GccEngine::OnReceiverReport(std::uint8_t fraction_lost,
                                 std::int32_t total_lost,
                                 std::uint32_t last_seq,
                                 std::uint32_t jitter,
                                 float rtt_ms,
                                 std::uint64_t now_ms) {
    impl_->OnReceiverReport(fraction_lost, total_lost, last_seq, jitter, rtt_ms,
                            now_ms);
}

std::uint64_t GccEngine::Process(std::uint64_t now_ms) {
    cc::Clock::SetCurrentTimeMs(now_ms);
    return impl_->Process(now_ms);
}

void GccEngine::SetDesiredBitrate(std::uint32_t desired_bitrate_bps,
                                  std::uint64_t now_ms) {
    cc::Clock::SetCurrentTimeMs(now_ms);
    impl_->SetDesiredBitrate(desired_bitrate_bps, false);
}

void GccEngine::SetMaxOutgoingBitrate(std::uint32_t max_bitrate_bps) {
    impl_->SetMaxOutgoingBitrate(max_bitrate_bps);
}

void GccEngine::SetMinOutgoingBitrate(std::uint32_t min_bitrate_bps) {
    impl_->SetMinOutgoingBitrate(min_bitrate_bps);
}

void GccEngine::PushSenderBitrateHint(std::uint32_t floor_bitrate_bps,
                                      std::uint64_t now_ms) {
    cc::Clock::SetCurrentTimeMs(now_ms);
    impl_->PushSenderBitrateHint(floor_bitrate_bps);
}

std::uint32_t GccEngine::GetTargetBitrateBps() const {
    return impl_->GetTargetBitrateBps();
}

double GccEngine::GetPacketLoss() const {
    return impl_->GetPacketLoss();
}

GccEngine::Bitrates GccEngine::GetBitrates() const {
    return impl_->GetBitrates();
}

}  // namespace xrtc
