#ifndef XRTC_RTC_RTP_RTP_SENDER_H_
#define XRTC_RTC_RTP_RTP_SENDER_H_

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "rtc/cc/twcc_sequence_allocator.h"
#include "rtc/xrtc_api.h"
#include "rtc/rtp/rtp_packet.h"

namespace xrtc {

class RtpRtxSender;

/// @brief NACK 重传器的统计快照；未创建重传器时全为 0。
struct RtpRtxStats {
    std::uint64_t packets_sent = 0;
    std::uint64_t cache_misses = 0;
    std::uint64_t throttled = 0;
};

/// @brief 将已编码音视频帧封装为 RTP 并交给注入的传输出口。
/// @details 视频使用 H.264 Single NALU/FU-A，音频使用 Opus 单帧。NACK/RTX 的
/// 历史缓存由 RtpRtxSender 管理；SRTP 加密由传输出口所在的网络边界完成。
class RtpSender {
 public:
    /// @brief 明文 RTP/RTX 的传输出口。
    /// @return 数据已被下层接收时为 true；出口负责 SRTP 保护及实际发送。
    using SendPacketFn =
        std::function<bool(const std::uint8_t* data, std::uint32_t len)>;
    explicit RtpSender(MediaTrackKind kind);
    ~RtpSender();

    RtpSender(const RtpSender&) = delete;
    RtpSender& operator=(const RtpSender&) = delete;

    /// @brief 设置协商后的 SSRC、payload type 与 RTP 时钟频率。
    void Configure(std::uint32_t ssrc,
                   std::uint8_t  payload_type,
                   std::uint32_t clock_rate);

    /// @brief 设置明文 RTP/RTX 的发送回调。
    /// @pre 必须在 WriteFrame 前调用。
    void SetSendPacketCallback(SendPacketFn send_packet);
    void ConfigureHeaderExtensions(std::uint8_t abs_send_time_ext_id,
                                   std::uint8_t twcc_ext_id,
                                   std::uint8_t abs_capture_time_ext_id);
    void ConfigureRtx(std::uint32_t rtx_ssrc, std::uint8_t rtx_payload_type);
    void SetOnTwccPacketSent(
        std::function<void(std::uint16_t sequence, std::uint32_t bytes)> fn) {
        on_twcc_packet_sent_ = std::move(fn);
    }
    /// @brief 注入会话级共享的 transport-wide 序号分配器（GCC 要求所有流
    /// 共享同一序号空间）；未注入时回退到本发送流私有的计数器。
    void SetTwccSequenceAllocator(
        std::shared_ptr<TwccSequenceAllocator> allocator) {
        twcc_sequence_allocator_ = std::move(allocator);
    }

    /// @brief 发送一帧已编码媒体数据。
    /// @details 时间戳：frame.timestamp 非 0 时按毫秒采集时间戳内部换算为 RTP
    /// 时间戳（首帧为原点 + 随机初始偏移）；为 0 时内部按 WebRTC 风格生成
    /// （随机初始偏移 + 本机单调时钟推进；音频按帧时长采样数精确累进）。
    /// @return 配置不完整、打包失败或下层传输出口拒绝数据时返回 false。
    bool WriteFrame(const Frame& frame);

    /// @brief 发送 RFC 3550 P=1 纯填充探测包（GCC 带宽探测用）。
    /// @details 复用本流的 SSRC/PT/序号/时间戳，置 RTP padding 位（P=1）使得
    /// 接收端剥离填充后有效载荷长度为 0，不污染解码器；单包最多携带 255 字节
    /// padding，目标字节数超过单包上限时自动拆分为多个 P=1 包凑齐预算。
    /// @param total_bytes 目标总发送字节数。
    /// @return 至少成功发出一个探测包时为 true。
    bool SendProbePadding(std::uint32_t total_bytes);

    std::uint32_t Ssrc() const { return ssrc_; }
    std::uint8_t  PayloadType() const { return payload_type_; }
    std::uint32_t RtxSsrc() const { return rtx_ssrc_; }
    std::uint8_t  RtxPayloadType() const { return rtx_payload_type_; }
    bool RtxEnabled() const { return rtx_ssrc_ != 0 && rtx_payload_type_ != 0; }
    MediaTrackKind Kind() const { return kind_; }
    std::uint32_t LastRtpTimestamp() const { return last_rtp_timestamp_.load(); }
    /// @brief 按墙钟外推当前时刻的 RTP 时间戳（RTCP SR 用）。
    /// @details SR 的 NTP 与 RTP 时间戳必须对应同一时刻；直接用最近媒体
    /// 包的时间戳会在发 SR 间隔内落后媒体时钟。
    std::uint32_t RtpTimestampNow() const;
    std::uint32_t PacketsSent() const { return packets_sent_.load(); }
    std::uint32_t OctetsSent() const { return octets_sent_.load(); }

    std::uint8_t TwccExtId() const { return twcc_ext_id_; }
    std::uint16_t NextTwccSequence();
    std::uint16_t NextRtxSequence();

    /// @brief 处理远端对本发送流的 NACK；返回实际重发数。
    /// @details 窄接口：内部转发给本流专属的 RtpRtxSender，未创建时返回 0。
    std::uint32_t HandleNack(const std::vector<std::uint16_t>& nack_seqs);
    /// @brief 静默/恢复本发送流（simulcast 砍层用）。
    /// @details 暂停期间 WriteFrame 丢弃帧（返回 false）、HandleNack 不重传；
    /// 恢复后序号连续（不重置），接收端靠 score 超时感知层死亡/复活。
    void SetPaused(bool paused) { paused_.store(paused); }
    bool IsPaused() const { return paused_.load(); }
    /// @brief 运行时调整重传令牌桶速率上限（bps）；未创建重传器时忽略。
    void SetNackBitrate(std::uint64_t bps);
    /// @brief 返回本发送流重传器的统计快照；未创建时全为 0。
    RtpRtxStats RtxStats() const;

 private:
    void SyncRtxConfigLocked();
    // 生成本帧的 RTP 时间戳（仅在 WriteFrame 持锁内调用）。
    std::uint32_t NextMediaTimestamp(const Frame& frame);
    bool SendOnePayload(const std::uint8_t* payload,
                        std::uint32_t length,
                        std::uint32_t timestamp,
                        bool is_marker_last,
                        std::uint16_t* inout_seq);

    MediaTrackKind kind_;
    std::uint32_t ssrc_ = 0;
    std::uint8_t  payload_type_ = 0;
    std::uint32_t rtx_ssrc_ = 0;
    std::uint8_t  rtx_payload_type_ = 0;
    std::uint32_t clock_rate_ = 90000;
    std::uint32_t mtu_ = 1200;
    std::uint8_t abs_send_time_ext_id_ = 2;
    std::uint8_t twcc_ext_id_ = 3;
    std::uint8_t abs_capture_time_ext_id_ = 4;
    std::atomic<std::uint16_t> next_twcc_sequence_{0};
    std::shared_ptr<TwccSequenceAllocator> twcc_sequence_allocator_;
    std::atomic<std::uint32_t> last_rtp_timestamp_{0};
    // last_rtp_timestamp_ 对应的开机单调毫秒（RTCP SR 外推基准；0 = 未发媒体）。
    // 不用墙钟：NTP 校时/手动调时会让墙钟回退，污染外推结果。
    std::atomic<std::uint64_t> last_ts_uptime_ms_{0};
    std::atomic<std::uint32_t> packets_sent_{0};
    std::atomic<std::uint32_t> octets_sent_{0};

    std::atomic<std::uint16_t> next_sequence_{0};
    std::atomic<std::uint16_t> next_rtx_sequence_{0};
    // 内部 RTP 时间轴：随机初始偏移（RFC 3550），视频按单调时钟推进，
    // 音频按帧时长采样数精确累进。仅 WriteFrame 持锁内访问。
    std::uint32_t timestamp_offset_ = 0;
    std::uint32_t next_audio_ts_ = 0;
    std::uint64_t ts_origin_us_ = 0;
    bool ts_origin_inited_ = false;
    // 外部毫秒时间戳 → RTP 换算：frame.timestamp 非 0 时启用，首帧为时间轴
    // 原点，叠加 timestamp_offset_ 随机偏移。仅 WriteFrame 持锁内访问。
    bool ext_ts_inited_ = false;
    std::uint64_t ext_ts_origin_ms_ = 0;
    // simulcast 砍层静默：为 true 时 WriteFrame 丢帧、HandleNack 不重传。
    std::atomic<bool> paused_{false};

    SendPacketFn send_packet_;

    // WriteFrame 整帧突发发送统计（仅 WriteFrame 持锁内访问）：
    // 验证嵌入式平台上整帧发送对调用（编码）线程的阻塞时长与本地失败率。
    // 每 5s 汇总一条日志后清零窗口。
    std::uint64_t stat_win_start_ms_ = 0;
    std::uint64_t stat_frames_ = 0;
    std::uint64_t stat_frame_failures_ = 0;
    std::uint64_t stat_send_us_total_ = 0;
    std::uint64_t stat_send_us_max_ = 0;
    std::uint64_t stat_pkt_failures_ = 0;

    // NACK 重传器（RTX 发送）：本发送流专属，设置发送回调时创建。
    std::unique_ptr<RtpRtxSender> rtx_;
    // WriteFrame 复用的打包缓冲（仅 WriteFrame 持锁内访问），避免每帧反复分配大内存。
    std::vector<std::uint8_t> payload_buf_;
    std::vector<std::uint32_t> sub_lens_buf_;
    mutable std::mutex mu_;
    std::function<void(std::uint16_t sequence, std::uint32_t bytes)>
        on_twcc_packet_sent_;
};

}  // namespace xrtc

#endif  // XRTC_RTC_RTP_RTP_SENDER_H_
