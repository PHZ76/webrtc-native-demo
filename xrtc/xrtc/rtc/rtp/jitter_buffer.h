#ifndef XRTC_RTC_RTP_JITTER_BUFFER_H_
#define XRTC_RTC_RTP_JITTER_BUFFER_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "rtc/xrtc_api.h"
#include "rtc/rtp/rtp_packet.h"

namespace xrtc {

/// @brief 组帧成功回调；data 仅在回调期间有效。
using JitterFrameReadyFn = std::function<void(const std::uint8_t* data,
                                               std::uint32_t size,
                                               std::uint32_t rtp_timestamp,
                                               bool is_keyframe)>;

/// @brief 帧因超出延迟窗口被丢弃时的回调。
using JitterFrameDroppedFn = std::function<void(std::uint16_t first_seq,
                                                 std::uint16_t last_seq,
                                                 std::uint32_t rtp_timestamp)>;

/// @brief 接收侧 RTP 乱序缓冲、组帧、抖动估计与丢包检测的接口。
/// @details 音频由 AudioJitterBuffer、视频由 VideoJitterBuffer 分别实现，
/// 共享的窗口/过期/抖动逻辑在 JitterBufferBase，子类仅保留各自组帧逻辑。
/// 实现不调用解码器；回调在 Push / GetMissingSeqNumbers 的调用线程、内部
/// 锁释放后同步触发，回调内可安全重入本类任何方法；就绪回调载荷不应在
/// 返回后保存。
class JitterBuffer {
 public:
    virtual ~JitterBuffer() = default;

    virtual void SetOnFrameReady(JitterFrameReadyFn fn) = 0;
    virtual void SetOnFrameDropped(JitterFrameDroppedFn fn) = 0;

    /// @brief 接管一个完整 RTP 包并尝试组帧。
    /// @return 序号重复或数据已过期时返回 false。
    virtual bool Push(std::shared_ptr<RtpPacket> packet) = 0;

    /// @brief 输出当前序号窗口中的缺失序号。
    virtual void GetMissingSeqNumbers(std::uint16_t* out_seqs,
                                      std::uint32_t max_count,
                                      std::uint32_t* out_count) = 0;

    /// @brief 返回 RFC 3550 A.8 抖动估计，单位为 RTP 时钟 tick。
    virtual double Jitter() const = 0;

    /// @brief 缓冲窗口上限（毫秒）；NACK 的 deadline 不应超出它。
    virtual std::uint64_t MaxLatencyMs() const = 0;
};

/// @brief 音频/视频抖动缓冲共享的序号窗口、过期清理、抖动估计与丢包检测基类。
/// @details 构造时传入已归一化的 clock_rate、max_latency_ms 与日志标签；
/// 子类仅需实现 DrainFrames() 完成各自的组帧/出帧。
class JitterBufferBase : public JitterBuffer {
 public:
    JitterBufferBase(std::uint32_t clock_rate,
                     std::uint64_t max_latency_ms,
                     const char* log_tag);
    ~JitterBufferBase() override = default;

    JitterBufferBase(const JitterBufferBase&) = delete;
    JitterBufferBase& operator=(const JitterBufferBase&) = delete;

    void SetOnFrameReady(JitterFrameReadyFn fn) override;
    void SetOnFrameDropped(JitterFrameDroppedFn fn) override;

    bool Push(std::shared_ptr<RtpPacket> packet) override;
    void GetMissingSeqNumbers(std::uint16_t* out_seqs,
                              std::uint32_t max_count,
                              std::uint32_t* out_count) override;
    double Jitter() const override;
    std::uint64_t MaxLatencyMs() const override { return max_latency_ms_; }

 protected:
    // Push 完成入窗与过期清理后调用（持有 mu_）；子类实现各自的组帧逻辑。
    virtual void DrainFrames() = 0;

    // ResetWindow 时子类复位自身状态（如视频的续扫位置）。
    virtual void OnWindowReset() {}

    // 窗口守卫：seq 大幅跳变（发送端重启/SSRC 重用/坏包）时清空窗口；
    // 调用方须持有 mu_。
    void ResetWindow();

    // 更新抖动估计（RFC 3550 §A.8）。
    void UpdateJitter(std::uint32_t rtp_timestamp);

    // 按 max_latency 丢弃滞留过久的旧包。
    void ExpireOldPackets();

    // 丢弃 [first_seq, last_seq] 范围的包（含 last_seq）；事件入队，
    // 由 FlushCallbacks 在锁外触发 OnFrameDropped。
    void DropRange(std::uint16_t first_seq,
                   std::uint16_t last_seq,
                   std::uint32_t rtp_timestamp);

    // 就绪/丢弃事件队列项：回调在锁外派发（见 FlushCallbacks），事件
    // 自带数据所有权，保证派发期间载荷有效。
    struct PendingEvent {
        bool is_ready = false;
        std::vector<std::uint8_t> frame;      // 视频：拼装后的 Annex-B 帧
        std::shared_ptr<RtpPacket> packet;    // 音频：直接引用原包
        bool is_keyframe = false;
        std::uint32_t rtp_ts = 0;
        std::uint16_t first_seq = 0;
        std::uint16_t last_seq = 0;
    };

    std::uint32_t  clock_rate_;
    std::uint64_t  max_latency_ms_ = 0;

    // RTP 序列号 → 完整 RTP 包。
    std::unordered_map<std::uint16_t, std::shared_ptr<RtpPacket>> packets_;

    bool          started_ = false;
    std::uint16_t head_seq_ = 0;          // 下一帧的起始 seq（含）。
    std::uint16_t tail_seq_ = 0;          // 最近一次入队的最大 seq（含）。
    std::uint64_t head_arrival_ms_ = 0;

    JitterFrameReadyFn   on_ready_;
    JitterFrameDroppedFn on_dropped_;

    std::vector<PendingEvent> pending_events_;  // 持有 mu_ 访问

    mutable std::mutex mu_;

 private:
    // Push 的锁内实现（窗口守卫 + 入窗 + 过期清理 + 组帧）。
    bool PushLocked(std::shared_ptr<RtpPacket> packet);

    // 将积压的就绪/丢弃事件在锁外派发给回调；公开方法在释放 mu_ 后调用。
    void FlushCallbacks();

    // 抖动估计状态。
    bool          have_last_arrival_ = false;
    std::uint32_t last_rtp_timestamp_ = 0;
    std::uint64_t last_arrival_ms_ = 0;
    double        jitter_ = 0.0;

    const char* log_tag_;  // "audio" / "video"，仅用于日志区分。
};

/// @brief 按媒体类型创建抖动缓冲；max_latency_ms 为 0 时用各自默认
/// （音频 200ms，视频 1s）。
std::unique_ptr<JitterBuffer> CreateJitterBuffer(MediaTrackKind kind,
                                                 std::uint32_t clock_rate,
                                                 std::uint64_t max_latency_ms);

}  // namespace xrtc

#endif  // XRTC_RTC_RTP_JITTER_BUFFER_H_
