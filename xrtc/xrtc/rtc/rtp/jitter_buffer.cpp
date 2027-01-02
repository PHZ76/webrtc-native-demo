// JitterBufferBase：音频/视频抖动缓冲共享的窗口管理、过期清理、抖动估计
// 与丢包检测；文件末尾是 JitterBuffer 工厂。
//
// 关键算法：
//  1) Push：按 seq 入哈希；首次 push 记录 head/tail；后续 push 推进 tail（环回安全）。
//  2) 抖动估计：RFC 3550 §A.8。
//  3) 过期清理：head 驻留超过 max_latency（真实墙钟）时丢弃并触发
//     OnFrameDropped；head 包永久丢失时跳到缓冲中最早可用序号，缺口报丢帧。
//  4) 出帧/组帧由子类 DrainFrames() 实现（音频一包一帧；视频 marker bit 组帧）。

#include "rtc/rtp/jitter_buffer.h"

#include "net/logger.h"
#include "net/time_utils.h"
#include "rtc/rtp/audio_jitter_buffer.h"
#include "rtc/rtp/video_jitter_buffer.h"

namespace xrtc {

JitterBufferBase::JitterBufferBase(std::uint32_t clock_rate,
                                   std::uint64_t max_latency_ms,
                                   const char* log_tag)
    : clock_rate_(clock_rate),
      max_latency_ms_(max_latency_ms),
      log_tag_(log_tag) {}

void JitterBufferBase::SetOnFrameReady(JitterFrameReadyFn fn) {
    std::lock_guard<std::mutex> lock(mu_);
    on_ready_ = std::move(fn);
}

void JitterBufferBase::SetOnFrameDropped(JitterFrameDroppedFn fn) {
    std::lock_guard<std::mutex> lock(mu_);
    on_dropped_ = std::move(fn);
}

void JitterBufferBase::UpdateJitter(std::uint32_t rtp_timestamp) {
    // 单调时钟：墙钟（NTP 校时）跳变会瞬间产生巨大的假 |D|。
    const std::uint64_t now = NowUptimeMs();
    if (!have_last_arrival_) {
        have_last_arrival_ = true;
        last_rtp_timestamp_ = rtp_timestamp;
        last_arrival_ms_ = now;
        return;
    }
    // arrival 差转换到与 RTP 时间戳相同的时钟。
    const std::int64_t arrival_delta_ticks =
        static_cast<std::int64_t>(((now - last_arrival_ms_) * clock_rate_)
                                  / 1000ULL);
    const std::int64_t rtp_delta = static_cast<std::int64_t>(
        static_cast<std::int32_t>(rtp_timestamp - last_rtp_timestamp_));
    const std::int64_t d = arrival_delta_ticks - rtp_delta;
    const double abs_d = d < 0 ? static_cast<double>(-d) : static_cast<double>(d);
    jitter_ += (abs_d - jitter_) / 16.0;

    last_rtp_timestamp_ = rtp_timestamp;
    last_arrival_ms_ = now;
}

namespace {

// 窗口守卫阈值：新包超前 tail 超过该跨度视为发送端重启/坏包（须覆盖 4K
// 单帧分片数，8192 与 DrainFrames 扫描上限一致）。
constexpr std::uint16_t kMaxWindowSpan = 8192;
// seq 落后 head 超过该跨度且缓冲已排空，视为发送端 seq 重启；阈值远大于
// 正常乱序/RTX 迟到的量级，避免误判。
constexpr std::uint16_t kMaxStaleSpan = 1024;

}  // namespace

bool JitterBufferBase::Push(std::shared_ptr<RtpPacket> packet) {
    if (packet == nullptr) return false;
    bool accepted = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        accepted = PushLocked(std::move(packet));
    }
    FlushCallbacks();
    return accepted;
}

bool JitterBufferBase::PushLocked(std::shared_ptr<RtpPacket> packet) {
    const std::uint16_t seq = packet->Header().sequence_number;
    const std::uint32_t ts  = packet->Header().timestamp;
    const std::uint64_t now = NowUptimeMs();

    // 窗口守卫（须在 stale 判定之前）：
    //  - seq 大幅超前 tail：发送端重启/SSRC 重用/坏包，旧窗口整体失效；
    //  - seq 大幅落后 head 且缓冲已排空：发送端 seq 重启变小，旧 head
    //    永远不会被越过，不重置会永久冻结。
    if (started_) {
        if (IsNewerRtpSequenceNumber(seq, tail_seq_) &&
            static_cast<std::uint16_t>(seq - tail_seq_) > kMaxWindowSpan) {
            XRTC_LOGW("%s jitter: seq jump tail=%u seq=%u, reset window",
                      log_tag_, tail_seq_, seq);
            ResetWindow();
        } else if (packets_.empty() &&
                   IsNewerRtpSequenceNumber(head_seq_, seq) &&
                   static_cast<std::uint16_t>(head_seq_ - seq) > kMaxStaleSpan) {
            XRTC_LOGW("%s jitter: seq restart head=%u seq=%u, reset window",
                      log_tag_, head_seq_, seq);
            ResetWindow();
        }
    }

    if (!started_) {
        started_ = true;
        head_seq_ = seq;
        tail_seq_ = seq;
        head_arrival_ms_ = now;
    }

    // 已过期：seq 落在 head 之前。
    if (IsNewerRtpSequenceNumber(head_seq_, seq)) {
        XRTC_LOGD("%s jitter: drop stale seq=%u head=%u", log_tag_, seq, head_seq_);
        return false;
    }

    // 重复。
    if (packets_.find(seq) != packets_.end()) {
        return false;
    }

    // 抖动统计在去重之后：重传副本（同 timestamp 不同到达时刻）和 padding
    // 探测包都会污染估计，不计入。
    if (packet->PayloadLength() > 0) {
        UpdateJitter(ts);
    }

    packets_.emplace(seq, std::move(packet));

    // 推进 tail。
    if (IsNewerRtpSequenceNumber(seq, tail_seq_)) {
        tail_seq_ = seq;
    }

    // 先按时间窗口过期，再尝试出帧。
    ExpireOldPackets();
    DrainFrames();
    return true;
}

void JitterBufferBase::ResetWindow() {
    packets_.clear();
    started_ = false;
    OnWindowReset();
}

void JitterBufferBase::FlushCallbacks() {
    std::vector<PendingEvent> events;
    JitterFrameReadyFn on_ready;
    JitterFrameDroppedFn on_dropped;
    {
        std::lock_guard<std::mutex> lock(mu_);
        events.swap(pending_events_);
        on_ready = on_ready_;
        on_dropped = on_dropped_;
    }
    // 锁外派发：回调可安全重入本类方法。
    for (auto& e : events) {
        if (e.is_ready) {
            if (!on_ready) continue;
            if (e.packet) {
                on_ready(e.packet->Payload(), e.packet->PayloadLength(),
                         e.rtp_ts, e.is_keyframe);
            } else if (!e.frame.empty()) {
                on_ready(e.frame.data(),
                         static_cast<std::uint32_t>(e.frame.size()),
                         e.rtp_ts, e.is_keyframe);
            }
        } else if (on_dropped) {
            on_dropped(e.first_seq, e.last_seq, e.rtp_ts);
        }
    }
}

void JitterBufferBase::ExpireOldPackets() {
    // 以真实驻留时间为准，而不是 RTP 时间戳差。时间戳可暂停、跳变或回绕，
    // 不能用于判断网络中的包是否超时。
    while (started_ && !packets_.empty()) {
        const std::uint64_t now = NowUptimeMs();
        if (head_arrival_ms_ == 0 ||
            now - head_arrival_ms_ <= max_latency_ms_) {
            return;
        }

        // head 包永久丢失时，直接返回会导致后续帧永久阻塞。跳到当前
        // 缓冲中最早的可用序列号，并把缺口报告为丢帧。
        auto it = packets_.find(head_seq_);
        if (it == packets_.end()) {
            std::uint16_t next = head_seq_;
            bool found = false;
            while (next != tail_seq_) {
                next = static_cast<std::uint16_t>(next + 1);
                if (packets_.find(next) != packets_.end()) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                return;
            }
            DropRange(head_seq_, static_cast<std::uint16_t>(next - 1), 0);
            head_seq_ = next;
            head_arrival_ms_ = now;
            continue;
        }
        const std::uint32_t expire_ts = it->second->Header().timestamp;
        DropRange(head_seq_, head_seq_, expire_ts);
        head_seq_ = static_cast<std::uint16_t>(head_seq_ + 1);
        head_arrival_ms_ = now;
    }
}

void JitterBufferBase::DropRange(std::uint16_t first_seq,
                                 std::uint16_t last_seq,
                                 std::uint32_t rtp_timestamp) {
    std::uint16_t seq = first_seq;
    while (true) {
        packets_.erase(seq);
        if (seq == last_seq) break;
        seq = static_cast<std::uint16_t>(seq + 1);
    }
    PendingEvent e;
    e.first_seq = first_seq;
    e.last_seq = last_seq;
    e.rtp_ts = rtp_timestamp;
    pending_events_.push_back(std::move(e));
    XRTC_LOGD("%s jb: drop range seq=[%u,%u] ts=%u", log_tag_, first_seq,
              last_seq, rtp_timestamp);
}

void JitterBufferBase::GetMissingSeqNumbers(std::uint16_t* out_seqs,
                                            std::uint32_t max_count,
                                            std::uint32_t* out_count) {
    if (out_count == nullptr) return;
    *out_count = 0;
    if (out_seqs == nullptr || max_count == 0) return;

    {
        std::lock_guard<std::mutex> lock(mu_);
        ExpireOldPackets();
        if (started_ && head_seq_ != tail_seq_) {
            std::uint16_t seq = head_seq_;
            while (IsNewerRtpSequenceNumber(tail_seq_, seq) &&
                   *out_count < max_count) {
                if (packets_.find(seq) == packets_.end()) {
                    out_seqs[(*out_count)++] = seq;
                }
                seq = static_cast<std::uint16_t>(seq + 1);
            }
        }
    }
    FlushCallbacks();  // Expire 可能产生了丢弃事件
}

double JitterBufferBase::Jitter() const {
    std::lock_guard<std::mutex> lock(mu_);
    return jitter_;
}

std::unique_ptr<JitterBuffer> CreateJitterBuffer(MediaTrackKind kind,
                                                 std::uint32_t clock_rate,
                                                 std::uint64_t max_latency_ms) {
    if (kind == MediaTrackKind::kAudio) {
        return std::make_unique<AudioJitterBuffer>(clock_rate, max_latency_ms);
    }
    return std::make_unique<VideoJitterBuffer>(clock_rate, max_latency_ms);
}

}  // namespace xrtc
