#ifndef XRTC_RTC_SDP_NEGOTIATION_H_
#define XRTC_RTC_SDP_NEGOTIATION_H_

#include <cstdint>
#include <string>
#include <vector>

#include "rtc/ice/ice_types.h"
#include "rtc/sdp/description.h"

namespace xrtc {

/// @brief SDP a=setup 所声明的 DTLS 握手角色（RFC 4145 / RFC 8842）。
/// @note answerer 必须选择与 offerer 相反的角色：远端 active → 本端 passive，
///       远端 passive/actpass → 本端 active。详见 LocalIsDtlsClient()。
enum class SdpDtlsSetupRole : std::uint8_t {
    kActPass = 0,  // a=setup:actpass，主动/被动均可，由对端选择；offerer 默认
    kActive  = 1,  // a=setup:active，主动发起 DTLS 握手（充当 DTLS client）
    kPassive = 2,  // a=setup:passive，被动等待对端握手（充当 DTLS server）
};

/// @brief RTP 媒体种类。
/// @note 数据通道使用 m=application，由 SdpRemoteMediaInfo::is_application
/// 区分，不属于 transceiver/track 媒体种类。
enum class SdpMediaKind : std::uint8_t {
    kAudio = 0,
    kVideo = 1,
};

/// @brief SDP 媒体方向属性。
enum class SdpDirection : std::uint8_t {
    kSendRecv,
    kSendOnly,
    kRecvOnly,
    kInactive,
};

/// 本地生成 offer 时使用的默认 RTP payload types。
inline constexpr std::uint8_t kRtpPtOpus    = 111;  // audio: opus/48000/2
inline constexpr std::uint8_t kRtpPtH264    = 125;  // video: H264/90000
inline constexpr std::uint8_t kRtpPtH264Rtx = 126;  // video RTX（apt=125）

/// RTP a=extmap 标识；kExtIdNone 表示未协商该扩展。
inline constexpr std::uint8_t kExtIdNone           = 0;
inline constexpr std::uint8_t kExtIdAbsSendTime    = 2;  // abs-send-time
inline constexpr std::uint8_t kExtIdTwcc           = 3;  // transport-wide-cc
inline constexpr std::uint8_t kExtIdAbsCaptureTime = 4;  // abs-capture-time（仅视频）

/// @brief 从一条远端 m-line 提取出的协商参数。
struct SdpRemoteMediaInfo {
    bool is_application = false;
    SdpMediaKind kind = SdpMediaKind::kVideo;
    SdpDirection direction = SdpDirection::kSendRecv;
    std::string mid;
    /// RFC 8830 msid；优先媒体级 a=msid，缺失时由 a=ssrc 的 msid 回退取得。
    /// application 段不解析这些字段。
    std::string stream_id;
    std::string track_id;                   // a=msid 的 track 部分可选，可空
    /// m= 端口为 0（远端已拒绝）或远端未提供本端支持的 codec 时为 true；
    /// answer 必须以端口 0 回绝该行，且不得为其创建 transceiver/receiver。
    bool rejected = false;
    /// m= 行声明的首个 PT（rejected 行在 answer 中回显占位用）。
    std::uint8_t first_payload_type = 0;
    std::uint8_t payload_type = 0;
    std::uint8_t rtx_payload_type = 0;
    std::uint8_t rtx_apt_payload_type = 0;
    std::uint32_t ssrc = 0;
    std::uint32_t rtx_ssrc = 0;
    std::uint8_t abs_send_time_ext_id = 0;
    std::uint8_t twcc_ext_id = 0;
    std::uint8_t abs_capture_time_ext_id = 0;
    /// 主媒体协商 nack 且 RTX apt 指向主 PT 时为 true。
    bool nack_enabled = false;
};

/// @brief 从远端 SDP 提取的传输和媒体协商信息。
struct SdpRemoteDescriptionInfo {
    std::string ice_ufrag;
    std::string ice_pwd;
    std::string fingerprint_alg;
    std::string fingerprint_value;
    SdpDtlsSetupRole setup = SdpDtlsSetupRole::kActPass;
    /// 会话级或媒体级出现 a=ice-lite。对端是 lite agent 时本端必须 controlling。
    bool ice_lite = false;
    std::vector<IceCandidateInfo> candidates;
    std::vector<SdpRemoteMediaInfo> media;
};

/// @brief 从已解析 SDP 提取 ICE、DTLS 和逐媒体协商信息。
/// @return out 为空或 SDP 缺少必要传输参数时为 false。
/// @note 媒体级 ICE/fingerprint 属性覆盖会话级属性。
bool ExtractRemoteSdpInfo(const SdpDescription& sdp,
                          SdpRemoteDescriptionInfo* out);

/// @brief 解析 a=candidate 的属性值。
/// @return 仅接受 UDP 候选；格式无效或协议不支持时返回 false。
bool ParseCandidateLine(const std::string& value, IceCandidateInfo* out_candidate);

/// @brief 一个 simulcast 发送层（RFC 8853 rid + 独立 SSRC/RTX SSRC）。
struct SdpSimulcastLayer {
    /// rid 标识（"0"/"1"/"2"...），下标即 spatial layer。
    std::string rid;
    std::uint32_t ssrc = 0;
    std::uint32_t rtx_ssrc = 0;  // 0 = 该层不启用 RTX
};

/// @brief 生成一条本地 RTP m-line 所需的参数。
struct SdpMediaLineOptions {
    SdpMediaKind kind = SdpMediaKind::kVideo;
    /// Offer 中表示本地意愿；Answer 中表示协商后的最终方向。
    SdpDirection direction = SdpDirection::kSendOnly;
    /// MID；为空时生成端使用 m-line 序号，Answer 必须回显 Offer 的 MID。
    std::string mid;
    /// SSRC 为 0 表示本行不发送，生成结果省略 a=ssrc。
    std::uint32_t ssrc = 0;
    std::uint32_t rtx_ssrc = 0;
    /// RFC 8830 msid 身份；为空时生成端使用兼容性默认值。
    std::string stream_id;
    std::string track_id;
    /// Simulcast 发送层（仅视频、仅发送方向有效）；非空时本行按
    /// RFC 8853 输出 a=rid/a=simulcast/ssrc-group:SIM，ssrc/rtx_ssrc
    /// 字段被忽略（各层身份以 layers 为准，layers[0] 即主层）。
    std::vector<SdpSimulcastLayer> simulcast_layers;
};

/// @brief 计算 Answer m-line 时的本地能力输入。
struct SdpAnswerLineInput {
    /// 本地意愿方向；调用方应根据实际发送能力移除发送方向。
    SdpDirection local_direction = SdpDirection::kInactive;
    /// 发送引擎分配的 SSRC；本端不发送时为 0。
    std::uint32_t ssrc = 0;
    std::uint32_t rtx_ssrc = 0;
    /// 本地轨的 msid；无本地轨时为空。
    std::string stream_id;
    std::string track_id;
};

/// @brief 由远端 Offer 和本地能力生成一条 Answer 媒体行。
/// @param remote 远端 Offer 的媒体行。
/// @param local 本地能力和身份。
/// @param out_line 输出行；kind 与 MID 从 remote 回显。
/// @return 双方方向的交集。
/// @note 结果不含发送方向时会清零 SSRC 和 RTX SSRC。
SdpDirection MakeAnswerMediaLine(const SdpRemoteMediaInfo& remote,
                                 const SdpAnswerLineInput& local,
                                 SdpMediaLineOptions* out_line);

/// @brief 生成 Offer 或 Answer SDP 的本地参数。
struct SdpBuildOptions {
    std::string ice_ufrag;
    std::string ice_pwd;
    std::string fingerprint_value;
    /// 逐 m-line 参数；生成 Answer 时必须与 remote.media 一一对应。
    std::vector<SdpMediaLineOptions> media_lines;
    std::vector<IceCandidateInfo> local_candidates;
    std::string cname;
    bool include_data_channel = false;
};

/// @brief 生成本端 Offer SDP。
/// @return 参数有效且 out_sdp 非空时为 true。
bool BuildOfferSdp(const SdpBuildOptions& opt, std::string* out_sdp);
/// @brief 基于远端 Offer 生成本端 Answer SDP。
/// @return 参数有效、media_lines 与 remote.media 对齐且 out_sdp 非空时为 true。
bool BuildAnswerSdp(const SdpBuildOptions& opt,
                    const SdpRemoteDescriptionInfo& remote,
                    std::string* out_sdp);

}  // namespace xrtc

#endif  // XRTC_RTC_SDP_NEGOTIATION_H_
