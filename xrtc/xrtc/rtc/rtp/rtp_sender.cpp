// RTP 发送链实现。
//
// WriteFrame 的时间戳：frame.timestamp 非 0 时按毫秒采集时间戳换算为 RTP
// 时间戳（首帧为原点 + 随机初始偏移 RFC 3550）；为 0 时按 WebRTC 风格内部
// 生成（随机初始偏移 + 本机单调时钟推进，音频按帧时长采样数精确累进）。
// 随后用对应 codec payloader 切分帧，
// 为每个包写入扩展和递增序号。只有下层成功接收的原始 RTP 才通知
// RtpRtxSender 记录，以确保 RTX 不会重传从未离开本端的数据。

#include "rtc/rtp/rtp_sender.h"

#include <algorithm>
#include <array>
#include <cstring>

#include "net/io_buffer.h"
#include "net/logger.h"
#include "net/random_utils.h"
#include "net/time_utils.h"
#include "rtc/nack/rtp_rtx_sender.h"
#include "rtc/rtp/h264_payloader.h"
#include "rtc/rtp/opus_payloader.h"

namespace xrtc {

namespace {

constexpr std::uint32_t kVideoClockRate = 90000;
constexpr std::uint32_t kOpusClockRate  = 48000;
// SRTP_AES_128_CM_HMAC_SHA1_80 加密会在尾部添加 10 字节 auth tag。预留 32 字节余量。

}  // namespace

RtpSender::RtpSender(MediaTrackKind kind)
    : kind_(kind),
      clock_rate_(kind == MediaTrackKind::kVideo ? kVideoClockRate
                                                 : kOpusClockRate) {
    next_sequence_.store(RandomU16());
    next_rtx_sequence_.store(RandomU16());
    // RFC 3550：RTP 时间戳初始值随机，避免跨会话序号/时间戳可预测。
    timestamp_offset_ = RandomU32();
    next_audio_ts_ = timestamp_offset_;
}

RtpSender::~RtpSender() = default;

void RtpSender::SyncRtxConfigLocked() {
    if (rtx_ == nullptr) return;
    RtxConfig config;
    config.rtx_enabled = RtxEnabled();
    config.rtx_ssrc = rtx_ssrc_;
    config.rtx_payload_type = rtx_payload_type_;
    config.twcc_ext_id = twcc_ext_id_;
    config.kind = kind_;
    rtx_->UpdateConfig(config);
}

void RtpSender::SetSendPacketCallback(SendPacketFn send_packet) {
    send_packet_ = std::move(send_packet);
    // 重传器只依赖发送出口，不感知 ICE/DTLS/SRTP 的具体实现。
    // RTX/TWCC 协商参数在装配期（Configure* 之后、本调用之前）已固定，
    // 以快照注入；序号生成回调绑定到本发送流的计数器。
    if (send_packet_ && rtx_ == nullptr) {
        RtxConfig config;
        {
            std::lock_guard<std::mutex> g(mu_);
            config.rtx_enabled = RtxEnabled();
            config.rtx_ssrc = rtx_ssrc_;
            config.rtx_payload_type = rtx_payload_type_;
            config.twcc_ext_id = twcc_ext_id_;
            config.kind = kind_;
        }
        rtx_ = std::make_unique<RtpRtxSender>(
            config, send_packet_,
            [this]() { return NextRtxSequence(); },
            [this]() { return NextTwccSequence(); });
        // RTX 重传同样携带 transport-wide 序号，发送记录须上报拥塞控制。
        rtx_->SetOnPacketSent(
            [this](std::uint16_t twcc_seq, std::uint32_t bytes) {
                if (on_twcc_packet_sent_) {
                    on_twcc_packet_sent_(twcc_seq, bytes);
                }
            });
    }
}

std::uint32_t RtpSender::HandleNack(const std::vector<std::uint16_t>& nack_seqs) {
    if (paused_.load()) return 0;  // 砍层静默：不重传已停的层
    return rtx_ != nullptr
        ? rtx_->HandleNack(nack_seqs)
        : 0;
}

void RtpSender::SetNackBitrate(std::uint64_t bps) {
    if (rtx_ != nullptr) {
        rtx_->SetBitrateCap(bps);
    }
}

RtpRtxStats RtpSender::RtxStats() const {
    RtpRtxStats out;
    if (rtx_ != nullptr) {
        out.packets_sent = rtx_->PacketsSent();
        out.cache_misses = rtx_->CacheMisses();
        out.throttled = rtx_->Throttled();
    }
    return out;
}

void RtpSender::Configure(std::uint32_t ssrc,
                          std::uint8_t  payload_type,
                          std::uint32_t clock_rate) {
    std::lock_guard<std::mutex> g(mu_);
    ssrc_ = ssrc;
    payload_type_ = payload_type;
    if (clock_rate != 0) {
        clock_rate_ = clock_rate;
    }
}

void RtpSender::ConfigureHeaderExtensions(std::uint8_t abs_send_time_ext_id,
                                          std::uint8_t twcc_ext_id,
                                          std::uint8_t abs_capture_time_ext_id) {
    std::lock_guard<std::mutex> g(mu_);
    abs_send_time_ext_id_ = abs_send_time_ext_id;
    twcc_ext_id_ = twcc_ext_id;
    abs_capture_time_ext_id_ = abs_capture_time_ext_id;
    SyncRtxConfigLocked();
}

void RtpSender::ConfigureRtx(std::uint32_t rtx_ssrc,
                             std::uint8_t rtx_payload_type) {
    std::lock_guard<std::mutex> g(mu_);
    rtx_ssrc_ = rtx_ssrc;
    rtx_payload_type_ = rtx_payload_type;
    SyncRtxConfigLocked();
}

std::uint16_t RtpSender::NextTwccSequence() {
    if (twcc_sequence_allocator_ != nullptr) {
        return twcc_sequence_allocator_->Next();
    }
    return next_twcc_sequence_.fetch_add(1);
}

std::uint16_t RtpSender::NextRtxSequence() {
    return next_rtx_sequence_.fetch_add(1);
}

std::uint32_t RtpSender::NextMediaTimestamp(const Frame& frame) {
    // 外部采集时间戳（毫秒）优先：调用方显式给出时，库内按协商时钟速率
    // 换算为 RTP 时间戳（首帧为原点 + RFC3550 随机初始偏移）。调用方须
    // 保证 timestamp 单调非递减；回退（小于原点）时钳制为原点，避免回绕。
    if (frame.timestamp != 0) {
        if (!ext_ts_inited_) {
            ext_ts_origin_ms_ = frame.timestamp;
            ext_ts_inited_ = true;
        }
        const std::uint64_t delta_ms =
            frame.timestamp > ext_ts_origin_ms_
                ? frame.timestamp - ext_ts_origin_ms_
                : 0;
        return timestamp_offset_ + static_cast<std::uint32_t>(
            (delta_ms * static_cast<std::uint64_t>(clock_rate_)) / 1000ULL);
    }
    // 内部 WebRTC 风格时间轴：与对端墙钟无关的随机偏移起点。
    if (kind_ == MediaTrackKind::kAudio && frame.duration != 0) {
        // 音频按采样数精确累进（对应 WebRTC AudioFrame 语义）：喂帧突发
        // 或抖动不会污染接收端按 RTP 时间戳排布的播放间隔。
        const std::uint32_t ts = next_audio_ts_;
        next_audio_ts_ += static_cast<std::uint32_t>(
            (frame.duration * static_cast<std::uint64_t>(clock_rate_)) / 1000ULL);
        return ts;
    }
    // 视频（或时长未知的音频）：以首帧为原点的本机单调时钟。
    const std::uint64_t now = NowUptimeUs();
    if (!ts_origin_inited_) {
        ts_origin_us_ = now;
        ts_origin_inited_ = true;
    }
    return timestamp_offset_ + static_cast<std::uint32_t>(
        ((now - ts_origin_us_) * static_cast<std::uint64_t>(clock_rate_)) /
        1'000'000ULL);
}

std::uint32_t RtpSender::RtpTimestampNow() const {
    const std::uint32_t last_ts = last_rtp_timestamp_.load();
    const std::uint64_t last_uptime = last_ts_uptime_ms_.load();
    if (last_uptime == 0) {
        return last_ts;  // 尚未发出媒体包
    }
    // 外推增量用开机单调时钟：媒体时间轴不回退，SR 的 RTP 时间戳也不能回退。
    const std::uint64_t now = NowUptimeMs();
    const std::uint64_t delta = now > last_uptime ? now - last_uptime : 0;
    return last_ts + static_cast<std::uint32_t>(
        (delta * static_cast<std::uint64_t>(clock_rate_)) / 1000ULL);
}

bool RtpSender::WriteFrame(const Frame& frame) {
    if (frame.data == nullptr || frame.size == 0) {
        return false;
    }
    if (paused_.load()) {
        return false;  // simulcast 砍层静默：帧由应用侧同步停编码
    }
    // 一个 sender 的 RTP sequence 必须严格递增。整帧持锁可避免多个应用线程
    // 并发 WriteFrame 时子包序列交叉；同时保证重传 deque 的排序前提成立。
    std::lock_guard<std::mutex> sender_lock(mu_);
    if (ssrc_ == 0 || !send_packet_) {
        return false;
    }
    // 整帧突发发送计时起点：覆盖打包 + 每包 SRTP/拷贝/sendto 的全部耗时，
    // 即调用方（编码）线程被阻塞的时长。
    const std::uint64_t t0_us = NowUptimeUs();
    const std::uint32_t ts = NextMediaTimestamp(frame);

    std::uint32_t payload_total = 0;
    std::uint32_t sub_count = 0;
    if (kind_ == MediaTrackKind::kVideo) {
        if (!CreatePayloadForH264(mtu_, frame.data, frame.size, nullptr,
                                  &payload_total, nullptr, &sub_count)) {
            XRTC_LOGW("rtp_sender: h264 size calc failed");
            return false;
        }
    } else {
        if (!CreatePayloadForOpus(mtu_, frame.data, frame.size, nullptr,
                                  &payload_total, nullptr, &sub_count)) {
            return false;
        }
    }
    if (payload_total == 0 || sub_count == 0) {
        return false;
    }

    payload_buf_.resize(payload_total);
    sub_lens_buf_.resize(sub_count);
    std::uint32_t actual_total = payload_total;
    std::uint32_t actual_count = sub_count;
    if (kind_ == MediaTrackKind::kVideo) {
        if (!CreatePayloadForH264(mtu_, frame.data, frame.size,
                                  payload_buf_.data(), &actual_total,
                                  sub_lens_buf_.data(), &actual_count)) {
            return false;
        }
    } else {
        if (!CreatePayloadForOpus(mtu_, frame.data, frame.size,
                                  payload_buf_.data(), &actual_total,
                                  sub_lens_buf_.data(), &actual_count)) {
            return false;
        }
    }

    std::uint16_t seq = next_sequence_.load();
    const std::uint8_t* p = payload_buf_.data();
    bool ok = true;
    bool sent_any = false;
    for (std::uint32_t i = 0; i < actual_count; ++i) {
        const bool is_last = (i + 1 == actual_count);
        if (!SendOnePayload(p, sub_lens_buf_[i], ts, is_last, &seq)) {
            ok = false;
            break;
        }
        sent_any = true;
        p += sub_lens_buf_[i];
    }
    next_sequence_.store(seq);
    if (sent_any) {
        last_rtp_timestamp_.store(ts);
        last_ts_uptime_ms_.store(NowUptimeMs());
    }

    // 发送耗时/失败统计：每 30s 输出一行汇总（avg/max 是本窗口内整帧
    // 阻塞毫秒），嵌入式平台据此可直接读出关键帧突发的真实阻塞时长。
    const std::uint64_t elapsed_us = NowUptimeUs() - t0_us;
    ++stat_frames_;
    if (!ok) ++stat_frame_failures_;
    stat_send_us_total_ += elapsed_us;
    if (elapsed_us > stat_send_us_max_) stat_send_us_max_ = elapsed_us;
    const std::uint64_t now_ms = NowUptimeMs();
    if (stat_win_start_ms_ == 0) stat_win_start_ms_ = now_ms;
    if (now_ms - stat_win_start_ms_ >= 30000 && stat_frames_ > 0) {
        XRTC_LOGI("rtp_sender: tx stats kind=%s frames=%llu frame_fail=%llu "
                  "avg=%.1fms max=%.1fms pkt_fail=%llu",
                  kind_ == MediaTrackKind::kVideo ? "video" : "audio",
                  static_cast<unsigned long long>(stat_frames_),
                  static_cast<unsigned long long>(stat_frame_failures_),
                  static_cast<double>(stat_send_us_total_) / 1000.0 /
                      static_cast<double>(stat_frames_),
                  static_cast<double>(stat_send_us_max_) / 1000.0,
                  static_cast<unsigned long long>(stat_pkt_failures_));
        stat_frames_ = 0;
        stat_frame_failures_ = 0;
        stat_send_us_total_ = 0;
        stat_send_us_max_ = 0;
        stat_pkt_failures_ = 0;
        stat_win_start_ms_ = now_ms;
    }
    return ok;
}

bool RtpSender::SendOnePayload(const std::uint8_t* payload,
                               std::uint32_t length,
                               std::uint32_t timestamp,
                               bool is_marker_last,
                               std::uint16_t* inout_seq) {
    RtpPacket pkt;
    RtpPacketHeader hdr;
    std::array<std::uint8_t, 32> ext{};
    std::uint32_t ext_len = 0;
    std::uint16_t twcc_seq = 0;
    bool has_twcc = false;
    if (twcc_ext_id_ != 0) {
        twcc_seq = NextTwccSequence();
        has_twcc = true;
        ext[ext_len++] = static_cast<std::uint8_t>(((twcc_ext_id_ & 0xFu) << 4) | 1u);
        WriteU16Be(ext.data() + ext_len, twcc_seq);
        ext_len += 2;
    }
    const std::uint64_t wall_ms =
        (abs_send_time_ext_id_ != 0 || abs_capture_time_ext_id_ != 0)
            ? NowWallClockMs()
            : 0;
    if (abs_send_time_ext_id_ != 0) {
        const std::uint32_t abs24 = RtpBuildAbsSendTime24FromMs(wall_ms);
        ext[ext_len++] = static_cast<std::uint8_t>(((abs_send_time_ext_id_ & 0xFu) << 4) | 2u);
        ext[ext_len++] = static_cast<std::uint8_t>((abs24 >> 16) & 0xFFu);
        ext[ext_len++] = static_cast<std::uint8_t>((abs24 >> 8) & 0xFFu);
        ext[ext_len++] = static_cast<std::uint8_t>(abs24 & 0xFFu);
    }
    if (abs_capture_time_ext_id_ != 0) {
        const std::uint64_t ntp64 = WallClockMsToNtp64(wall_ms);
        RtpBedeAppendAbsCaptureTime(ext.data(), &ext_len,
                                    abs_capture_time_ext_id_, ntp64);
    } else {
        while ((ext_len & 3u) != 0u) {
            ext[ext_len++] = 0;
        }
    }

    hdr.version         = 2;
    hdr.padding         = false;
    hdr.extension       = ext_len > 0;
    hdr.csrc_count      = 0;
    hdr.marker          = is_marker_last;
    hdr.payload_type    = payload_type_;
    hdr.sequence_number = *inout_seq;
    hdr.timestamp       = timestamp;
    hdr.ssrc            = ssrc_;
    if (hdr.extension) {
        hdr.extension_profile = kTwccExtProfile;
        hdr.extension_length = ext_len;
        hdr.extension_payload = ext.data();
    }
    if (!pkt.Set(hdr, payload, length)) {
        return false;
    }

    const std::uint32_t need = pkt.SerializedSize();
    std::vector<std::uint8_t> raw(need);
    std::uint32_t actual = need;
    if (!pkt.WriteToBytes(raw.data(), &actual) || actual != need) {
        return false;
    }

    // 发送器只交付明文 RTP；出口负责 SRTP 和网络状态判定。发送失败的包不进入
    // 重传历史，也不推进发送统计。
    if (!send_packet_(raw.data(), need)) {
        ++stat_pkt_failures_;
        return false;
    }
    if (rtx_ != nullptr) {
        // 零拷贝移交 raw 缓冲给 NACK 重传历史，避免 SendOnePayload 与 Store 重复深拷贝。
        auto saved = std::make_shared<RtpPacket>();
        if (saved->TakeRawPacket(std::move(raw))) {
            rtx_->RecordSentPacket(std::move(saved));
        }
    }
    packets_sent_.fetch_add(1);
    octets_sent_.fetch_add(length);
    if (has_twcc && on_twcc_packet_sent_) {
        on_twcc_packet_sent_(twcc_seq, need);
    }
    *inout_seq = static_cast<std::uint16_t>(*inout_seq + 1);
    return true;
}

bool RtpSender::SendProbePadding(std::uint32_t total_bytes) {
    // 与 WriteFrame 共用序号空间，整批持锁保证序号不交叉。
    std::lock_guard<std::mutex> sender_lock(mu_);
    if (ssrc_ == 0 || !send_packet_) {
        return false;
    }

    // 固定开销：12 字节 RTP 头 + 4 字节扩展头 + 4 字节扩展元素 = 20 字节。
    // 标准 RFC 3550 P=1 填充包：末字节记录 padding 长度（1..255），使接收端
    // 剥离填充后有效载荷恒为 0，不会将探测零字节送进音视频解码器。
    // 目标预算超过单包上限（275 字节）时拆分为多个 P=1 包凑齐精确字节数。
    constexpr std::uint32_t kFixedOverhead = 20;
    constexpr std::uint32_t kMinPadPacket = kFixedOverhead + 1u;    // 21B
    constexpr std::uint32_t kMaxPadPacket = kFixedOverhead + 255u;  // 275B

    std::uint32_t remaining = std::max(total_bytes, kMinPadPacket);
    const bool has_twcc = twcc_ext_id_ != 0;
    bool sent_any = false;
    std::array<std::uint8_t, kMaxPadPacket> raw{};

    while (remaining > 0) {
        std::uint32_t pkt_bytes = remaining;
        if (pkt_bytes > kMaxPadPacket) {
            // 若尾包余量不足最小合法包（21B），从当前包匀出差额，使总字节数精确等于预算。
            if (remaining - kMaxPadPacket < kMinPadPacket) {
                pkt_bytes = remaining - kMinPadPacket;
            } else {
                pkt_bytes = kMaxPadPacket;
            }
        } else if (pkt_bytes < kMinPadPacket) {
            pkt_bytes = kMinPadPacket;
        }
        const std::uint8_t pad_len =
            static_cast<std::uint8_t>(pkt_bytes - kFixedOverhead);

        std::uint16_t twcc_seq = 0;
        if (has_twcc) {
            twcc_seq = NextTwccSequence();
        }

        std::memset(raw.data(), 0, pkt_bytes);
        raw[0] = 0xB0;  // V=2, P=1, X=1, CC=0
        raw[1] = static_cast<std::uint8_t>(payload_type_ & 0x7Fu);  // marker=0
        WriteU16Be(raw.data() + 2, next_sequence_.load());
        // 时间戳沿用最近媒体值：探测包无有效媒体载荷，不推进流时间线。
        WriteU32Be(raw.data() + 4, last_rtp_timestamp_.load());
        WriteU32Be(raw.data() + 8, ssrc_);
        WriteU16Be(raw.data() + 12, kTwccExtProfile);  // BEDE one-byte
        WriteU16Be(raw.data() + 14, 1);                // 1 个 32 位字
        if (has_twcc) {
            raw[16] = static_cast<std::uint8_t>(((twcc_ext_id_ & 0xFu) << 4) | 1u);
            WriteU16Be(raw.data() + 17, twcc_seq);
        }
        raw[pkt_bytes - 1] = pad_len;

        if (!send_packet_(raw.data(), pkt_bytes)) {
            break;
        }
        sent_any = true;
        packets_sent_.fetch_add(1);
        if (has_twcc && on_twcc_packet_sent_) {
            on_twcc_packet_sent_(twcc_seq, pkt_bytes);
        }
        next_sequence_.fetch_add(1);
        remaining = (remaining > pkt_bytes) ? (remaining - pkt_bytes) : 0;
    }
    return sent_any;
}

}  // namespace xrtc
