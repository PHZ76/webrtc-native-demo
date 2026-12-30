// sdp_negotiation.h — WebRTC SDP 协商。
//
// 从通用 SDP 中提取 ICE、DTLS、candidate、RTP PT/扩展和媒体方向；生成
// Offer/Answer 时仅依赖 XrtcSdpBuildOptions，写入调用方提供的缓冲（建议 >= 8 KB），
// Answer 的方向始终取远端 Offer 与本地能力的交集。

#ifndef XRTC_SDP_SDP_NEGOTIATION_H_
#define XRTC_SDP_SDP_NEGOTIATION_H_

#include <stdbool.h>
#include <stdint.h>

#include "ice/ice_types.h"
#include "sdp/sdp_description.h"

#ifdef __cplusplus
extern "C" {
#endif

/// @brief SDP a=setup 所声明的 DTLS 握手角色（RFC 4145 / RFC 8842）。
/// @note answerer 必须选择与 offerer 相反的角色：远端 active → 本端 passive，
///       远端 passive/actpass → 本端 active。
typedef enum XrtcSdpDtlsSetupRole {
    XRTC_SDP_SETUP_ACTPASS = 0, // offerer 默认；由对端选择
    XRTC_SDP_SETUP_ACTIVE = 1,  // 主动发起 DTLS 握手（充当 DTLS client）
    XRTC_SDP_SETUP_PASSIVE = 2, // 被动等待对端握手（充当 DTLS server）
} XrtcSdpDtlsSetupRole;

/// @brief RTP 媒体种类。数据通道用 m=application，由 is_application 区分。
typedef enum XrtcSdpMediaKind {
    XRTC_SDP_MEDIA_AUDIO = 0,
    XRTC_SDP_MEDIA_VIDEO = 1,
} XrtcSdpMediaKind;

/// @brief SDP 媒体方向属性。
typedef enum XrtcSdpDirection {
    XRTC_SDP_DIR_SENDRECV = 0,
    XRTC_SDP_DIR_SENDONLY = 1,
    XRTC_SDP_DIR_RECVONLY = 2,
    XRTC_SDP_DIR_INACTIVE = 3,
} XrtcSdpDirection;

/// 本地生成 offer 时使用的默认 RTP payload types。
#define XRTC_SDP_PT_OPUS 111     // audio: opus/48000/2
#define XRTC_SDP_PT_H264 125     // video: H264/90000
#define XRTC_SDP_PT_H264_RTX 126 // video RTX（apt=125）

/// RTP a=extmap 标识；NONE 表示未协商该扩展。
#define XRTC_SDP_EXT_ID_NONE 0
#define XRTC_SDP_EXT_ID_ABS_SEND_TIME 2    // abs-send-time
#define XRTC_SDP_EXT_ID_TWCC 3             // transport-wide-cc
#define XRTC_SDP_EXT_ID_ABS_CAPTURE_TIME 4 // abs-capture-time（仅视频）

/// 固定容量上限。
#define XRTC_SDP_MID_LEN 32
#define XRTC_SDP_ID_LEN 64             // msid 的 stream_id / track_id
#define XRTC_SDP_UFRAG_LEN 128         // RFC 8445 上限 256，实际 <= 32
#define XRTC_SDP_PWD_LEN 128
#define XRTC_SDP_FINGERPRINT_ALG_LEN 16
#define XRTC_SDP_FINGERPRINT_VALUE_LEN 128 // sha-256 为 95 字符
#define XRTC_SDP_CNAME_LEN 64
#define XRTC_SDP_MAX_CANDIDATES 32

/// @brief 从一条远端 m-line 提取出的协商参数。
typedef struct XrtcSdpRemoteMediaInfo {
    bool is_application;
    XrtcSdpMediaKind kind;
    XrtcSdpDirection direction;
    char mid[XRTC_SDP_MID_LEN];
    /// RFC 8830 msid；优先媒体级 a=msid，缺失时由 a=ssrc 的 msid 回退取得。
    /// application 段不解析这些字段。track_id 可空。
    char stream_id[XRTC_SDP_ID_LEN];
    char track_id[XRTC_SDP_ID_LEN];
    /// m= 端口为 0（远端已拒绝）或远端未提供本端支持的 codec 时为 true；
    /// answer 必须以端口 0 回绝该行，且不得为其创建 transceiver/receiver。
    bool rejected;
    /// m= 行声明的首个 PT（rejected 行在 answer 中回显占位用）。
    uint8_t first_payload_type;
    uint8_t payload_type;
    uint8_t rtx_payload_type;
    uint8_t rtx_apt_payload_type;
    uint32_t ssrc;
    uint32_t rtx_ssrc;
    uint8_t abs_send_time_ext_id;
    uint8_t twcc_ext_id;
    uint8_t abs_capture_time_ext_id;
    /// 主媒体协商 nack 且（视频要求）RTX apt 指向主 PT 时为 true。
    bool nack_enabled;
} XrtcSdpRemoteMediaInfo;

/// @brief 从远端 SDP 提取的传输和媒体协商信息。
typedef struct XrtcSdpRemoteInfo {
    char ice_ufrag[XRTC_SDP_UFRAG_LEN];
    char ice_pwd[XRTC_SDP_PWD_LEN];
    char fingerprint_alg[XRTC_SDP_FINGERPRINT_ALG_LEN];
    char fingerprint_value[XRTC_SDP_FINGERPRINT_VALUE_LEN];
    XrtcSdpDtlsSetupRole setup;
    /// 会话级或媒体级出现 a=ice-lite。对端是 lite agent 时本端必须 controlling。
    bool ice_lite;
    XrtcIceCandidateInfo candidates[XRTC_SDP_MAX_CANDIDATES];
    uint32_t candidate_count;
    XrtcSdpRemoteMediaInfo media[XRTC_SDP_MAX_MEDIA];
    uint32_t media_count;
} XrtcSdpRemoteInfo;

/// @brief 从已解析 SDP 提取 ICE、DTLS 和逐媒体协商信息。
/// @return out 为空或 SDP 缺少必要传输参数（ufrag/pwd/fingerprint）时为 false。
/// @note 媒体级 ICE/fingerprint 属性覆盖会话级属性。
bool xrtc_sdp_extract_remote_info(const XrtcSdpDescription *sdp,
                                  XrtcSdpRemoteInfo *out);

/// @brief 解析 a=candidate 的属性值（NUL 结尾字符串）。
/// @return 仅接受 UDP、component 1、host/srflx/prflx 候选；否则 false。
bool xrtc_sdp_parse_candidate_line(const char *value,
                                   XrtcIceCandidateInfo *out_candidate);

/// @brief 生成一条本地 RTP m-line 所需的参数。
typedef struct XrtcSdpMediaLineOptions {
    XrtcSdpMediaKind kind;
    /// Offer 中表示本地意愿；Answer 中表示协商后的最终方向。
    XrtcSdpDirection direction;
    /// MID；为空时生成端使用 m-line 序号，Answer 必须回显 Offer 的 MID。
    char mid[XRTC_SDP_MID_LEN];
    /// SSRC 为 0 表示本行不发送，生成结果省略 a=ssrc。
    uint32_t ssrc;
    uint32_t rtx_ssrc;
    /// RFC 8830 msid 身份；为空时生成端使用兼容性默认值。
    char stream_id[XRTC_SDP_ID_LEN];
    char track_id[XRTC_SDP_ID_LEN];
} XrtcSdpMediaLineOptions;

/// @brief 计算 Answer m-line 时的本地能力输入。
typedef struct XrtcSdpAnswerLineInput {
    /// 本地意愿方向；调用方应根据实际发送能力移除发送方向。
    XrtcSdpDirection local_direction;
    /// 发送引擎分配的 SSRC；本端不发送时为 0。
    uint32_t ssrc;
    uint32_t rtx_ssrc;
    /// 本地轨的 msid；无本地轨时为空。
    char stream_id[XRTC_SDP_ID_LEN];
    char track_id[XRTC_SDP_ID_LEN];
} XrtcSdpAnswerLineInput;

/// @brief 由远端 Offer 和本地能力生成一条 Answer 媒体行。
/// @param out_line 输出行；kind 与 MID 从 remote 回显。
/// @return 双方方向的交集（remote 已拒绝或无交集时为 XRTC_SDP_DIR_INACTIVE）。
/// @note 结果不含发送方向时会清零 SSRC 和 RTX SSRC。
XrtcSdpDirection
xrtc_sdp_make_answer_media_line(const XrtcSdpRemoteMediaInfo *remote,
                                const XrtcSdpAnswerLineInput *local,
                                XrtcSdpMediaLineOptions *out_line);

/// @brief 生成 Offer 或 Answer SDP 的本地参数。
typedef struct XrtcSdpBuildOptions {
    char ice_ufrag[XRTC_SDP_UFRAG_LEN];
    char ice_pwd[XRTC_SDP_PWD_LEN];
    char fingerprint_value[XRTC_SDP_FINGERPRINT_VALUE_LEN];
    /// 逐 m-line 参数；生成 Answer 时必须与 remote.media 一一对应。
    XrtcSdpMediaLineOptions media_lines[XRTC_SDP_MAX_MEDIA];
    uint32_t media_line_count;
    XrtcIceCandidateInfo local_candidates[XRTC_SDP_MAX_CANDIDATES];
    uint32_t local_candidate_count;
    char cname[XRTC_SDP_CNAME_LEN];
    bool include_data_channel;
} XrtcSdpBuildOptions;

/// @brief 生成本端 Offer SDP。
/// @param out_sdp 输出缓冲（建议 >= 8 KB），成功时以 NUL 结尾。
/// @return 参数有效且缓冲足够时为 true。
bool xrtc_sdp_build_offer(const XrtcSdpBuildOptions *opt, char *out_sdp,
                          uint32_t out_cap);
/// @brief 基于远端 Offer 生成本端 Answer SDP。
/// @return 参数有效、media_lines 与 remote.media 对齐且缓冲足够时为 true。
bool xrtc_sdp_build_answer(const XrtcSdpBuildOptions *opt,
                           const XrtcSdpRemoteInfo *remote, char *out_sdp,
                           uint32_t out_cap);

/// @brief 对端视角翻转：offer 的 sendonly 对本端意味着 recvonly。
XrtcSdpDirection xrtc_sdp_reverse_direction(XrtcSdpDirection direction);

/// @brief 该方向下本端是否发送媒体（sendonly/sendrecv）。
bool xrtc_sdp_direction_sends(XrtcSdpDirection direction);

#ifdef __cplusplus
}
#endif

#endif // XRTC_SDP_SDP_NEGOTIATION_H_
