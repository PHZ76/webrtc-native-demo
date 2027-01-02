// SDP 类型转换工具：sdp 模块枚举（SdpMediaKind/SdpDirection）与公开 API
// 枚举（MediaTrackKind/RtpTransceiverDirection）之间的互转，以及方向语义
// 判断。header-only。

#ifndef XRTC_RTC_SDP_SDP_CONVERT_H_
#define XRTC_RTC_SDP_SDP_CONVERT_H_

#include "rtc/sdp/negotiation.h"
#include "rtc/xrtc_api.h"

namespace xrtc {

inline SdpMediaKind ToSdpMediaKind(MediaTrackKind k) {
    return k == MediaTrackKind::kVideo ? SdpMediaKind::kVideo
                                       : SdpMediaKind::kAudio;
}

inline MediaTrackKind FromSdpMediaKind(SdpMediaKind k) {
    return k == SdpMediaKind::kVideo ? MediaTrackKind::kVideo
                                     : MediaTrackKind::kAudio;
}

inline SdpDirection ToSdpDirection(RtpTransceiverDirection direction) {
    switch (direction) {
        case RtpTransceiverDirection::kSendOnly:
            return SdpDirection::kSendOnly;
        case RtpTransceiverDirection::kRecvOnly:
            return SdpDirection::kRecvOnly;
        case RtpTransceiverDirection::kInactive:
            return SdpDirection::kInactive;
        case RtpTransceiverDirection::kSendRecv:
        default:
            return SdpDirection::kSendRecv;
    }
}

inline RtpTransceiverDirection ToTransceiverDirection(SdpDirection direction) {
    switch (direction) {
        case SdpDirection::kSendOnly:
            return RtpTransceiverDirection::kSendOnly;
        case SdpDirection::kRecvOnly:
            return RtpTransceiverDirection::kRecvOnly;
        case SdpDirection::kInactive:
            return RtpTransceiverDirection::kInactive;
        case SdpDirection::kSendRecv:
        default:
            return RtpTransceiverDirection::kSendRecv;
    }
}

// 对端视角翻转：offer 的 sendonly 对本端意味着 recvonly。
inline SdpDirection ReverseSdpDirection(SdpDirection direction) {
    switch (direction) {
        case SdpDirection::kSendOnly:
            return SdpDirection::kRecvOnly;
        case SdpDirection::kRecvOnly:
            return SdpDirection::kSendOnly;
        default:
            return direction;
    }
}

// 该方向下本端是否发送媒体。
inline bool SdpDirectionSends(SdpDirection direction) {
    return direction == SdpDirection::kSendOnly ||
           direction == SdpDirection::kSendRecv;
}

// 该方向下远端是否发送媒体（语义同 SdpDirectionSends，用于远端 m-line 方向）。
inline bool RemoteMediaSends(SdpDirection direction) {
    return SdpDirectionSends(direction);
}

}  // namespace xrtc

#endif  // XRTC_RTC_SDP_SDP_CONVERT_H_
