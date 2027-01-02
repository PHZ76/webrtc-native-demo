#ifndef XRTC_RTC_RTP_RTP_RECEIVER_H_
#define XRTC_RTC_RTP_RTP_RECEIVER_H_

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "rtc/xrtc_api.h"
#include "rtc/rtp/jitter_buffer.h"

namespace xrtc {

/// @brief 接收端组帧完成回调。
using RtpReceiverOnFrameFn = std::function<void(const Frame& frame)>;

/// @brief NACK 请求回调，交由上层封装为 RTCP NACK。
using RtpReceiverOnNackFn = std::function<void(std::uint32_t media_ssrc,
                                                const std::uint16_t* seqs,
                                                std::uint32_t count)>;

/// @brief 出站 Receiver Report report block 所需的接收统计快照（RFC 3550 §6.4.1）。
struct RrStats {
    bool initialized = false;          ///< 是否已收到过包；false 时其余字段无意义
    std::uint8_t fraction_lost = 0;    ///< 最近一个 RR 区间的丢包率（1/256 定点）
    std::int32_t cumulative_packets_lost = 0;  ///< expected - received，可为负
    std::uint32_t extended_highest_sequence = 0;  ///< cycles << 16 | max_seq
    std::uint32_t jitter = 0;          ///< RTP 时间戳单位的抖动估计
};

/// @brief 窗口级接收质量统计（QoS 监控用，与 RR 区间解耦）。
/// @details 由 RtpReceiver 在 ICE I/O 线程维护，质量监控定时器在 TimerQueue
///          线程经锁读取；区间基准在每次 TakeWindowStats 时推进。
struct RtpWindowStats {
    bool initialized = false;          ///< 窗口起点前是否已见过包（无样本时丢包率不可信）
    std::uint32_t expected = 0;        ///< 窗口内期望收到的媒体包数（序号空间跨度）
    std::uint32_t received = 0;        ///< 窗口内实际收到的媒体包数（含乱序/重传补齐）
    std::uint32_t disordered = 0;      ///< 窗口内乱序到达的包数
    std::uint64_t jb_dropped = 0;      ///< 窗口内 JitterBuffer 丢弃的包数（含过期帧）
    double loss_ratio = 0.0;           ///< (expected-received)/expected，钳制到 [0,1]
    double jitter_ms = 0.0;            ///< 窗口末抖动估计（毫秒）
};

/// @brief 单 SSRC RTP 接收通道。
/// @details 输入必须是 ICE 已解密的明文 RTP。所有方法应由 ICE I/O 线程调用；
/// JitterBuffer 组帧后同步触发帧回调，NACK 定时扫描由上层周期驱动。
class RtpReceiver {
 public:
    /// @brief 创建接收器，指定远端 SSRC、PT 和 RTP 时钟频率。
    RtpReceiver(MediaTrackKind kind,
                std::uint32_t ssrc,
                std::uint8_t  payload_type,
                std::uint32_t clock_rate);
    ~RtpReceiver() = default;

    RtpReceiver(const RtpReceiver&) = delete;
    RtpReceiver& operator=(const RtpReceiver&) = delete;

    void ConfigureRtx(std::uint32_t rtx_ssrc, std::uint8_t rtx_payload_type) {
        rtx_ssrc_ = rtx_ssrc;
        rtx_payload_type_ = rtx_payload_type;
    }
    void SetOnFrame(RtpReceiverOnFrameFn fn);
    void SetNackRequestHandler(RtpReceiverOnNackFn fn);
    void SetNackEnabled(bool enabled) { nack_enabled_.store(enabled); }
    /// @brief 设置传输层测得 RTT；0 表示未知并使用保守默认值。
    void SetNackRttMs(std::uint32_t rtt_ms) { nack_rtt_ms_.store(rtt_ms); }

    /// @brief 设置本端 SDP 声明的 TWCC 扩展 id；0 表示不解析。
    void SetTwccExtId(std::uint8_t ext_id) { twcc_ext_id_ = ext_id; }
    /// @brief 设置本端 SDP 声明的 abs-send-time 扩展 id；0 表示不解析。
    void SetAbsSendTimeExtId(std::uint8_t ext_id) { abs_send_time_ext_id_ = ext_id; }
    /// @brief 入站包携带 transport-wide 序号时的回调（到达时刻为 uptime µs，
    /// 附带包的媒体 SSRC），供接收端 TWCC 反馈生成器记录。
    void SetOnTwccPacketReceived(
        std::function<void(std::uint16_t sequence, std::uint64_t arrival_us,
                           std::uint32_t media_ssrc)> fn) {
        on_twcc_packet_received_ = std::move(fn);
    }

    /// @brief 接收一条明文 RTP 或 RTX 包。
    /// @param record_twcc 为 false 时跳过 TWCC 到达记录（PC 兜底试探中已由
    ///        其他 receiver 记录过，避免同包重复入反馈）。
    /// @return SSRC/PT 不匹配或解析失败时返回 false；RTX 会恢复为原 RTP。
    bool HandleDecryptedRtpPacket(const std::uint8_t* data, std::uint32_t len,
                                  bool record_twcc = true);

    /// @brief 扫描缺失序号并在满足重试节流条件时触发 NACK 回调。
    void ScanAndRequestNacks();

    std::uint32_t Ssrc()         const { return ssrc_.load(); }
    MediaTrackKind Kind()        const { return kind_; }
    std::uint32_t PacketsReceived() const;
    std::uint32_t BytesReceived()   const;
    double Jitter() const;
    std::uint64_t NackSent() const { return nack_sent_.load(); }

    /// @brief 采集 RR 统计快照；同时推进区间基准供下次计算 fraction lost。
    /// 可由报告线程调用，内部有锁。
    RrStats CollectRrStats();

    /// @brief 采集并重置窗口级接收质量统计（QoS 监控用）。
    /// @details 与 CollectRrStats 的 RR 区间相互独立：本方法维护自己的序号
    /// 基准，可由质量监控定时器以任意周期调用，内部有锁。首次调用时
    /// initialized=false（仅建立基准，不产出丢包率）。
    RtpWindowStats TakeWindowStats();

    /// @brief 会话累计的 JitterBuffer 丢弃包数（线程安全，仅 I/O 线程写）。
    std::uint64_t JitterBufferDroppedTotal() const {
        return jb_dropped_total_.load();
    }

 private:
    // ---- HandleDecryptedRtpPacket 子步骤（均仅 I/O 线程）----
    /// @brief 记录 TWCC 到达（transport 级信息，必须先于媒体 SSRC/PT 过滤）。
    void RecordTwccArrival(const std::uint8_t* data, std::uint32_t len,
                           std::uint32_t pkt_ssrc, std::uint8_t pkt_pt);
    /// @brief SSRC/PT 过滤与学习模式（首包接受任何 SSRC，之后须一致）。
    bool PassSsrcPtFilter(std::uint32_t pkt_ssrc, std::uint8_t pkt_pt,
                          bool is_rtx);
    /// @brief abs-send-time 单向延迟（OWD）统计。
    void RecordOneWayDelay(const std::uint8_t* data, std::uint32_t len);
    /// @brief RTX 包恢复为原 RTP（剥 OSN、还原 PT/SSRC/序号）；失败返回空。
    std::shared_ptr<RtpPacket> RestoreFromRtx(const std::uint8_t* data,
                                              std::uint32_t len);

    void UpdateNackTracker(std::uint64_t now_ms);
    void UpdateSequenceStats(std::uint16_t seq);

    // 收包流水线统计（仅 I/O 线程）：定位包在 socket→jb 之间哪一级丢失；
    // RTX 占比用于区分真丢包（靠重传补洞）与纯乱序（洞自行填上）。
    void MaybeLogRxStats();
    std::uint64_t rxstat_pkts_ = 0;        // 进入本接收器的包（含 RTX）
    std::uint64_t rxstat_rtx_ = 0;         // 其中 RTX 重传包
    std::uint64_t rxstat_pt_reject_ = 0;   // PT/SSRC 不匹配丢弃
    std::uint64_t rxstat_jb_reject_ = 0;   // jb Push 返回 false（重复/过期）
    std::uint64_t rxstat_start_ms_ = 0;
    // 单向延迟 OWD 统计（仅 I/O 线程）：依据对端 abs-send-time 与本地到达时刻之差，
    // 两侧时钟存在恒定偏移没关系，看每秒 min/avg/max 的**趋势**即可——
    // min 持续爬升说明我方收包路径在排队（socket 缓冲积压 / I/O 线程慢）。
    double   stat_owd_sum_ = 0.0;
    double   stat_owd_min_ = 0.0;
    double   stat_owd_max_ = 0.0;
    std::uint32_t stat_owd_n_ = 0;
    MediaTrackKind kind_;
    std::atomic<std::uint32_t> ssrc_;
    std::uint8_t   payload_type_;
    std::uint32_t  rtx_ssrc_ = 0;
    std::uint8_t   rtx_payload_type_ = 0;
    std::uint32_t  clock_rate_;

    // RTP 时间戳 → 流内毫秒换算（上抛 Frame::timestamp 用）：首帧 RTP 时间戳
    // 为原点，用 int32 差处理 32 位回绕。仅 I/O 线程（组帧回调）访问。
    bool rx_ts_inited_ = false;
    std::uint32_t rx_ts_origin_ = 0;

    std::unique_ptr<JitterBuffer> jitter_buffer_;

    RtpReceiverOnFrameFn on_frame_;
    RtpReceiverOnNackFn  on_nack_;
    mutable std::mutex callback_mu_;

    struct NackState { std::uint64_t first_seen_ms = 0; std::uint64_t last_sent_ms = 0; std::uint8_t retries = 0; };
    std::unordered_map<std::uint16_t, NackState> nack_states_;
    std::mutex nack_mu_;
    std::atomic<bool> nack_enabled_{false};
    std::atomic<std::uint32_t> nack_rtt_ms_{100};
    static constexpr std::uint64_t kNackDelayMs = 20;       // 给乱序 20ms
    static constexpr std::uint64_t kNackMinRetryMs = 20;
    // deadline 上限取 jitter buffer 窗口（音频 200ms / 视频 1s），见 cpp。
    static constexpr std::uint64_t kNackMinDeadlineMs = 500;
    static constexpr std::uint8_t kNackMaxRetries = 5;

    std::atomic<std::uint32_t> packets_received_{0};
    std::atomic<std::uint32_t> bytes_received_{0};
    std::atomic<std::uint64_t> nack_sent_{0};

    // TWCC 到达时间反馈：扩展 id 与回调都只在 ICE I/O 线程配置/使用。
    std::uint8_t twcc_ext_id_ = 0;
    std::function<void(std::uint16_t, std::uint64_t, std::uint32_t)> on_twcc_packet_received_;
    // abs-send-time 扩展 id；仅 I/O 线程使用，配合上面的 OWD 统计。
    std::uint8_t abs_send_time_ext_id_ = 0;

    // RR 序列统计（RFC 3550 A.1）；UpdateSequenceStats 在 I/O 线程，
    // CollectRrStats 在报告线程，统一由 stats_mu_ 保护。
    std::mutex stats_mu_;
    bool seq_stats_initialized_ = false;
    std::uint16_t base_seq_ = 0;
    std::uint16_t max_seq_ = 0;
    std::uint32_t cycles_ = 0;
    std::uint32_t media_packets_received_ = 0;
    std::uint32_t interval_expected_base_ = 0;
    std::uint32_t interval_received_base_ = 0;
    static constexpr std::uint16_t kMaxDropout = 3000;
    // 覆盖视频 1s JitterBuffer 窗口内的 NACK/RTX 重传序号跨度，避免重传补包被误判为源重启。
    static constexpr std::uint16_t kMaxMisorder = 1500;

    // 窗口级 QoS 统计（TakeWindowStats 在 TimerQueue 线程读，
    // UpdateSequenceStats / JitterBuffer 丢弃回调在 I/O 线程写，复用 stats_mu_）。
    // 与 RR 区间基准独立维护，互不干扰。
    bool window_initialized_ = false;
    std::uint32_t window_ext_highest_base_ = 0;  // 窗口起点的扩展最高序号
    std::uint32_t window_received_base_ = 0;     // 窗口起点的累计媒体收包数
    std::uint32_t window_disordered_ = 0;        // 窗口内乱序包计数（采集时清零）
    std::uint64_t window_jb_dropped_base_ = 0;   // 窗口起点的 JB 累计丢弃数
    // JitterBuffer 丢弃累计：I/O 线程在 on_dropped 回调写，监控线程读。
    std::atomic<std::uint64_t> jb_dropped_total_{0};
};

}  // namespace xrtc

#endif  // XRTC_RTC_RTP_RTP_RECEIVER_H_
