#include "ms_subscribe_session.h"

#include <cstdio>
#include <utility>

namespace ms {
namespace {

const char* StateName(xrtc::PeerConnectionState s) {
    switch (s) {
        case xrtc::PeerConnectionState::kNew:          return "new";
        case xrtc::PeerConnectionState::kConnecting:  return "connecting";
        case xrtc::PeerConnectionState::kConnected:   return "connected";
        case xrtc::PeerConnectionState::kDisconnected:return "disconnected";
        case xrtc::PeerConnectionState::kFailed:      return "failed";
        case xrtc::PeerConnectionState::kClosed:      return "closed";
    }
    return "unknown";
}

}  // namespace

SubscribeSession::SubscribeSession() = default;

SubscribeSession::~SubscribeSession() {
    if (pc_) {
        pc_->Close();
    }
    pc_.reset();
}

bool SubscribeSession::SetRemoteOfferAndCreateAnswer(
    const std::string& offer_sdp,
    std::string* out_answer,
    std::string* error) {
    auto fail = [&](const std::string& msg) -> bool {
        if (error) {
            *error = msg;
        }
        std::fprintf(stderr, "[subscribe] %s\n", msg.c_str());
        return false;
    };

    if (!pc_) {
        pc_ = xrtc::PeerConnection::Create();
        xrtc::RtcConfiguration cfg{};
        cfg.ice_transport_policy = xrtc::IceTransportPolicy::kAll;
        if (!pc_->Init(cfg)) {
            pc_.reset();
            return fail("PeerConnection::Init failed");
        }
        pc_->SetOnConnectionStateChangeCallback(
            [this](xrtc::PeerConnectionState state) {
                std::fprintf(stderr, "[subscribe] shared pc state: %s\n", StateName(state));
                if (conn_state_handler_) {
                    conn_state_handler_(state);
                }
            });
        pc_->SetOnTrackCallback(
            [this](std::shared_ptr<xrtc::RtpTransceiver> tx) {
                if (tx && on_track_) {
                    on_track_(tx->Mid(), tx);
                }
            });
    }

    if (!pc_->SetRemoteDescription(xrtc::SdpType::kOffer, offer_sdp)) {
        return fail("SetRemoteDescription(offer) failed");
    }
    std::string answer;
    if (!pc_->CreateAnswer(&answer)) {
        return fail("CreateAnswer failed");
    }
    if (!pc_->SetLocalDescription(xrtc::SdpType::kAnswer, answer)) {
        return fail("SetLocalDescription(answer) failed");
    }
    if (out_answer) {
        *out_answer = answer;
    }
    return true;
}

}  // namespace ms
