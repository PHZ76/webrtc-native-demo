#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace demo {

class MediaCapture;

// RTC 传输层：管理所有 viewer 会话（XRtcSession）的生命周期，并把媒体采集
// 输出的编码帧 fan-out 到每个会话的 track 上。不感知任何信令协议。
class XRtcManager {
public:
    // 本地 ICE 回调，附带 viewerId（candidate_json 为 nullptr 表示 gathering 结束）。
    using IceJsonFn = std::function<void(const std::string& viewer_id, const char* candidate_json_or_null)>;

    explicit XRtcManager(MediaCapture& media);
    ~XRtcManager();
    XRtcManager(const XRtcManager&) = delete;
    XRtcManager& operator=(const XRtcManager&) = delete;

    // 创建 viewer 会话并生成 offer。成功返回 viewerId（非空），out_offer_sdp 为 offer SDP。
    std::string AddViewer(IceJsonFn ice_handler, std::string* out_offer_sdp, std::string* error_message);
    bool SetAnswer(const std::string& viewer_id, const std::string& sdp, std::string* error_message);
    void AddIceCandidate(const std::string& viewer_id, const std::string& ice_candidate_line);
    void RemoveViewer(const std::string& viewer_id);

    // 与 MediaCapture::Start 的回调签名兼容，直接绑定即可。
    void PushVideoFrame(std::shared_ptr<std::vector<std::uint8_t>> annexB, bool keyframe, std::uint64_t pts_ms);
    void PushAudioFrame(std::shared_ptr<std::vector<std::uint8_t>> opus, std::uint64_t pts_ms,
                        std::uint64_t duration_ms);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace demo
