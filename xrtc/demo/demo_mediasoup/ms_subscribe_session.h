#pragma once

#include <functional>
#include <memory>
#include <string>

#include "rtc/xrtc_api.h"

namespace ms {

class SubscribeSession {
public:
    using OnTrackCallback = std::function<void(
        const std::string& mid,
        std::shared_ptr<xrtc::RtpTransceiver> transceiver)>;

    SubscribeSession();
    ~SubscribeSession();

    SubscribeSession(const SubscribeSession&) = delete;
    SubscribeSession& operator=(const SubscribeSession&) = delete;

    bool SetRemoteOfferAndCreateAnswer(const std::string& offer_sdp,
                                        std::string* out_answer,
                                        std::string* error);
    void SetConnectionStateHandler(
        std::function<void(xrtc::PeerConnectionState)> handler) {
        conn_state_handler_ = std::move(handler);
    }
    void SetOnTrackCallback(OnTrackCallback cb) { on_track_ = std::move(cb); }

    xrtc::PeerConnection* NativePeer() const { return pc_.get(); }
    xrtc::PeerConnectionState ConnectionState() const {
        return pc_ ? pc_->GetConnectionState() : xrtc::PeerConnectionState::kClosed;
    }

private:
    std::shared_ptr<xrtc::PeerConnection> pc_;
    OnTrackCallback on_track_;
    std::function<void(xrtc::PeerConnectionState)> conn_state_handler_;
};

}  // namespace ms
