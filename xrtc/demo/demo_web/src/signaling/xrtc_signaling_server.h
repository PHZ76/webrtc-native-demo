#pragma once

#include <cstdint>
#include <memory>

namespace demo {

class XRtcManager;

// 纯信令层：HTTP + WebSocket（JSON 协议 watch/offer/answer/ice），
// 把协议消息翻译成 XRtcManager 调用。不感知 xrtc 与媒体采集。
class XRtcSignalingServer {
public:
    explicit XRtcSignalingServer(XRtcManager& manager);
    ~XRtcSignalingServer();
    XRtcSignalingServer(const XRtcSignalingServer&) = delete;
    XRtcSignalingServer& operator=(const XRtcSignalingServer&) = delete;

    void SetListenPort(std::uint16_t port);

    void RunBlocking();
    void Stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace demo
