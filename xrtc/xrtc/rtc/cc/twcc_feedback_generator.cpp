// 接收端 TWCC 反馈生成器实现。
//
// 到达时间编码：参考时刻取窗口内首个到达包（64ms 单位、3 字节），之后每个
// 到达包相对前一个到达包取增量，250us 为单位；0..255 编码为 1 字节小增量，
// 其余（含乱序造成的负增量）编码为 2 字节有符号大增量。序号缺口为丢包。
//
// 包格式（draft-holmer-rmcat-transport-wide-cc-extensions-01 §3.1）：
//   RTCP 头（V=2, P, FMT=15, PT=205）+ sender SSRC + media SSRC(=最近收到包的
//   SSRC，对端 RTCPReceiver 按它路由 feedback) + base seq(2) + status count(2)
//   + ref time(3) + fb count(1) + chunk 区 + delta 区 + 4 字节对齐 padding。

#include "rtc/cc/twcc_feedback_generator.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "net/logger.h"
#include "net/time_utils.h"
#include "rtc/rtp/rtp_packet.h"

namespace xrtc {

namespace {

// 诊断开关：XRTC_TWCC_TRACE=1 时打印每条反馈的边界信息（与 rtp_receiver 的
// 逐包追踪配套，供离线重建对端 GCC 视角的到达序列）。
bool TwccTraceEnabled() {
    static const bool enabled = [] {
        const char* v = std::getenv("XRTC_TWCC_TRACE");
        return v != nullptr && v[0] == '1';
    }();
    return enabled;
}

void WriteU16Be(std::uint8_t* p, std::uint16_t v) {
    p[0] = static_cast<std::uint8_t>(v >> 8);
    p[1] = static_cast<std::uint8_t>(v & 0xFF);
}
void WriteU32Be(std::uint8_t* p, std::uint32_t v) {
    p[0] = static_cast<std::uint8_t>(v >> 24);
    p[1] = static_cast<std::uint8_t>((v >> 16) & 0xFF);
    p[2] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
    p[3] = static_cast<std::uint8_t>(v & 0xFF);
}
void WriteU24Be(std::uint8_t* p, std::uint32_t v) {
    p[0] = static_cast<std::uint8_t>((v >> 16) & 0xFF);
    p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<std::uint8_t>(v & 0xFF);
}

// 状态符号：0 = 未收到；1 = 收到、小增量；2 = 收到、大/负增量。
constexpr std::uint8_t kSymbolNotReceived = 0;
constexpr std::uint8_t kSymbolSmallDelta = 1;
constexpr std::uint8_t kSymbolLargeDelta = 2;

void AppendRunLengthChunks(std::vector<std::uint8_t>* out,
                           std::uint8_t symbol,
                           std::uint32_t count) {
    while (count > 0) {
        const std::uint16_t run =
            static_cast<std::uint16_t>(std::min<std::uint32_t>(count, 8191));
        // run length chunk：T=0(1bit) + 符号(2bit) + 长度(13bit)，与
        // 与 draft-holmer-rmcat-transport-wide-cc-extensions-01 保持一致（符号占 bit14-13）。
        std::uint8_t chunk[2];
        WriteU16Be(chunk, static_cast<std::uint16_t>(
            (static_cast<std::uint16_t>(symbol) << 13) | run));
        out->push_back(chunk[0]);
        out->push_back(chunk[1]);
        count -= run;
    }
}

}  // namespace

void TwccFeedbackGenerator::MaybeLogStatsLocked() {
    const std::uint64_t now = NowUptimeMs();
    if (stat_start_ms_ == 0) {
        stat_start_ms_ = now;
        return;
    }
    const std::uint64_t elapsed = now - stat_start_ms_;
    if (elapsed < 1000) {
        return;
    }
    const double avg = stat_packets_ > 0
        ? stat_sum_delta_ms_ / static_cast<double>(stat_packets_) : 0.0;
    XRTC_LOGI("twcc fb stats: +%llu feedbacks +%llu pkts avg_delta=%.2fms max_delta=%.1fms neg=%llu",
              static_cast<unsigned long long>(stat_feedbacks_),
              static_cast<unsigned long long>(stat_packets_),
              avg, stat_max_delta_ms_,
              static_cast<unsigned long long>(stat_neg_));
    stat_feedbacks_ = 0;
    stat_packets_ = 0;
    stat_neg_ = 0;
    stat_max_delta_ms_ = 0.0;
    stat_sum_delta_ms_ = 0.0;
    stat_start_ms_ = now;
}

void TwccFeedbackGenerator::SetPacketSendCallback(PacketSendCallback fn) {
    std::lock_guard<std::mutex> lk(mu_);
    packet_send_callback_ = std::move(fn);
}

void TwccFeedbackGenerator::SetSenderSsrc(std::uint32_t ssrc) {
    std::lock_guard<std::mutex> lk(mu_);
    sender_ssrc_ = ssrc;
}

void TwccFeedbackGenerator::AddPacket(std::uint16_t sequence,
                                      std::uint64_t arrival_us,
                                      std::uint32_t media_ssrc) {
    std::lock_guard<std::mutex> lk(mu_);
    media_ssrc_ = media_ssrc;  // 与 libwebrtc 一致：取最近收到包的 SSRC。
    if (!pending_.empty()) {
        const std::uint16_t jump =
            static_cast<std::uint16_t>(sequence - pending_.back().first);
        if (jump > kMaxSeqJump && jump < 0x8000u) {
            // 前向大跳变：视为源重启，旧缓冲的丢包信息已无意义。
            pending_.clear();
        }
    }
    pending_.emplace_back(sequence, arrival_us);
}

void TwccFeedbackGenerator::MaybeGenerate(std::uint64_t now_ms) {
    std::lock_guard<std::mutex> lk(mu_);
    if (pending_.empty() || !packet_send_callback_) {
        return;
    }
    const bool interval_due =
        !has_feedback_time_ ||
        now_ms - last_feedback_ms_ >= kFeedbackIntervalMs;
    const bool window_full = [&] {
        const std::uint16_t span =
            static_cast<std::uint16_t>(pending_.back().first - pending_.front().first);
        return span + 1 >= kMaxWindow;
    }();
    if (!interval_due && pending_.size() < kFeedbackPacketThreshold &&
        !window_full) {
        return;
    }

    std::vector<std::uint8_t> pkt;
    if (!BuildPacketLocked(&pkt)) {
        return;
    }
    last_feedback_ms_ = now_ms;
    has_feedback_time_ = true;
    if (TwccTraceEnabled()) {
        // 线上字节级核对：转储整条 feedback 包，供离线按规范手工解码比对。
        std::string hex;
        hex.reserve(pkt.size() * 3);
        char tmp[4];
        for (std::uint8_t b : pkt) {
            std::snprintf(tmp, sizeof(tmp), "%02x ", b);
            hex += tmp;
        }
        XRTC_LOGI("twcc fb raw: len=%zu %s", pkt.size(), hex.c_str());
    }
    packet_send_callback_(pkt.data(), static_cast<std::uint32_t>(pkt.size()));
}

bool TwccFeedbackGenerator::BuildPacketLocked(std::vector<std::uint8_t>* out) {
    if (pending_.empty()) {
        return false;
    }
    // 扫描本次可纳入 kMaxWindow 的前缀并取回绕序下的最小序号为 base_seq：
    // 避免首包后紧跟乱序小序号（如 100 后到 99）时 offset 回绕成 65535 提前截断，
    // 进而导致下一包从 99 开始把已报过的 100 误标为 NotReceived。
    std::uint16_t min_seq = pending_.front().first;
    std::uint16_t max_seq = min_seq;
    for (const auto& entry : pending_) {
        const std::uint16_t seq = entry.first;
        if (IsNewerRtpSequenceNumber(min_seq, seq)) {
            const std::uint16_t new_span = static_cast<std::uint16_t>(max_seq - seq);
            if (new_span >= kMaxWindow) {
                break;
            }
            min_seq = seq;
        } else if (IsNewerRtpSequenceNumber(seq, max_seq)) {
            const std::uint16_t new_span = static_cast<std::uint16_t>(seq - min_seq);
            if (new_span >= kMaxWindow) {
                break;
            }
            max_seq = seq;
        }
    }
    const std::uint16_t base_seq = min_seq;

    // 将到达记录映射到 [0, kMaxWindow) 的状态窗口；窗口外条目留待下一条反馈。
    std::vector<std::uint8_t> symbols;
    std::vector<std::pair<std::uint32_t, std::uint64_t>> received;  // (offset, arrival)
    std::size_t consumed = 0;
    for (const auto& entry : pending_) {
        const std::uint16_t offset =
            static_cast<std::uint16_t>(entry.first - base_seq);
        if (offset >= kMaxWindow) {
            break;  // 超出窗口，连同后续条目一起留给下次
        }
        if (offset >= symbols.size()) {
            symbols.resize(offset + 1, kSymbolNotReceived);
        }
        if (symbols[offset] == kSymbolNotReceived) {
            // 暂占位标记该序号已收录，具体 Small/Large 符号按排序后的 delta 决定。
            symbols[offset] = kSymbolSmallDelta;
            received.emplace_back(offset, entry.second);
        }
        ++consumed;  // 重复序号按首个到达时刻计，重复条目直接吞掉
    }
    if (received.empty()) {
        pending_.erase(pending_.begin(), pending_.begin() + consumed);
        return false;
    }
    // TWCC 规范要求 delta 列表严格按状态块中的序号升序排列（乱序包在此体现为负增量）。
    std::sort(received.begin(), received.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    const std::uint32_t status_count =
        static_cast<std::uint32_t>(symbols.size());

    // 计算各到达包的增量并确定符号。
    std::vector<std::int32_t> deltas(received.size());  // 250us 单位
    bool has_large = false;
    {
        // 首包增量必须相对参考时刻（向下取整到 64ms 边界），而不是 0：
        // 否则每批反馈的首包到达时间被随机提前 0~64ms，对端 GCC 的延迟
        // 估计在每个反馈边界都被污染，表现为无丢包却持续误判拥塞。
        // 到达时刻为 µs 精度（对齐 libwebrtc remote_estimator_proxy），
        // delta 按 250us 四舍五入。
        std::uint64_t prev_us = (received.front().second / 64000ULL) * 64000ULL;
        for (std::size_t i = 0; i < received.size(); ++i) {
            const std::int64_t diff_us =
                static_cast<std::int64_t>(received[i].second) -
                static_cast<std::int64_t>(prev_us);
            prev_us = received[i].second;
            const std::int64_t units = (diff_us >= 0)
                ? (diff_us + 125) / 250
                : -((-diff_us + 125) / 250);
            deltas[i] = static_cast<std::int32_t>(
                std::clamp<std::int64_t>(units, -32768, 32767));
            if (deltas[i] < 0 || deltas[i] > 255) {
                symbols[received[i].first] = kSymbolLargeDelta;
                has_large = true;
            } else {
                symbols[received[i].first] = kSymbolSmallDelta;
            }
        }
    }

    // chunk 编码。
    std::vector<std::uint8_t> chunks;
    {
        const bool all_same = std::all_of(
            symbols.begin(), symbols.end(),
            [&](std::uint8_t s) { return s == symbols.front(); });
        if (all_same) {
            AppendRunLengthChunks(&chunks, symbols.front(), status_count);
        } else if (has_large) {
            for (std::uint32_t i = 0; i < status_count; i += 7) {
                std::uint16_t chunk = static_cast<std::uint16_t>(
                    (1u << 15) | (1u << 14));  // T=1, S=1
                for (std::uint32_t j = 0; j < 7; ++j) {
                    const std::uint8_t s =
                        (i + j < status_count) ? symbols[i + j] : 0;
                    chunk |= static_cast<std::uint16_t>(
                        s << ((6 - j) * 2));
                }
                chunks.push_back(static_cast<std::uint8_t>(chunk >> 8));
                chunks.push_back(static_cast<std::uint8_t>(chunk & 0xFF));
            }
        } else {
            for (std::uint32_t i = 0; i < status_count; i += 14) {
                std::uint16_t chunk = static_cast<std::uint16_t>(1u << 15);  // T=1, S=0
                for (std::uint32_t j = 0; j < 14; ++j) {
                    const std::uint8_t s =
                        (i + j < status_count) ? symbols[i + j] : 0;
                    chunk |= static_cast<std::uint16_t>(
                        (s & 1u) << (13 - j));
                }
                chunks.push_back(static_cast<std::uint8_t>(chunk >> 8));
                chunks.push_back(static_cast<std::uint8_t>(chunk & 0xFF));
            }
        }
    }

    // delta 区。
    std::vector<std::uint8_t> delta_bytes;
    for (std::size_t i = 0; i < received.size(); ++i) {
        if (symbols[received[i].first] == kSymbolLargeDelta) {
            delta_bytes.push_back(
                static_cast<std::uint8_t>((deltas[i] >> 8) & 0xFF));
            delta_bytes.push_back(static_cast<std::uint8_t>(deltas[i] & 0xFF));
        } else {
            delta_bytes.push_back(static_cast<std::uint8_t>(deltas[i]));
        }
    }

    // 组包：定长部分 20 字节（RTCP 头 4 + 双 SSRC 8 + feedback 头 8）。
    const std::uint32_t body_len =
        20 + static_cast<std::uint32_t>(chunks.size()) +
        static_cast<std::uint32_t>(delta_bytes.size());
    std::uint32_t pad = (4 - (body_len % 4)) % 4;
    const std::uint32_t total = body_len + pad;
    out->assign(total, 0);
    std::uint8_t* p = out->data();
    p[0] = static_cast<std::uint8_t>((2u << 6) | (pad != 0 ? 0x20u : 0u) | 15u);
    p[1] = 205;  // RTPFB
    WriteU16Be(p + 2, static_cast<std::uint16_t>(total / 4 - 1));
    WriteU32Be(p + 4, sender_ssrc_);
    WriteU32Be(p + 8, media_ssrc_);  // media source SSRC：对端据此路由 feedback
    WriteU16Be(p + 12, base_seq);
    WriteU16Be(p + 14, static_cast<std::uint16_t>(status_count));
    WriteU24Be(p + 16, static_cast<std::uint32_t>(
        (received.front().second / 64000ULL) & 0xFFFFFF));
    p[19] = feedback_count_++;
    std::copy(chunks.begin(), chunks.end(), p + 20);
    std::copy(delta_bytes.begin(), delta_bytes.end(), p + 20 + chunks.size());
    if (pad != 0) {
        out->back() = static_cast<std::uint8_t>(pad);  // RFC 3550 padding count
    }

    pending_.erase(pending_.begin(), pending_.begin() + consumed);

    if (TwccTraceEnabled()) {
        // 反馈边界：Chrome 侧将按 base_ms(=ref*64ms) + 累加 delta 重建到达时刻。
        XRTC_LOGI("twcc fb trace: base_seq=%u status=%u ref_ms=%llu first_delta_ms=%.2f deltas=%zu",
                  static_cast<unsigned>(base_seq), status_count,
                  static_cast<unsigned long long>((received.front().second / 64000ULL) * 64ULL),
                  deltas.empty() ? 0.0 : deltas[0] * 0.25,
                  deltas.size());
    }

    // 诊断：统计我们回报给对端 GCC 的到达增量形态（每秒一行）。
    // 对端 delay-based 估计只看这些 delta；若 max 持续偏大或负增量多，
    // 说明到达打戳/发送节奏有问题，对端会误判拥塞。
    ++stat_feedbacks_;
    stat_packets_ += received.size();
    for (std::size_t i = 0; i < received.size(); ++i) {
        const double ms = deltas[i] * 0.25;
        if (deltas[i] < 0) ++stat_neg_;
        if (ms > stat_max_delta_ms_) stat_max_delta_ms_ = ms;
        stat_sum_delta_ms_ += ms > 0 ? ms : 0.0;
    }
    MaybeLogStatsLocked();
    return true;
}

}  // namespace xrtc
