// VideoJitterBuffer 实现。
//
// 组帧：从 head_seq 向前扫描连续 seq 的同 timestamp 包；遇 marker bit=1 即帧
// 结束（timestamp 跳变兜底），凑齐后交 H264Depayloader 输出 Annex-B。
//
// 未补齐的窗口超过延迟上限会被主动丢弃，既避免无限等待，也将可请求
// 的丢失序号暴露给接收侧 NACK 策略。

#include "rtc/rtp/video_jitter_buffer.h"

#include <vector>

#include "net/logger.h"
#include "net/time_utils.h"
#include "rtc/rtp/h264_depayloader.h"
#include "rtc/rtp/h264_payloader.h"

namespace xrtc {

namespace {

constexpr std::uint64_t kDefaultVideoJitterBufferLatencyMs = 1'000;  // 1s

// 解析 FU-A/FU-B 分片头；非 FU 包或 payload 过短返回 false。
// 输出 S（首分片）/ E（尾分片）位（RFC 6184 §5.8）。
bool ParseFuBits(const RtpPacket& pkt, bool* s_bit, bool* e_bit) {
    const std::uint8_t* p = pkt.Payload();
    const std::uint32_t n = pkt.PayloadLength();
    if (p == nullptr || n < kFuAHeaderSize) return false;
    const std::uint8_t nal_type = p[0] & 0x1Fu;
    if (nal_type != kFuAIndicator && nal_type != kFuBIndicator) return false;
    *s_bit = (p[1] & 0x80u) != 0;
    *e_bit = (p[1] & 0x40u) != 0;
    return true;
}

}  // namespace

VideoJitterBuffer::VideoJitterBuffer(std::uint32_t clock_rate,
                                     std::uint64_t max_latency_ms)
    : JitterBufferBase(clock_rate == 0 ? 90000u : clock_rate,
                       max_latency_ms == 0 ? kDefaultVideoJitterBufferLatencyMs
                                           : max_latency_ms,
                       "video") {}

void VideoJitterBuffer::MaybeLogStats() {
    const std::uint64_t now = NowUptimeMs();
    if (stat_window_start_ms_ == 0) {
        stat_window_start_ms_ = now;
        return;
    }
    const std::uint64_t elapsed = now - stat_window_start_ms_;
    if (elapsed < 1000) {
        return;
    }
    // 卡在洞口时每包都会进 DrainFrames，统计行照常输出（0 帧即是信号）。
    XRTC_LOGI("video jb stats: +%llu frames (%.1f/s) +%llu dropped +%llu holes +%llu bytes buffered=%zu last_ts=%u",
              static_cast<unsigned long long>(stat_frames_),
              stat_frames_ * 1000.0 / static_cast<double>(elapsed),
              static_cast<unsigned long long>(stat_dropped_),
              static_cast<unsigned long long>(stat_holes_),
              static_cast<unsigned long long>(stat_bytes_),
              packets_.size(),
              stat_has_ts_ ? stat_last_ts_ : 0u);
    stat_frames_ = 0;
    stat_dropped_ = 0;
    stat_holes_ = 0;
    stat_bytes_ = 0;
    stat_window_start_ms_ = now;
}

void VideoJitterBuffer::DrainFrames() {
    MaybeLogStats();
    while (started_ && !packets_.empty()) {
        auto first_it = packets_.find(head_seq_);
        if (first_it == packets_.end()) {
            return;
        }
        // 纯 padding 包（GCC 探测等）：只作序号占位，不参与组帧。
        if (first_it->second->PayloadLength() == 0) {
            packets_.erase(first_it);
            head_seq_ = static_cast<std::uint16_t>(head_seq_ + 1);
            head_arrival_ms_ = NowUptimeMs();
            continue;
        }
        const std::uint32_t frame_ts = first_it->second->Header().timestamp;

        // 扫描连续 seq 的同 timestamp 包，直到 marker bit 或 timestamp 变化。
        // 同时做 FU-A 完整性校验（RFC 6184 §5.8）：
        //  - 帧的第一个有效包若是 FU 且 S=0，说明首分片已不可恢复（head 跳过
        //    缺口或流从中间开始），整帧废弃；
        //  - 帧结束时仍有未闭合的 FU（S=1 后没有配对的 E），说明尾分片丢失。
        std::vector<std::shared_ptr<RtpPacket>>& frame_pkts = frame_pkts_;
        frame_pkts.clear();
        bool got_marker = false;
        bool saw_payload = false;   // 是否已遇到帧内第一个有效包
        bool head_lost = false;     // 首分片缺失，帧不可恢复
        bool fu_open = false;       // 存在未闭合的 FU-A 分片序列
        // 限制扫描上限以避免极端情况死循环；8192 覆盖 4K 单帧分片数
        // （约 4MB / 1200B ≈ 3.5k 片）。
        // 快速路径：head 未变且上次卡住的洞仍未填上 → 直接返回。
        // 每包到达都重复扫描整帧（4K 单帧数千分片）是 O(n²)，这里压成 O(1)；
        // 洞被填上后走完整扫描，一次组出整帧。
        if (resume_valid_ && resume_head_ == head_seq_ &&
            packets_.find(resume_seq_) == packets_.end()) {
            return;
        }
        std::uint16_t scan = head_seq_;
        for (int i = 0; i < 8192; ++i) {
            auto it = packets_.find(scan);
            if (it == packets_.end()) {
                // 记住洞的位置；head 推进（出帧/丢帧/过期）后自动失效。
                // 逐洞日志会刷盘阻塞 I/O 线程、加剧收包溢出，洞数只并入
                // 每秒统计（见 MaybeLogStats）。
                if (!resume_valid_ || resume_seq_ != scan ||
                    resume_head_ != head_seq_) {
                    ++stat_holes_;
                }
                resume_valid_ = true;
                resume_seq_ = scan;
                resume_head_ = head_seq_;
                return;  // 中间有空洞，等待重传或更多到达。
            }
            const RtpPacket& pkt = *it->second;
            if (pkt.PayloadLength() == 0) {
                // padding 包跳过；不以其 timestamp 判定帧边界。
                scan = static_cast<std::uint16_t>(scan + 1);
                continue;
            }
            if (pkt.Header().timestamp != frame_ts) {
                // 进入下一帧；上一帧未带 marker 但 timestamp 变化也算结束。
                got_marker = true;
                scan = static_cast<std::uint16_t>(scan - 1);  // 回退一格作为 last_seq
                break;
            }
            bool s_bit = false, e_bit = false;
            if (ParseFuBits(pkt, &s_bit, &e_bit)) {
                if (s_bit) {
                    if (fu_open) {
                        head_lost = true;  // 前一 FU 缺少尾分片 E=1
                    }
                    fu_open = !e_bit;
                } else {
                    if (!fu_open) {
                        head_lost = true;  // 当前 FU 缺少首分片 S=1（即使前面已有 SPS/PPS）
                    } else if (e_bit) {
                        fu_open = false;
                    }
                }
            } else if (fu_open) {
                head_lost = true;  // 未闭合的 FU 后紧跟非分片 NAL，尾分片丢失
            }
            saw_payload = true;
            frame_pkts.push_back(it->second);
            // H.264：marker bit=1 即帧结束。FU-A end 通常也置 marker。
            if (pkt.Header().marker) {
                got_marker = true;
                break;
            }
            scan = static_cast<std::uint16_t>(scan + 1);
        }

        if (!got_marker) {
            return;  // 未拿到完整一帧。
        }

        const std::uint16_t last_seq = static_cast<std::uint16_t>(scan);
        if (head_lost || fu_open) {
            // 帧不完整：留到超时只会输出残帧，直接丢弃并上报，
            // 让接收侧尽快走到下一帧（通常等下一个 keyframe）。
            XRTC_LOGD("video jitter: drop incomplete frame ts=%u seq=[%u,%u] %s",
                      frame_ts, head_seq_, last_seq,
                      head_lost ? "fu-start lost" : "fu-end lost");
            ++stat_dropped_;
            DropRange(head_seq_, last_seq, frame_ts);
            head_seq_ = static_cast<std::uint16_t>(last_seq + 1);
            head_arrival_ms_ = NowUptimeMs();
            resume_valid_ = false;  // head 已推进，续扫位置失效
            continue;
        }

        // NAL 拼装（Annex-B + 关键帧标记）委托给 depayloader。
        std::vector<std::uint8_t> frame;
        bool is_keyframe = false;
        H264Depayloader::Depayload(frame_pkts, &frame, &is_keyframe);
        XRTC_LOGD("video jb: frame ready ts=%u seq=[%u,%u] pkts=%zu bytes=%zu kf=%d",
                  frame_ts, head_seq_, static_cast<std::uint16_t>(scan),
                  frame_pkts.size(), frame.size(), is_keyframe ? 1 : 0);

        // 移除已组装的包。
        {
            std::uint16_t s = head_seq_;
            while (true) {
                packets_.erase(s);
                if (s == last_seq) break;
                s = static_cast<std::uint16_t>(s + 1);
            }
        }
        head_seq_ = static_cast<std::uint16_t>(last_seq + 1);
        head_arrival_ms_ = NowUptimeMs();
        resume_valid_ = false;  // head 已推进，续扫位置失效

        if (!frame.empty()) {
            ++stat_frames_;
            stat_bytes_ += frame.size();
            stat_last_ts_ = frame_ts;
            stat_has_ts_ = true;
            // 事件入队，由 FlushCallbacks 在锁外派发。
            PendingEvent e;
            e.is_ready = true;
            e.frame = std::move(frame);
            e.rtp_ts = frame_ts;
            e.is_keyframe = is_keyframe;
            pending_events_.push_back(std::move(e));
        }
    }
}

}  // namespace xrtc
