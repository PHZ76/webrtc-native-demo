#include "rtc/media_track.h"
#include "rtc/rtp/rtp_sender.h"

namespace xrtc {

// ---- MediaTrackImpl ----

std::shared_ptr<MediaTrackImpl> MediaTrackImpl::CreateLocal(MediaTrackKind kind,
                                                            std::string track_id) {
    return std::make_shared<MediaTrackImpl>(kind, std::move(track_id),
                                            /*is_remote=*/false);
}

std::shared_ptr<MediaTrackImpl> MediaTrackImpl::CreateRemote(MediaTrackKind kind,
                                                             std::string track_id) {
    return std::make_shared<MediaTrackImpl>(kind, std::move(track_id),
                                            /*is_remote=*/true);
}

MediaTrackImpl::MediaTrackImpl(MediaTrackKind kind, std::string track_id,
                               bool is_remote)
    : kind_(kind),
      track_id_(std::move(track_id)),
      is_remote_(is_remote) {}

std::string MediaTrackImpl::StreamId() const {
    std::lock_guard<std::mutex> lk(mu_);
    return stream_id_;
}

bool MediaTrackImpl::WriteFrame(const Frame& frame) {
    return WriteFrameToLayer(frame, 0);
}

bool MediaTrackImpl::WriteFrameToLayer(const Frame& frame, std::uint32_t layer) {
    // 持锁调用：PC Close 解绑 sender 也需要同一把锁，保证解绑与引擎销毁
    // 不会与发送并发（RtpSender::WriteFrame 不回调本类，无死锁）。
    std::lock_guard<std::mutex> lk(mu_);
    if (is_remote_ || layer >= senders_.size() || senders_[layer] == nullptr) {
        return false;
    }
    return senders_[layer]->WriteFrame(frame);
}

void MediaTrackImpl::SetOnFrame(OnFrameCallback cb) {
    if (is_remote_) {
        std::lock_guard<std::mutex> lk(mu_);
        on_frame_ = std::move(cb);
    }
}

void MediaTrackImpl::BindSenders(std::vector<RtpSender*> senders) {
    std::lock_guard<std::mutex> lk(mu_);
    senders_ = std::move(senders);
}

void MediaTrackImpl::SetStreamId(std::string stream_id) {
    std::lock_guard<std::mutex> lk(mu_);
    stream_id_ = std::move(stream_id);
}

void MediaTrackImpl::DeliverFrame(const Frame& frame) {
    OnFrameCallback cb;
    {
        std::lock_guard<std::mutex> lk(mu_);
        cb = on_frame_;
    }
    if (cb) cb(frame);
}

// ---- RtpTransceiverImpl ----

std::shared_ptr<RtpTransceiverImpl> RtpTransceiverImpl::Create(
        MediaTrackKind kind, RtpTransceiverDirection direction) {
    auto tx = std::make_shared<RtpTransceiverImpl>();
    tx->kind_ = kind;
    tx->direction_ = direction;
    return tx;
}

RtpTransceiverDirection RtpTransceiverImpl::Direction() const {
    std::lock_guard<std::mutex> lk(mu_);
    return direction_;
}

RtpTransceiverDirection RtpTransceiverImpl::CurrentDirection() const {
    std::lock_guard<std::mutex> lk(mu_);
    return current_direction_;
}

std::string RtpTransceiverImpl::Mid() const {
    std::lock_guard<std::mutex> lk(mu_);
    return mid_;
}

std::string RtpTransceiverImpl::StreamId() const {
    std::lock_guard<std::mutex> lk(mu_);
    return stream_id_;
}

std::shared_ptr<MediaTrack> RtpTransceiverImpl::LocalTrack() const {
    std::lock_guard<std::mutex> lk(mu_);
    return local_track_;
}

std::shared_ptr<MediaTrack> RtpTransceiverImpl::RemoteTrack() const {
    std::lock_guard<std::mutex> lk(mu_);
    return remote_track_;
}

std::shared_ptr<MediaTrackImpl> RtpTransceiverImpl::LocalTrackImpl() const {
    std::lock_guard<std::mutex> lk(mu_);
    return local_track_;
}

std::shared_ptr<MediaTrackImpl> RtpTransceiverImpl::RemoteTrackImpl() const {
    std::lock_guard<std::mutex> lk(mu_);
    return remote_track_;
}

RtpSender* RtpTransceiverImpl::Sender() const {
    std::lock_guard<std::mutex> lk(mu_);
    return senders_.empty() ? nullptr : senders_.front();
}

const std::vector<RtpSender*>& RtpTransceiverImpl::Senders() const {
    // 返回引用：调用方（PeerConnectionImpl）持 state_mu_ 使用，生命周期
    // 与 transceiver 一致，不跨线程转存。
    return senders_;
}

void RtpTransceiverImpl::SetMid(std::string mid) {
    std::lock_guard<std::mutex> lk(mu_);
    mid_ = std::move(mid);
}

void RtpTransceiverImpl::SetCurrentDirection(RtpTransceiverDirection direction) {
    std::lock_guard<std::mutex> lk(mu_);
    current_direction_ = direction;
}

void RtpTransceiverImpl::SetDirection(RtpTransceiverDirection direction) {
    std::lock_guard<std::mutex> lk(mu_);
    direction_ = direction;
}

void RtpTransceiverImpl::AssignLocalTrack(std::shared_ptr<MediaTrackImpl> track) {
    std::lock_guard<std::mutex> lk(mu_);
    local_track_ = std::move(track);
}

void RtpTransceiverImpl::SetRemoteTrack(std::shared_ptr<MediaTrackImpl> track) {
    std::lock_guard<std::mutex> lk(mu_);
    remote_track_ = std::move(track);
}

void RtpTransceiverImpl::SetSenders(std::vector<RtpSender*> senders) {
    std::lock_guard<std::mutex> lk(mu_);
    senders_ = std::move(senders);
}

void RtpTransceiverImpl::SetSendLayers(
        std::vector<SimulcastLayerParameters> layers) {
    std::lock_guard<std::mutex> lk(mu_);
    send_layers_ = std::move(layers);
}

const std::vector<SimulcastLayerParameters>& RtpTransceiverImpl::SendLayers()
        const {
    return send_layers_;
}

void RtpTransceiverImpl::SetStreamId(std::string stream_id) {
    std::lock_guard<std::mutex> lk(mu_);
    stream_id_ = std::move(stream_id);
}

void RtpTransceiverImpl::SetBitrateConfig(const RtpBitrateConfig& config) {
    std::function<void()> handler;
    {
        std::lock_guard<std::mutex> lk(mu_);
        bitrate_config_ = config;
        handler = on_bitrate_config_changed_;
    }
    if (handler) handler();
}

RtpBitrateConfig RtpTransceiverImpl::BitrateConfig() const {
    std::lock_guard<std::mutex> lk(mu_);
    return bitrate_config_;
}

void RtpTransceiverImpl::SetOnEncoderBitrateCallback(
        std::function<void(std::uint32_t bitrate_bps)> cb) {
    std::lock_guard<std::mutex> lk(mu_);
    on_encoder_bitrate_ = std::move(cb);
}

void RtpTransceiverImpl::SetOnSimulcastLayerCallback(
        std::function<void(const std::vector<SimulcastLayerUpdate>&)> cb) {
    std::lock_guard<std::mutex> lk(mu_);
    on_simulcast_layers_ = std::move(cb);
}

void RtpTransceiverImpl::SetBitrateConfigChangedHandler(
        std::function<void()> fn) {
    std::lock_guard<std::mutex> lk(mu_);
    on_bitrate_config_changed_ = std::move(fn);
}

void RtpTransceiverImpl::NotifyEncoderBitrate(std::uint32_t bitrate_bps) {
    std::function<void(std::uint32_t)> cb;
    {
        std::lock_guard<std::mutex> lk(mu_);
        cb = on_encoder_bitrate_;
    }
    if (cb) cb(bitrate_bps);
}

void RtpTransceiverImpl::NotifySimulcastLayers(
        const std::vector<SimulcastLayerUpdate>& updates) {
    std::function<void(const std::vector<SimulcastLayerUpdate>&)> cb;
    {
        std::lock_guard<std::mutex> lk(mu_);
        cb = on_simulcast_layers_;
    }
    if (cb) cb(updates);
}

}  // namespace xrtc
