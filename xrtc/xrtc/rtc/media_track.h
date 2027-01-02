#ifndef XRTC_RTC_MEDIA_TRACK_H_
#define XRTC_RTC_MEDIA_TRACK_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "rtc/xrtc_api.h"

namespace xrtc {

class RtpSender;

/// @brief MediaTrack 的内部实现。
/// @details 本地轨将帧转交给已绑定 RtpSender；远端轨由 RtpReceiver 通过
/// DeliverFrame 交付。所有状态访问均由内部互斥锁保护。
class MediaTrackImpl final : public MediaTrack {
 public:
    /// @brief 创建本地轨；绑定发送引擎前 WriteFrame 返回 false。
    static std::shared_ptr<MediaTrackImpl> CreateLocal(MediaTrackKind kind,
                                                       std::string track_id);
    /// @brief 创建远端轨。
    static std::shared_ptr<MediaTrackImpl> CreateRemote(MediaTrackKind kind,
                                                        std::string track_id);

    MediaTrackImpl(MediaTrackKind kind, std::string track_id, bool is_remote);

    // ---- MediaTrack 接口 ----
    MediaTrackKind Kind() const override { return kind_; }
    const std::string& Id() const override { return track_id_; }
    std::string StreamId() const override;
    bool IsRemote() const override { return is_remote_; }
    bool WriteFrame(const Frame& frame) override;
    bool WriteFrameToLayer(const Frame& frame, std::uint32_t layer) override;
    void SetOnFrame(OnFrameCallback cb) override;

    // ---- 库内接口 ----
    // 绑定/解绑发送引擎（RtpSender 由 PeerConnectionImpl 拥有；Close 时传
    // 空表解绑）。单流轨只有一个元素；simulcast 轨按下标对应各层。
    void BindSenders(std::vector<RtpSender*> senders);
    // 回填所属流 ID（本地轨在 AddTrack 时写入；远端轨写入对端 SDP msid）。
    void SetStreamId(std::string stream_id);
    // 投递一条组帧完成的帧（触发该 track 的 OnFrame 回调）。
    void DeliverFrame(const Frame& frame);

 private:
    MediaTrackKind kind_;
    std::string track_id_;
    std::string stream_id_;
    bool is_remote_;
    mutable std::mutex mu_;
    OnFrameCallback on_frame_;       // 仅远端轨使用
    // 仅本地轨使用；非拥有，PC Close 时清空。下标 = simulcast 层。
    std::vector<RtpSender*> senders_;
};

/// @brief RtpTransceiver 的内部 Unified Plan m-line 实现。
class RtpTransceiverImpl final : public RtpTransceiver {
 public:
    static std::shared_ptr<RtpTransceiverImpl> Create(
        MediaTrackKind kind, RtpTransceiverDirection direction);

    RtpTransceiverImpl() = default;

    // ---- RtpTransceiver 接口 ----
    MediaTrackKind Kind() const override { return kind_; }
    RtpTransceiverDirection Direction() const override;
    RtpTransceiverDirection CurrentDirection() const override;
    std::string Mid() const override;
    std::shared_ptr<MediaTrack> LocalTrack() const override;
    std::shared_ptr<MediaTrack> RemoteTrack() const override;
    void SetBitrateConfig(const RtpBitrateConfig& config) override;
    RtpBitrateConfig BitrateConfig() const override;
    void SetOnEncoderBitrateCallback(
        std::function<void(std::uint32_t bitrate_bps)> cb) override;
    void SetOnSimulcastLayerCallback(
        std::function<void(const std::vector<SimulcastLayerUpdate>&)> cb)
        override;

    // ---- 库内接口 ----

    std::string StreamId() const;
    // 与 LocalTrack()/RemoteTrack() 相同，但返回实现类指针。
    std::shared_ptr<MediaTrackImpl> LocalTrackImpl() const;
    std::shared_ptr<MediaTrackImpl> RemoteTrackImpl() const;
    // 配对的主发送引擎（第 0 层；非拥有指针，供 PC 侧取 ssrc/rtx 生成 SDP）。
    RtpSender* Sender() const;
    // 全部发送引擎（下标 = simulcast 层；单流时只有一个元素）。
    const std::vector<RtpSender*>& Senders() const;

    // 协商状态回写。
    void SetMid(std::string mid);
    void SetCurrentDirection(RtpTransceiverDirection direction);
    // 调整本端意愿方向（AddTrack 复用既有 transceiver 时使用）。
    void SetDirection(RtpTransceiverDirection direction);
    // 直接挂接本地轨，不做校验（校验由 PeerConnectionImpl::AddTrack 完成）。
    void AssignLocalTrack(std::shared_ptr<MediaTrackImpl> track);
    void SetRemoteTrack(std::shared_ptr<MediaTrackImpl> track);
    void SetSenders(std::vector<RtpSender*> senders);
    // 记录/查询 simulcast 发送层配置（AddTransceiver 传入；空 = 单流）。
    void SetSendLayers(std::vector<SimulcastLayerParameters> layers);
    const std::vector<SimulcastLayerParameters>& SendLayers() const;
    void SetStreamId(std::string stream_id);
    // PC 在 CreateRtpSender 时注入：SetBitrateConfig 后触发（让 PC 用新配置
    // 更新 BitrateAllocator 并重分配）。
    void SetBitrateConfigChangedHandler(std::function<void()> fn);
    // PC 在 BitrateAllocator 分配后调用（已在用户任务队列线程）。
    void NotifyEncoderBitrate(std::uint32_t bitrate_bps);
    // PC 在层间分配后调用（已在用户任务队列线程）：simulcast 各层
    // {active, bitrate_bps}，索引 = spatial layer。
    void NotifySimulcastLayers(const std::vector<SimulcastLayerUpdate>& updates);

 private:
    MediaTrackKind kind_ = MediaTrackKind::kVideo;
    RtpTransceiverDirection direction_ = RtpTransceiverDirection::kSendRecv;
    RtpTransceiverDirection current_direction_ = RtpTransceiverDirection::kInactive;
    std::string mid_;
    // AddTrack 传入的 stream_id（本端发送流的 msid 身份；answer/offer 生成用）。
    std::string stream_id_;
    std::shared_ptr<MediaTrackImpl> local_track_;
    std::shared_ptr<MediaTrackImpl> remote_track_;
    // 发送引擎由 PeerConnectionImpl 拥有；此处仅作 SDP 生成时的 ssrc 查询。
    // 下标 = simulcast 层；单流时只有一个元素。
    std::vector<RtpSender*> senders_;
    std::vector<SimulcastLayerParameters> send_layers_;
    RtpBitrateConfig bitrate_config_;
    std::function<void(std::uint32_t)> on_encoder_bitrate_;
    std::function<void(const std::vector<SimulcastLayerUpdate>&)>
        on_simulcast_layers_;
    std::function<void()> on_bitrate_config_changed_;
    mutable std::mutex mu_;
};

/// @brief 将 xrtc 创建的接口对象转换回内部实现。
inline std::shared_ptr<MediaTrackImpl> ToMediaTrackImpl(
        const std::shared_ptr<MediaTrack>& track) {
    return std::static_pointer_cast<MediaTrackImpl>(track);
}

}  // namespace xrtc

#endif  // XRTC_RTC_MEDIA_TRACK_H_
