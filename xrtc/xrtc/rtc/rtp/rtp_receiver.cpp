// RTP 接收链实现。
//
// 输入是 ICE 解密后的单个 RTP 数据报。实现先恢复 RTX 的 OSN，再以完整 wire
// 缓冲交给 JitterBuffer；后者同步输出帧或缺包信息。本文件不创建线程，调用者
// 必须在 ICE I/O 线程串行驱动收包和 NACK 扫描。

#include "rtc/rtp/rtp_receiver.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "net/io_buffer.h"
#include "net/logger.h"
#include "net/time_utils.h"

namespace xrtc {

namespace {
constexpr std::uint32_t kNackMaxSeqs = 64;

// 诊断开关：XRTC_TWCC_TRACE=1 时逐包打印 (twcc_seq, arrival_ms, abs_send_us)，
// 供离线重建对端 GCC 的 trendline 输入（delta_arrival - delta_send）。
bool TwccTraceEnabled() {
    static const bool enabled = [] {
        const char* v = std::getenv("XRTC_TWCC_TRACE");
        return v != nullptr && v[0] == '1';
    }();
    return enabled;
}
}

RtpReceiver::RtpReceiver(MediaTrackKind kind,
                         std::uint32_t ssrc,
                         std::uint8_t payload_type,
                         std::uint32_t clock_rate)
    : kind_(kind),
      ssrc_(ssrc),
      payload_type_(payload_type),
      clock_rate_(clock_rate == 0 ? (kind == MediaTrackKind::kVideo ? 90000u : 48000u)
                                   : clock_rate) {
    // 音频窗口默认 200ms、视频默认 1s，由各自 JitterBuffer 实现决定（传 0）。
    jitter_buffer_ = CreateJitterBuffer(kind_, clock_rate_, 0);
    jitter_buffer_->SetOnFrameDropped(
        [this](std::uint16_t first, std::uint16_t last, std::uint32_t /*ts*/) {
            XRTC_LOGD("rcv: frame dropped ssrc=%u seq=[%u..%u]", ssrc_.load(), first, last);
            // 闭区间 [first, last] 的包数；16 位序号回绕由模差 +1 处理。
            const std::uint32_t dropped =
                static_cast<std::uint32_t>(static_cast<std::uint16_t>(last - first)) + 1u;
            jb_dropped_total_.fetch_add(dropped, std::memory_order_relaxed);
        });
}

void RtpReceiver::SetOnFrame(RtpReceiverOnFrameFn fn) {
    {
        std::lock_guard<std::mutex> lk(callback_mu_);
        on_frame_ = std::move(fn);
    }
    jitter_buffer_->SetOnFrameReady(
        [this](const std::uint8_t* data, std::uint32_t size,
               std::uint32_t rtp_ts, bool is_keyframe) {
            RtpReceiverOnFrameFn cb;
            {
                std::lock_guard<std::mutex> lk(callback_mu_);
                cb = on_frame_;
            }
            if (!cb) return;
            Frame f;
            f.data = data;
            f.size = size;
            f.is_keyframe = is_keyframe;
            f.kind = kind_;
            f.ssrc = ssrc_;
            f.payload_type = payload_type_;
            // 把线上 RTP 时间戳换算为流内单调毫秒（首帧为原点，int32 差处理
            // 32 位回绕），外部不感知 RTP 时钟单位。
            if (!rx_ts_inited_) {
                rx_ts_origin_ = rtp_ts;
                rx_ts_inited_ = true;
            }
            const std::int64_t delta = static_cast<std::int64_t>(
                static_cast<std::int32_t>(rtp_ts - rx_ts_origin_));
            f.timestamp = delta > 0
                ? (static_cast<std::uint64_t>(delta) * 1000ULL) / clock_rate_
                : 0;
            cb(f);
        });
}

void RtpReceiver::SetNackRequestHandler(RtpReceiverOnNackFn fn) {
    std::lock_guard<std::mutex> lk(callback_mu_);
    on_nack_ = std::move(fn);
}

void RtpReceiver::MaybeLogRxStats() {
    const std::uint64_t now = NowUptimeMs();
    if (rxstat_start_ms_ == 0) {
        rxstat_start_ms_ = now;
        return;
    }
    const std::uint64_t elapsed = now - rxstat_start_ms_;
    if (elapsed < 1000) {
        return;
    }
    if (stat_owd_n_ > 0) {
        XRTC_LOGI("rcv stats: %s ssrc=%u +%llu pkts (+%llu rtx) pt_reject=%llu jb_reject=%llu owd min=%.1f avg=%.1f max=%.1f ms (n=%u)",
                  kind_ == MediaTrackKind::kVideo ? "video" : "audio",
                  ssrc_.load(),
                  static_cast<unsigned long long>(rxstat_pkts_),
                  static_cast<unsigned long long>(rxstat_rtx_),
                  static_cast<unsigned long long>(rxstat_pt_reject_),
                  static_cast<unsigned long long>(rxstat_jb_reject_),
                  stat_owd_min_,
                  stat_owd_sum_ / stat_owd_n_,
                  stat_owd_max_,
                  stat_owd_n_);
    } else {
        XRTC_LOGI("rcv stats: %s ssrc=%u +%llu pkts (+%llu rtx) pt_reject=%llu jb_reject=%llu",
                  kind_ == MediaTrackKind::kVideo ? "video" : "audio",
                  ssrc_.load(),
                  static_cast<unsigned long long>(rxstat_pkts_),
                  static_cast<unsigned long long>(rxstat_rtx_),
                  static_cast<unsigned long long>(rxstat_pt_reject_),
                  static_cast<unsigned long long>(rxstat_jb_reject_));
    }
    rxstat_pkts_ = 0;
    rxstat_rtx_ = 0;
    rxstat_pt_reject_ = 0;
    rxstat_jb_reject_ = 0;
    rxstat_start_ms_ = now;
    stat_owd_sum_ = 0.0;
    stat_owd_min_ = 0.0;
    stat_owd_max_ = 0.0;
    stat_owd_n_ = 0;
}

bool RtpReceiver::HandleDecryptedRtpPacket(const std::uint8_t* data,
                                           std::uint32_t len,
                                           bool record_twcc) {
    if (data == nullptr || len < 12) return false;
    MaybeLogRxStats();
    std::vector<std::uint8_t> buf(data, data + len);

    const std::uint32_t pkt_ssrc = ReadU32Be(buf.data() + 8);
    const std::uint8_t pkt_pt = buf[1] & 0x7Fu;

    // TWCC 是 transport 级信息，必须先于媒体 SSRC/PT 过滤记录。
    if (record_twcc) {
        RecordTwccArrival(buf.data(), static_cast<std::uint32_t>(buf.size()),
                          pkt_ssrc, pkt_pt);
    }

    // SSRC / PT 过滤（学习模式：首包接受任何 SSRC，但同 Transceiver 内必须保持一致）。
    const bool is_rtx =
        rtx_ssrc_ != 0 && rtx_payload_type_ != 0 &&
        pkt_ssrc == rtx_ssrc_ && pkt_pt == rtx_payload_type_;
    ++rxstat_pkts_;
    if (is_rtx) ++rxstat_rtx_;
    if (!PassSsrcPtFilter(pkt_ssrc, pkt_pt, is_rtx)) {
        return false;
    }

    RecordOneWayDelay(buf.data(), static_cast<std::uint32_t>(buf.size()));

    std::shared_ptr<RtpPacket> packet;
    if (is_rtx) {
        packet = RestoreFromRtx(buf.data(), static_cast<std::uint32_t>(buf.size()));
        if (packet == nullptr) return false;
    } else {
        packet = std::make_shared<RtpPacket>();
        if (!packet->TakeRawPacket(std::move(buf))) {
            XRTC_LOGW("rcv: rtp parse failed ssrc=%u", ssrc_.load());
            return false;
        }
    }

    const auto packet_index = packets_received_.fetch_add(1);
    bytes_received_.fetch_add(len);
    UpdateSequenceStats(packet->Header().sequence_number);
    if (packet_index == 0) {
        XRTC_LOGI("rcv: first SRTP packet decrypted kind=%s ssrc=%u pt=%u bytes=%d",
                  kind_ == MediaTrackKind::kVideo ? "video" : "audio",
                  pkt_ssrc, static_cast<unsigned>(payload_type_),
                  static_cast<int>(len));
    }

    // 纯 padding 包（如 GCC 探测包）也正常入 JitterBuffer：序号计入跟踪
    // （避免被当作丢包触发 NACK），组帧时由各 JitterBuffer 实现跳过。
    if (!jitter_buffer_->Push(std::move(packet))) {
        ++rxstat_jb_reject_;
        return false;
    }
    // 缺包的发现时刻必须是 RTP 到达时，而不是下次定时扫描时；否则 20ms
    // reorder grace 会被 50ms 定时器额外放大一轮。
    if (nack_enabled_.load()) UpdateNackTracker(NowUptimeMs());
    return true;
}

void RtpReceiver::RecordTwccArrival(const std::uint8_t* data, std::uint32_t len,
                                    std::uint32_t pkt_ssrc,
                                    std::uint8_t pkt_pt) {
    if (twcc_ext_id_ == 0 || !on_twcc_packet_received_) {
        return;
    }
    // mediasoup 的 BWE probe 使用独立的 SSRC=1234、PT=127；若在媒体过滤后
    // 才记录，probe 永远没有到达反馈，对端只能确认当前媒体码率，无法探测
    // 更高带宽。
    std::uint16_t twcc_seq = 0;
    if (!RtpParseTransportWideSeq(data, len, twcc_ext_id_, &twcc_seq)) {
        return;
    }
    const std::uint64_t arrival_us = NowUptimeUs();
    on_twcc_packet_received_(twcc_seq, arrival_us, pkt_ssrc);
    if (TwccTraceEnabled()) {
        // 逐包追踪：到达时刻与对端 abs-send-time（us），音频无该扩展记 -1。
        std::int64_t abs_us = -1;
        if (abs_send_time_ext_id_ != 0) {
            std::uint32_t abs24 = 0;
            if (RtpParseAbsSendTime24(data, len,
                                      abs_send_time_ext_id_, &abs24)) {
                abs_us = static_cast<std::int64_t>(
                    (static_cast<std::uint64_t>(abs24) * 1000000ULL) / 262144ULL);
            }
        }
        XRTC_LOGI("twcc trace: %s seq=%u arrival_us=%llu abs_us=%lld ssrc=%u pt=%u",
                  kind_ == MediaTrackKind::kVideo ? "video" : "audio",
                  static_cast<unsigned>(twcc_seq),
                  static_cast<unsigned long long>(arrival_us),
                  static_cast<long long>(abs_us), pkt_ssrc,
                  static_cast<unsigned>(pkt_pt));
    }
}

bool RtpReceiver::PassSsrcPtFilter(std::uint32_t pkt_ssrc,
                                   std::uint8_t pkt_pt, bool is_rtx) {
    if (!is_rtx && pkt_pt != payload_type_) {
        ++rxstat_pt_reject_;
        return false;
    }
    if (!is_rtx && ssrc_.load() != 0 && pkt_ssrc != ssrc_.load()) {
        ++rxstat_pt_reject_;
        static std::atomic<std::uint32_t> ssrc_mismatch_logs{0};
        if (ssrc_mismatch_logs.fetch_add(1) < 8) {
            XRTC_LOGW("rcv: ssrc mismatch expect=%u got=%u pt=%u",
                      ssrc_.load(), pkt_ssrc, static_cast<unsigned>(payload_type_));
        }
        return false;
    }
    if (ssrc_.load() == 0 && is_rtx) {
        return false;
    }
    if (ssrc_.load() == 0) {
        ssrc_.store(pkt_ssrc);  // 学习首包 SSRC。
    }
    return true;
}

void RtpReceiver::RecordOneWayDelay(const std::uint8_t* data, std::uint32_t len) {
    // abs-send-time 单向延迟（OWD）统计：abs24 为 6bit 秒 + 18bit 小数（64s 回绕），
    // 与本地到达时刻求差并折叠到 ±32s。两侧时钟的恒定偏移不影响趋势判断。
    if (abs_send_time_ext_id_ == 0) {
        return;
    }
    std::uint32_t abs24 = 0;
    if (!RtpParseAbsSendTime24(data, len, abs_send_time_ext_id_, &abs24)) {
        return;
    }
    const double send_ms =
        static_cast<double>(abs24) * 1000.0 / 262144.0;
    const double arrival_ms =
        static_cast<double>(NowUptimeMs() % 64000ULL);
    double owd = arrival_ms - send_ms;
    if (owd > 32000.0) {
        owd -= 64000.0;
    } else if (owd < -32000.0) {
        owd += 64000.0;
    }
    if (stat_owd_n_ == 0) {
        stat_owd_min_ = owd;
        stat_owd_max_ = owd;
    } else {
        if (owd < stat_owd_min_) stat_owd_min_ = owd;
        if (owd > stat_owd_max_) stat_owd_max_ = owd;
    }
    stat_owd_sum_ += owd;
    ++stat_owd_n_;
}

std::shared_ptr<RtpPacket> RtpReceiver::RestoreFromRtx(const std::uint8_t* data,
                                                       std::uint32_t len) {
    RtpPacket rtx;
    if (!rtx.ParseFromBytes(data, len) || rtx.PayloadLength() < 2) {
        return nullptr;
    }
    RtpPacketHeader restored_header = rtx.Header();
    restored_header.payload_type = payload_type_;
    restored_header.sequence_number =
        static_cast<std::uint16_t>((std::uint16_t(rtx.Payload()[0]) << 8) |
                                   std::uint16_t(rtx.Payload()[1]));
    restored_header.ssrc = ssrc_.load();

    RtpPacket restored;
    if (!restored.Set(restored_header, rtx.Payload() + 2,
                      rtx.PayloadLength() - 2)) {
        return nullptr;
    }
    std::uint32_t restored_len = 0;
    if (!restored.WriteToBytes(nullptr, &restored_len)) return nullptr;
    std::vector<std::uint8_t> restored_raw(restored_len);
    if (!restored.WriteToBytes(restored_raw.data(), &restored_len)) {
        return nullptr;
    }
    auto packet = std::make_shared<RtpPacket>();
    if (!packet->TakeRawPacket(std::move(restored_raw))) {
        return nullptr;
    }
    return packet;
}

void RtpReceiver::UpdateNackTracker(std::uint64_t now) {
    std::uint16_t missing[kNackMaxSeqs];
    std::uint32_t count = 0;
    jitter_buffer_->GetMissingSeqNumbers(missing, kNackMaxSeqs, &count);
    std::lock_guard<std::mutex> lock(nack_mu_);
    for (std::uint32_t i = 0; i < count; ++i) {
        auto& state = nack_states_[missing[i]];
        if (state.first_seen_ms == 0) state.first_seen_ms = now;
    }
}

void RtpReceiver::ScanAndRequestNacks() {
    if (!nack_enabled_.load()) return;
    RtpReceiverOnNackFn cb;
    {
        std::lock_guard<std::mutex> lk(callback_mu_);
        cb = on_nack_;
    }
    if (!cb) return;
    const std::uint64_t now = NowUptimeMs();
    const std::uint64_t rtt_ms = static_cast<std::uint64_t>(
        std::clamp(nack_rtt_ms_.load(), 20u, 500u));
    const std::uint64_t retry_ms = std::max(kNackMinRetryMs, rtt_ms);
    // 允许一个 NACK 往返和一个 RTX 返回；同时不能超过 jitter buffer 窗口
    //（音频 200ms，视频 1s），超过窗口的重传回来也已被过期跳过。
    const std::uint64_t max_deadline_ms = jitter_buffer_->MaxLatencyMs();
    const std::uint64_t deadline_ms = std::clamp(
        rtt_ms * 2, std::min(kNackMinDeadlineMs, max_deadline_ms), max_deadline_ms);
    std::uint16_t missing[kNackMaxSeqs];
    std::uint32_t missing_count = 0;
    jitter_buffer_->GetMissingSeqNumbers(missing, kNackMaxSeqs, &missing_count);
    std::uint16_t seqs[kNackMaxSeqs];
    std::uint32_t count = 0;
    {
        std::lock_guard<std::mutex> lock(nack_mu_);
        std::unordered_map<std::uint16_t, bool> still_missing;
        for (std::uint32_t i = 0; i < missing_count; ++i) {
            const auto seq = missing[i];
            still_missing.emplace(seq, true);
            auto& state = nack_states_[seq];
            if (state.first_seen_ms == 0) state.first_seen_ms = now;
            const auto age = now - state.first_seen_ms;
            if (age < kNackDelayMs || age > deadline_ms ||
                state.retries >= kNackMaxRetries ||
                (state.last_sent_ms != 0 && now - state.last_sent_ms < retry_ms)) {
                continue;
            }
            seqs[count++] = seq;
            state.last_sent_ms = now;
            ++state.retries;
        }
        for (auto it = nack_states_.begin(); it != nack_states_.end();) {
            if (still_missing.find(it->first) == still_missing.end() ||
                now - it->second.first_seen_ms > deadline_ms) it = nack_states_.erase(it);
            else ++it;
        }
    }
    if (count != 0) {
        nack_sent_.fetch_add(count);
        cb(ssrc_.load(), seqs, count);
    }
}

std::uint32_t RtpReceiver::PacketsReceived() const {
    return packets_received_.load();
}
std::uint32_t RtpReceiver::BytesReceived() const {
    return bytes_received_.load();
}

double RtpReceiver::Jitter() const {
    return jitter_buffer_ ? jitter_buffer_->Jitter() : 0.0;
}

void RtpReceiver::UpdateSequenceStats(std::uint16_t seq) {
    std::lock_guard<std::mutex> lk(stats_mu_);
    if (!seq_stats_initialized_) {
        base_seq_ = seq;
        max_seq_ = seq;
        cycles_ = 0;
        seq_stats_initialized_ = true;
    } else {
        // RFC 3550 A.1：udelta 为模 2^16 的前向距离。
        const std::uint16_t udelta = static_cast<std::uint16_t>(seq - max_seq_);
        if (udelta < kMaxDropout) {
            if (seq < max_seq_) cycles_ += 65536;  // 回绕
            max_seq_ = seq;
        } else if (udelta <= static_cast<std::uint16_t>(65536u - kMaxMisorder)) {
            // 大跳变（超出正常前向跨度且不在回退乱序窗口内）：视为源重启，重新建立基准。
            base_seq_ = seq;
            max_seq_ = seq;
            cycles_ = 0;
            media_packets_received_ = 0;
            interval_expected_base_ = 0;
            interval_received_base_ = 0;
            // 窗口基准同步作废：旧序号空间的区间差已无意义，下次采集重建。
            window_initialized_ = false;
            window_disordered_ = 0;
        } else {
            // 乱序或 RTX 重传补包（在模 2^16 空间中落后 max_seq_ 1..kMaxMisorder-1），
            // 不推进 max_seq_，计入窗口乱序统计。
            ++window_disordered_;
        }
    }
    ++media_packets_received_;
}

RrStats RtpReceiver::CollectRrStats() {
    RrStats out;
    std::lock_guard<std::mutex> lk(stats_mu_);
    if (!seq_stats_initialized_) return out;
    out.initialized = true;
    const std::uint32_t ext_highest = cycles_ + max_seq_;
    out.extended_highest_sequence = ext_highest;
    const std::uint32_t expected = ext_highest - base_seq_ + 1;
    out.cumulative_packets_lost =
        static_cast<std::int32_t>(expected - media_packets_received_);
    const std::uint32_t expected_interval = expected - interval_expected_base_;
    const std::uint32_t received_interval =
        media_packets_received_ - interval_received_base_;
    const std::int32_t lost_interval =
        static_cast<std::int32_t>(expected_interval - received_interval);
    out.fraction_lost = (expected_interval == 0 || lost_interval <= 0)
        ? 0
        : static_cast<std::uint8_t>((lost_interval << 8) / expected_interval);
    interval_expected_base_ = expected;
    interval_received_base_ = media_packets_received_;
    const double jitter = Jitter();
    out.jitter = jitter > 0.0 ? static_cast<std::uint32_t>(jitter + 0.5) : 0;
    return out;
}

RtpWindowStats RtpReceiver::TakeWindowStats() {
    RtpWindowStats out;
    std::lock_guard<std::mutex> lk(stats_mu_);
    // JB 丢弃累计在 I/O 线程的回调中原子写，锁内读取稳定快照。
    const std::uint64_t jb_dropped_total =
        jb_dropped_total_.load(std::memory_order_relaxed);
    if (!seq_stats_initialized_) {
        // 从未收到过包：建立基准等待下个窗口，不产出指标。
        window_initialized_ = false;
        out.jb_dropped = jb_dropped_total - window_jb_dropped_base_;
        window_jb_dropped_base_ = jb_dropped_total;
        return out;
    }
    const std::uint32_t ext_highest = cycles_ + max_seq_;
    if (!window_initialized_) {
        // 首次采集：仅建立窗口基准，本窗口不计算丢包率（区间长度为 0）。
        window_initialized_ = true;
        window_ext_highest_base_ = ext_highest;
        window_received_base_ = media_packets_received_;
        window_jb_dropped_base_ = jb_dropped_total;
        window_disordered_ = 0;
        out.initialized = false;
        out.jitter_ms = Jitter();
        return out;
    }
    out.initialized = true;
    // 序号回绕后 ext_highest 单调不减；源重启会把 window_initialized_ 置 false。
    const std::uint32_t expected =
        ext_highest >= window_ext_highest_base_
            ? ext_highest - window_ext_highest_base_
            : 0u;
    const std::uint32_t received =
        media_packets_received_ >= window_received_base_
            ? media_packets_received_ - window_received_base_
            : 0u;
    out.expected = expected;
    out.received = received;
    out.disordered = window_disordered_;
    out.jb_dropped = jb_dropped_total >= window_jb_dropped_base_
                         ? jb_dropped_total - window_jb_dropped_base_
                         : 0u;
    if (expected > 0) {
        const std::int64_t lost =
            static_cast<std::int64_t>(expected) - static_cast<std::int64_t>(received);
        const double ratio = static_cast<double>(std::max<std::int64_t>(lost, 0)) /
                             static_cast<double>(expected);
        out.loss_ratio = std::clamp(ratio, 0.0, 1.0);
    }
    out.jitter_ms = Jitter();
    // 推进窗口基准，开始下一区间。
    window_ext_highest_base_ = ext_highest;
    window_received_base_ = media_packets_received_;
    window_jb_dropped_base_ = jb_dropped_total;
    window_disordered_ = 0;
    return out;
}

}  // namespace xrtc
