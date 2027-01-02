// WebRTC SDP 协商实现。
//
// 该层从通用 SDP 中提取 ICE、DTLS、candidate、RTP PT/扩展和媒体方向；生成
// Offer/Answer 时只依赖 SdpBuildOptions，不反向依赖 PeerConnection。Answer 的
// 方向始终取远端 Offer 与本地能力的交集，避免声明本地无法发送的媒体能力。

#include "rtc/sdp/negotiation.h"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string_view>
#include <utility>

#include "net/logger.h"
#include "rtc/ice/ice_utils.h"
#include "rtc/sdp/sdp_convert.h"

namespace xrtc {

namespace {

// RTP payload type 与头扩展 id 常量统一定义在 rtc/sdp/negotiation.h
// （kRtpPtOpus / kRtpPtH264 / kRtpPtH264Rtx / kExtId*）。

// 诊断开关：XRTC_DISABLE_TWCC=1 时 offer 不协商 transport-cc（A/B 对照：
// 对端 Chrome 失去 TWCC 反馈后退回 REMB 驱动，用于定位反馈链路问题）。
bool TwccDisabledByEnv() {
    static const bool disabled = [] {
        const char* v = std::getenv("XRTC_DISABLE_TWCC");
        return v != nullptr && v[0] == '1';
    }();
    return disabled;
}

std::vector<std::string_view> Tokenize(const std::string& s, char delim) {
    std::vector<std::string_view> out;
    std::size_t pos = 0;
    while (pos <= s.size()) {
        const auto next = s.find(delim, pos);
        if (next == std::string::npos) {
            out.emplace_back(s.data() + pos, s.size() - pos);
            break;
        }
        out.emplace_back(s.data() + pos, next - pos);
        pos = next + 1;
    }
    return out;
}

bool IEqual(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const char ca = (a[i] >= 'A' && a[i] <= 'Z') ? (a[i] | 0x20) : a[i];
        const char cb = (b[i] >= 'A' && b[i] <= 'Z') ? (b[i] | 0x20) : b[i];
        if (ca != cb) return false;
    }
    return true;
}

// 处理 "a=fingerprint:sha-256 AA:BB:..." 形式。
void ParseFingerprint(const std::string& value,
                      std::string* alg, std::string* finger) {
    const auto sp = value.find(' ');
    if (sp == std::string::npos) return;
    *alg = value.substr(0, sp);
    *finger = value.substr(sp + 1);
}

SdpDtlsSetupRole ParseSetup(const std::string& value) {
    if (value == "active") return SdpDtlsSetupRole::kActive;
    if (value == "passive") return SdpDtlsSetupRole::kPassive;
    return SdpDtlsSetupRole::kActPass;
}

void ScanAttributes(const std::vector<SdpAttribute>& attrs,
                    bool allow_override,
                    bool collect_candidates,
                    SdpRemoteDescriptionInfo* out) {
    for (const auto& a : attrs) {
        if (a.name == "ice-ufrag") {
            if ((allow_override || out->ice_ufrag.empty()) && !a.value.empty()) {
                out->ice_ufrag = a.value;
            }
        } else if (a.name == "ice-pwd") {
            if ((allow_override || out->ice_pwd.empty()) && !a.value.empty()) {
                out->ice_pwd = a.value;
            }
        } else if (a.name == "fingerprint") {
            if (allow_override || out->fingerprint_value.empty()) {
                std::string alg, finger;
                ParseFingerprint(a.value, &alg, &finger);
                if (!finger.empty()) {
                    out->fingerprint_alg = std::move(alg);
                    out->fingerprint_value = std::move(finger);
                }
            }
        } else if (a.name == "setup") {
            if (allow_override) {
                out->setup = ParseSetup(a.value);
            }
        } else if (a.name == "ice-lite") {
            out->ice_lite = true;
        } else if (collect_candidates && a.name == "candidate") {
            IceCandidateInfo c;
            if (ParseCandidateLine(a.value, &c)) {
                out->candidates.push_back(c);
            }
        }
    }
}

// 仅支持 host/srflx/prflx；TURN relay 与未知（含拼写错误的）type 一律拒绝，
// 避免把不支持的候选伪装成 host 进入检查路径。
bool ParseCandidateType(std::string_view value, IceCandidateType* out) {
    if (IEqual(value, "host")) {
        *out = IceCandidateType::kHost;
        return true;
    }
    if (IEqual(value, "srflx")) {
        *out = IceCandidateType::kSrflx;
        return true;
    }
    if (IEqual(value, "prflx")) {
        *out = IceCandidateType::kPrflx;
        return true;
    }
    return false;
}

// 完整十进制解析并做范围检查；拒绝空串、部分数字（"123abc"）和溢出。
bool ParseUintStrict(std::string_view v, std::uint32_t max, std::uint32_t* out);

// 扫描属性列表，返回首个 a=ssrc:<num> 中的 SSRC 值；无则返回 0。
std::uint32_t ExtractSsrcFromAttributes(const std::vector<SdpAttribute>& attrs) {
    for (const auto& a : attrs) {
        if (a.name != "ssrc" || a.value.empty()) continue;
        const std::size_t sp = a.value.find(' ');
        const std::string_view num_str = (sp == std::string::npos)
            ? std::string_view(a.value)
            : std::string_view(a.value.data(), sp);
        std::uint32_t val = 0;
        if (ParseUintStrict(num_str, 0xFFFFFFFFu, &val) && val > 0) {
            return val;
        }
    }
    return 0;
}

bool StartsWith(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix;
}

std::uint8_t ParsePayloadType(std::string_view v) {
    // 纯十进制数字解析；string_view 不保证 NUL 结尾，不能直接用 strtoul。
    if (v.empty()) return 0;
    std::uint32_t pt = 0;
    for (const char c : v) {
        if (c < '0' || c > '9') return 0;
        pt = pt * 10u + static_cast<std::uint32_t>(c - '0');
        if (pt > 0xFFu) return 0;
    }
    return static_cast<std::uint8_t>(pt);
}

// 完整十进制解析并做范围检查；拒绝空串、部分数字（"123abc"）和溢出。
bool ParseUintStrict(std::string_view v, std::uint32_t max, std::uint32_t* out) {
    if (v.empty() || out == nullptr) return false;
    std::uint64_t value = 0;
    for (const char c : v) {
        if (c < '0' || c > '9') return false;
        value = value * 10u + static_cast<std::uint32_t>(c - '0');
        if (value > max) return false;
    }
    *out = static_cast<std::uint32_t>(value);
    return true;
}

SdpDirection ParseDirectionAttr(const std::vector<SdpAttribute>& attrs) {
    for (const auto& a : attrs) {
        if (a.name == "sendonly") return SdpDirection::kSendOnly;
        if (a.name == "recvonly") return SdpDirection::kRecvOnly;
        if (a.name == "inactive") return SdpDirection::kInactive;
        if (a.name == "sendrecv") return SdpDirection::kSendRecv;
    }
    return SdpDirection::kSendRecv;
}

const char* DirectionName(SdpDirection direction) {
    switch (direction) {
        case SdpDirection::kSendOnly:
            return "sendonly";
        case SdpDirection::kRecvOnly:
            return "recvonly";
        case SdpDirection::kInactive:
            return "inactive";
        case SdpDirection::kSendRecv:
        default:
            return "sendrecv";
    }
}

// 计算远端 Offer 方向与本地能力方向在 Answer 中的交集。
SdpDirection IntersectAnswerDirection(SdpDirection remote, SdpDirection local) {
    if (remote == SdpDirection::kInactive || local == SdpDirection::kInactive) {
        return SdpDirection::kInactive;
    }
    const bool remote_sends =
        remote == SdpDirection::kSendOnly || remote == SdpDirection::kSendRecv;
    const bool remote_recvs =
        remote == SdpDirection::kRecvOnly || remote == SdpDirection::kSendRecv;
    const bool local_sends =
        local == SdpDirection::kSendOnly || local == SdpDirection::kSendRecv;
    const bool local_recvs =
        local == SdpDirection::kRecvOnly || local == SdpDirection::kSendRecv;
    const bool answer_sends = local_sends && remote_recvs;
    const bool answer_recvs = local_recvs && remote_sends;
    if (answer_sends && answer_recvs) return SdpDirection::kSendRecv;
    if (answer_sends) return SdpDirection::kSendOnly;
    if (answer_recvs) return SdpDirection::kRecvOnly;
    return SdpDirection::kInactive;
}

SdpMediaKind ParseMediaKind(const std::string& media_name) {
    if (StartsWith(media_name, "audio ")) return SdpMediaKind::kAudio;
    return SdpMediaKind::kVideo;
}

// 取第 i 条 m-line 的 mid：优先行内显式给出的 mid，否则退回序号。
std::string OfferMidAt(const SdpBuildOptions& opt, std::size_t i) {
    if (i < opt.media_lines.size() && !opt.media_lines[i].mid.empty()) {
        return opt.media_lines[i].mid;
    }
    return std::to_string(i);
}

// 取远端第 i 条 m-line 的 mid（answer 回显用）；远端缺 a=mid 时退回序号。
std::string RemoteMidAt(const SdpRemoteDescriptionInfo& remote, std::size_t i) {
    if (i < remote.media.size() && !remote.media[i].mid.empty()) {
        return remote.media[i].mid;
    }
    return std::to_string(i);
}

// 取第 i 条 m-line 的 msid stream_id：优先行内显式值，退回 cname
// （保持旧的 "msid:<cname> trackN" 行为）。
std::string OfferStreamIdAt(const SdpBuildOptions& opt, std::size_t i,
                            const std::string& cname) {
    if (i < opt.media_lines.size() && !opt.media_lines[i].stream_id.empty()) {
        return opt.media_lines[i].stream_id;
    }
    return cname;
}

// 取第 i 条 m-line 的 msid track_id：优先行内显式值，退回 "trackN" 序号。
std::string OfferTrackIdAt(const SdpBuildOptions& opt, std::size_t i) {
    if (i < opt.media_lines.size() && !opt.media_lines[i].track_id.empty()) {
        return opt.media_lines[i].track_id;
    }
    return std::string("track") + std::to_string(i);
}

// ICE/DTLS 头：ice-ufrag/pwd、trickle、fingerprint、setup 角色与 mid。
void EmitTransportHeader(std::ostringstream& os, const SdpBuildOptions& opt,
                         const char* setup, const std::string& mid) {
    os << "a=ice-ufrag:" << opt.ice_ufrag << "\r\n";
    os << "a=ice-pwd:" << opt.ice_pwd << "\r\n";
    os << "a=ice-options:trickle\r\n";
    os << "a=fingerprint:sha-256 " << opt.fingerprint_value << "\r\n";
    os << "a=setup:" << setup << "\r\n";
    os << "a=mid:" << mid << "\r\n";
}

// 候选序列化（一阶段仅 host），末尾补 a=end-of-candidates。
void EmitCandidates(std::ostringstream& os,
                    const std::vector<IceCandidateInfo>& candidates) {
    for (const auto& c : candidates) {
        const std::string addr = IpAddressToString(c.address);
        if (addr.empty()) continue;
        os << "a=candidate:" << c.foundation
           << " " << static_cast<int>(c.component)
           << " UDP " << c.priority
           << " " << addr
           << " " << c.address.port
           << " typ " << IceCandidateTypeName(c.type)
           << " generation 0\r\n";
    }
    os << "a=end-of-candidates\r\n";
}

// 单个 SSRC 的 cname/msid/mslabel/label 四连行。
void EmitSsrcLines(std::ostringstream& os, std::uint32_t ssrc,
                   const std::string& cname, const std::string& stream_id,
                   const std::string& track_id) {
    os << "a=ssrc:" << ssrc << " cname:" << cname << "\r\n";
    os << "a=ssrc:" << ssrc << " msid:" << stream_id << " " << track_id << "\r\n";
    os << "a=ssrc:" << ssrc << " mslabel:" << cname << "\r\n";
    os << "a=ssrc:" << ssrc << " label:" << track_id << "\r\n";
}

// RFC 8853 simulcast 声明：逐层 a=rid:<rid> send + 汇总 a=simulcast:send。
void EmitSimulcastRidLines(std::ostringstream& os,
                           const std::vector<SdpSimulcastLayer>& layers) {
    for (const auto& l : layers) {
        os << "a=rid:" << l.rid << " send\r\n";
    }
    os << "a=simulcast:send ";
    for (std::size_t i = 0; i < layers.size(); ++i) {
        os << (i == 0 ? "" : ";") << layers[i].rid;
    }
    os << "\r\n";
}

// simulcast 的 SSRC 块：ssrc-group:SIM 汇总 + 每层 FID + 每层身份四连行。
// 各层共用同一 msid 身份（与 Chrome 行为一致）。
void EmitSimulcastSsrcBlock(std::ostringstream& os,
                            const std::vector<SdpSimulcastLayer>& layers,
                            const std::string& cname,
                            const std::string& stream_id,
                            const std::string& track_id) {
    os << "a=ssrc-group:SIM";
    for (const auto& l : layers) {
        os << " " << l.ssrc;
    }
    os << "\r\n";
    for (const auto& l : layers) {
        if (l.rtx_ssrc != 0) {
            os << "a=ssrc-group:FID " << l.ssrc << " " << l.rtx_ssrc << "\r\n";
        }
    }
    for (const auto& l : layers) {
        EmitSsrcLines(os, l.ssrc, cname, stream_id, track_id);
        if (l.rtx_ssrc != 0) {
            EmitSsrcLines(os, l.rtx_ssrc, cname, stream_id, track_id);
        }
    }
}

// application m-line（数据通道）整块：m=/c=、ICE/DTLS 头、SCTP 参数与候选。
void EmitApplicationMLine(std::ostringstream& os, const SdpBuildOptions& opt,
                          const char* setup, const std::string& mid) {
    os << "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n";
    os << "c=IN IP4 0.0.0.0\r\n";
    EmitTransportHeader(os, opt, setup, mid);
    os << "a=sctp-port:5000\r\n";
    os << "a=max-message-size:262144\r\n";
    EmitCandidates(os, opt.local_candidates);
}

std::uint8_t FirstPayloadFromMediaName(const std::string& media_name) {
    const auto tokens = Tokenize(media_name, ' ');
    if (tokens.size() < 4) return 0;
    return ParsePayloadType(tokens[3]);
}

// 解析 m=<media> <port>[/<count>] <proto> <pts...> 的端口（忽略过时的
// /count 后缀）；解析失败按 0 处理（视为已拒绝）。
std::uint16_t ParseMediaPort(const std::string& media_name) {
    const auto tokens = Tokenize(media_name, ' ');
    if (tokens.size() < 2) return 0;
    auto port_str = tokens[1];
    const auto slash = port_str.find('/');
    if (slash != std::string_view::npos) {
        port_str = port_str.substr(0, slash);
    }
    std::uint32_t port = 0;
    if (!ParseUintStrict(port_str, 0xFFFFu, &port)) return 0;
    return static_cast<std::uint16_t>(port);
}

// 按本端支持的 codec 从 a=rtpmap 中选择主 PT。远端可能把不支持的 codec
// （如 VP8/AV1）排在 m= 首位，直接取第一个 PT 会把该 PT 当 H264/Opus 应答，
// 导致媒体无法互通。找不到支持的 codec 时返回 0（调用方必须回绝该 m-line，
// 不能回退到首个 PT）。
std::uint8_t SelectCodecPayloadType(const SdpMediaDescription& m,
                                    SdpMediaKind kind) {
    const std::string_view codec =
        (kind == SdpMediaKind::kAudio) ? "opus/" : "h264/";
    for (const auto& a : m.attributes) {
        if (a.name != "rtpmap") continue;
        const auto tokens = Tokenize(a.value, ' ');
        if (tokens.size() >= 2 && tokens[1].size() >= codec.size() &&
            IEqual(tokens[1].substr(0, codec.size()), codec)) {
            const std::uint8_t pt = ParsePayloadType(tokens[0]);
            if (pt != 0) return pt;
        }
    }
    return 0;
}

void ParseRemoteMedia(const SdpMediaDescription& m, SdpRemoteMediaInfo* out) {
    if (out == nullptr) return;
    // mid 对媒体段与应用段都需要（answer 须按 mid 回显/对齐 m-line）。
    for (const auto& a : m.attributes) {
        if (a.name == "mid") {
            out->mid = a.value;
            break;
        }
    }
    out->is_application = StartsWith(m.media_name, "application ");
    // rejected 行在 answer 中回显首个 PT 占位，须在任何 early return 前赋值。
    out->first_payload_type = FirstPayloadFromMediaName(m.media_name);
    // RFC 3264：m= 端口为 0 表示该媒体已被远端拒绝；answer 须回显端口 0，
    // 不得为其创建 transceiver/receiver。
    if (ParseMediaPort(m.media_name) == 0) {
        out->rejected = true;
        out->direction = SdpDirection::kInactive;
        return;
    }
    if (out->is_application) {
        out->direction = SdpDirection::kSendRecv;
        return;
    }
    out->kind = ParseMediaKind(m.media_name);
    out->direction = ParseDirectionAttr(m.attributes);
    out->payload_type = SelectCodecPayloadType(m, out->kind);
    if (out->payload_type == 0) {
        // 远端未提供本端支持的 codec（如仅 VP8/PCMU）：必须以端口 0 回绝，
        // 不能把不支持的 PT 当 H264/Opus 应答。
        XRTC_LOGW("sdp: no supported codec in m-line '%s'",
                  m.media_name.c_str());
        out->rejected = true;
        out->direction = SdpDirection::kInactive;
        return;
    }
    out->ssrc = ExtractSsrcFromAttributes(m.attributes);

    bool nack_wildcard = false;
    std::vector<std::uint8_t> nack_payload_types;
    std::vector<std::uint8_t> rtx_pts;
    // fmtp 中出现的 (pt, apt) 对；事后与 rtx_pts 配对，SDP 属性顺序不具语义。
    std::vector<std::pair<std::uint8_t, std::uint8_t>> fmtp_apts;
    for (const auto& a : m.attributes) {
        if (a.name == "rtpmap") {
            const auto tokens = Tokenize(a.value, ' ');
            if (tokens.size() >= 2 && StartsWith(tokens[1], "rtx/")) {
                const std::uint8_t rtx_pt = ParsePayloadType(tokens[0]);
                if (rtx_pt != 0) rtx_pts.push_back(rtx_pt);
            }
        } else if (a.name == "fmtp") {
            const auto tokens = Tokenize(a.value, ' ');
            if (tokens.size() >= 2) {
                const auto apt_pos = tokens[1].find("apt=");
                if (apt_pos != std::string::npos) {
                    auto apt_str = tokens[1].substr(apt_pos + 4);
                    const auto semi = apt_str.find(';');
                    if (semi != std::string_view::npos) {
                        apt_str = apt_str.substr(0, semi);
                    }
                    const std::uint8_t pt = ParsePayloadType(tokens[0]);
                    const std::uint8_t apt = ParsePayloadType(apt_str);
                    if (pt != 0 && apt != 0) fmtp_apts.emplace_back(pt, apt);
                }
            }
        } else if (a.name == "ssrc-group") {
            const auto tokens = Tokenize(a.value, ' ');
            if (tokens.size() >= 3 && tokens[0] == "FID") {
                std::uint32_t media_ssrc = 0;
                std::uint32_t rtx_ssrc = 0;
                if (ParseUintStrict(tokens[1], 0xFFFFFFFFu, &media_ssrc) &&
                    ParseUintStrict(tokens[2], 0xFFFFFFFFu, &rtx_ssrc)) {
                    out->ssrc = media_ssrc;
                    out->rtx_ssrc = rtx_ssrc;
                }
            }
        } else if (a.name == "msid") {
            // m-line 级 a=msid:<stream_id> [<track_id>]（RFC 8830，
            // track 部分可选）；取首条，重复出现忽略。
            if (out->stream_id.empty()) {
                const auto sp = a.value.find(' ');
                if (sp == std::string::npos) {
                    out->stream_id = a.value;
                } else {
                    out->stream_id = a.value.substr(0, sp);
                    out->track_id = a.value.substr(sp + 1);
                }
            }
        } else if (a.name == "extmap") {
            const auto tokens = Tokenize(a.value, ' ');
            if (tokens.size() < 2) continue;
            std::uint32_t id_value = 0;
            if (!ParseUintStrict(tokens[0], 0xFFu, &id_value)) continue;
            const auto id = static_cast<std::uint8_t>(id_value);
            if (tokens[1] ==
                "http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time") {
                out->abs_send_time_ext_id = id;
            } else if (tokens[1] ==
                "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01") {
                out->twcc_ext_id = id;
            } else if (tokens[1] ==
                "http://www.webrtc.org/experiments/rtp-hdrext/abs-capture-time") {
                out->abs_capture_time_ext_id = id;
            }
        } else if (a.name == "rtcp-fb") {
            const auto tokens = Tokenize(a.value, ' ');
            // a=rtcp-fb:<pt|*> nack [pli]。只接受当前主媒体 PT 或通配符。
            if (tokens.size() >= 2 && tokens[1] == "nack") {
                if (tokens[0] == "*") nack_wildcard = true;
                else nack_payload_types.push_back(ParsePayloadType(tokens[0]));
            }
        }
    }
    // 多 codec offer 下 RTX 必须与选中的主 PT 配对（apt=<payload_type>）；
    // 无配对信息时退回首个 RTX PT 并回填其 apt。
    if (out->payload_type != 0) {
        for (const auto& [pt, apt] : fmtp_apts) {
            if (apt == out->payload_type &&
                std::find(rtx_pts.begin(), rtx_pts.end(), pt) !=
                    rtx_pts.end()) {
                out->rtx_payload_type = pt;
                out->rtx_apt_payload_type = apt;
                break;
            }
        }
    }
    if (out->rtx_payload_type == 0 && !rtx_pts.empty()) {
        out->rtx_payload_type = rtx_pts.front();
        for (const auto& [pt, apt] : fmtp_apts) {
            if (pt == out->rtx_payload_type) {
                out->rtx_apt_payload_type = apt;
                break;
            }
        }
    }
    out->nack_enabled = nack_wildcard ||
        std::find(nack_payload_types.begin(), nack_payload_types.end(),
                  out->payload_type) != nack_payload_types.end();
    // 视频没有可用 RTX 时不启用主动 NACK：xrtc 视频不重加密同序号 SRTP 包；
    // 音频走原始包重传（同明文同 IV 密文一致，接收端按重复包处理），只需对端
    // 声明 nack。
    if (out->kind != SdpMediaKind::kAudio) {
        out->nack_enabled = out->nack_enabled && out->rtx_payload_type != 0 &&
            out->rtx_ssrc != 0 && out->rtx_apt_payload_type == out->payload_type;
    }

    // 无 m-line 级 a=msid 时退回解析 a=ssrc:<ssrc> msid:<A> [<B>]。
    if (out->stream_id.empty()) {
        for (const auto& a : m.attributes) {
            if (a.name != "ssrc") continue;
            const auto pos = a.value.find(" msid:");
            if (pos == std::string::npos) continue;
            const std::string rest = a.value.substr(pos + 6);
            const auto sp = rest.find(' ');
            if (sp == std::string::npos) {
                out->stream_id = rest;
            } else {
                out->stream_id = rest.substr(0, sp);
                out->track_id = rest.substr(sp + 1);
            }
            break;
        }
    }
}

}  // namespace

bool ParseCandidateLine(const std::string& value, IceCandidateInfo* out_candidate) {
    if (out_candidate == nullptr) return false;
    // 字段：foundation comp proto priority address port typ type ...
    auto tokens = Tokenize(value, ' ');
    if (tokens.size() < 8) return false;
    if (!IEqual(tokens[2], "udp") && !IEqual(tokens[2], "UDP")) {
        return false;
    }
    if (!IEqual(tokens[6], "typ")) {
        return false;
    }
    std::string addr_str(tokens[4]);
    SocketAddress sa;
    if (!ParseIpAddress(addr_str, &sa)) {
        return false;
    }
    std::uint32_t component = 0;
    std::uint32_t port = 0;
    std::uint32_t priority = 0;
    // 实现仅支持 component 1（RTP，rtcp-mux）；其它 component 直接拒绝，
    // 避免把不支持的 component 纳入候选对。
    if (!ParseUintStrict(tokens[1], 0xFFu, &component) || component != 1) {
        return false;
    }
    if (!ParseUintStrict(tokens[5], 0xFFFFu, &port) || port == 0) {
        return false;
    }
    if (!ParseUintStrict(tokens[3], 0xFFFFFFFFu, &priority)) {
        return false;
    }
    sa.port = static_cast<std::uint16_t>(port);

    IceCandidateInfo c;
    c.foundation = std::string(tokens[0]);
    c.component = static_cast<std::uint8_t>(component);
    c.priority = priority;
    c.address = sa;
    if (!ParseCandidateType(tokens[7], &c.type)) {
        return false;
    }
    *out_candidate = std::move(c);
    return true;
}

bool ExtractRemoteSdpInfo(const SdpDescription& sdp,
                          SdpRemoteDescriptionInfo* out) {
    if (out == nullptr) return false;
    *out = SdpRemoteDescriptionInfo{};
    // 先取会话级默认传输属性，再由首个未被拒绝的媒体段属性覆盖（BUNDLE 下共享同一传输）。
    ScanAttributes(sdp.session_attributes, /*allow_override=*/true,
                   /*collect_candidates=*/true, out);
    bool active_media_transport_locked = false;
    for (const auto& m : sdp.media_descriptions) {
        SdpRemoteMediaInfo media;
        ParseRemoteMedia(m, &media);
        if (!media.rejected) {
            ScanAttributes(m.attributes,
                           /*allow_override=*/!active_media_transport_locked,
                           /*collect_candidates=*/true, out);
            active_media_transport_locked = true;
        } else {
            // 已拒绝的 m-line 不覆盖 active 传输的 setup/ufrag/fingerprint。
            ScanAttributes(m.attributes, /*allow_override=*/false,
                           /*collect_candidates=*/false, out);
        }
        out->media.push_back(media);
    }
    if (out->ice_ufrag.empty() || out->ice_pwd.empty()) {
        XRTC_LOGW("sdp: remote missing ice-ufrag/ice-pwd");
        return false;
    }
    if (out->fingerprint_value.empty()) {
        XRTC_LOGW("sdp: remote missing fingerprint");
        return false;
    }
    return true;
}

SdpDirection MakeAnswerMediaLine(const SdpRemoteMediaInfo& remote,
                                 const SdpAnswerLineInput& local,
                                 SdpMediaLineOptions* out_line) {
    if (out_line == nullptr) return SdpDirection::kInactive;
    if (remote.rejected) {
        // 已拒绝的 m-line：不参与方向协商，answer 以端口 0 回绝。
        out_line->kind = remote.kind;
        out_line->mid = remote.mid;
        out_line->direction = SdpDirection::kInactive;
        return SdpDirection::kInactive;
    }
    const SdpDirection answer_dir =
        IntersectAnswerDirection(remote.direction, local.local_direction);
    // 只有协商方向含发送时才对外公布 SSRC；否则置 0，生成端省略 a=ssrc。
    const bool sends = SdpDirectionSends(answer_dir);
    out_line->kind = remote.kind;
    out_line->direction = answer_dir;
    out_line->mid = remote.mid;
    out_line->ssrc = sends ? local.ssrc : 0;
    out_line->rtx_ssrc = sends ? local.rtx_ssrc : 0;
    out_line->stream_id = local.stream_id;
    out_line->track_id = local.track_id;
    return answer_dir;
}

bool BuildOfferSdp(const SdpBuildOptions& opt, std::string* out_sdp) {
    if (out_sdp == nullptr) return false;
    if (opt.ice_ufrag.empty() || opt.ice_pwd.empty() ||
        opt.fingerprint_value.empty()) {
        XRTC_LOGE("sdp: offer missing ufrag/pwd/fingerprint");
        return false;
    }
    if (opt.media_lines.empty()) {
        XRTC_LOGE("sdp: offer has no transceiver");
        return false;
    }

    std::ostringstream os;
    os << "v=0\r\n"
       << "o=- 4611686018427387903 2 IN IP4 0.0.0.0\r\n"
       << "s=-\r\n"
       << "t=0 0\r\n";

    // BUNDLE：列出所有 mid。
    os << "a=group:BUNDLE";
    for (std::size_t i = 0; i < opt.media_lines.size(); ++i) {
        os << " " << OfferMidAt(opt, i);
    }
    if (opt.include_data_channel) {
        os << " " << opt.media_lines.size();
    }
    os << "\r\n";
    os << "a=msid-semantic: WMS\r\n";

    for (std::size_t i = 0; i < opt.media_lines.size(); ++i) {
        const SdpMediaLineOptions& line = opt.media_lines[i];
        const bool is_video = (line.kind == SdpMediaKind::kVideo);
        const std::uint8_t pt = is_video ? kRtpPtH264 : kRtpPtOpus;
        const std::uint8_t rtx_pt = kRtpPtH264Rtx;
        const char* media = is_video ? "video" : "audio";
        // 音频使用原始包重传，不协商 RTX。
        const std::uint32_t rtx_ssrc = is_video ? line.rtx_ssrc : 0;

        os << "m=" << media << " 9 UDP/TLS/RTP/SAVPF " << static_cast<int>(pt);
        if (rtx_ssrc != 0) {
            os << " " << static_cast<int>(rtx_pt);
        }
        os << "\r\n";
        os << "c=IN IP4 0.0.0.0\r\n";
        os << "a=rtcp:9 IN IP4 0.0.0.0\r\n";

        // ICE / DTLS 头。
        EmitTransportHeader(os, opt, "actpass", OfferMidAt(opt, i));
        const SdpDirection local_direction = line.direction;
        os << "a=" << DirectionName(local_direction) << "\r\n";
        // msid 身份（RFC 8830）：优先显式 stream_id/track_id，退回 cname/"trackN"。
        const std::string cname =
            opt.cname.empty() ? std::string("xrtc") : opt.cname;
        const std::string stream_id = OfferStreamIdAt(opt, i, cname);
        const std::string track_id = OfferTrackIdAt(opt, i);
        // 发送方向（sendrecv/sendonly）输出 m-line 级 a=msid 行。
        if (SdpDirectionSends(local_direction)) {
            os << "a=msid:" << stream_id << " " << track_id << "\r\n";
        }
        os << "a=rtcp-mux\r\n";

        if (is_video) {
            os << "a=rtpmap:" << static_cast<int>(pt) << " H264/90000\r\n";
            os << "a=rtcp-fb:" << static_cast<int>(pt) << " nack\r\n";
            os << "a=rtcp-fb:" << static_cast<int>(pt) << " nack pli\r\n";
            os << "a=rtcp-fb:" << static_cast<int>(pt) << " goog-remb\r\n";
            const bool twcc_off = TwccDisabledByEnv();
            if (!twcc_off) {
                os << "a=rtcp-fb:" << static_cast<int>(pt) << " transport-cc\r\n";
            }
            os << "a=fmtp:" << static_cast<int>(pt)
               << " level-asymmetry-allowed=1;packetization-mode=1;"
                  "profile-level-id=42e01f\r\n";
            if (rtx_ssrc != 0) {
                os << "a=rtpmap:" << static_cast<int>(rtx_pt) << " rtx/90000\r\n";
                os << "a=fmtp:" << static_cast<int>(rtx_pt)
                   << " apt=" << static_cast<int>(pt) << "\r\n";
            }
            os << "a=extmap:" << static_cast<int>(kExtIdAbsSendTime)
               << " http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time\r\n";
            if (!twcc_off) {
                os << "a=extmap:" << static_cast<int>(kExtIdTwcc)
                   << " http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n";
            }
            os << "a=extmap:" << static_cast<int>(kExtIdAbsCaptureTime)
               << " http://www.webrtc.org/experiments/rtp-hdrext/abs-capture-time\r\n";
            // simulcast：发送方向且配置了多层时输出 RFC 8853 rid/simulcast。
            if (!line.simulcast_layers.empty() &&
                SdpDirectionSends(local_direction)) {
                EmitSimulcastRidLines(os, line.simulcast_layers);
            }
        } else {
            os << "a=rtpmap:" << static_cast<int>(pt) << " opus/48000/2\r\n";
            os << "a=rtcp-fb:" << static_cast<int>(pt) << " nack\r\n";
            const bool twcc_off = TwccDisabledByEnv();
            if (!twcc_off) {
                os << "a=rtcp-fb:" << static_cast<int>(pt) << " transport-cc\r\n";
                os << "a=extmap:" << static_cast<int>(kExtIdTwcc)
                   << " http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n";
            }
            os << "a=fmtp:" << static_cast<int>(pt) << " minptime=10;useinbandfec=1\r\n";
        }

        // SSRC 描述（recvonly/inactive 的 transceiver 无发送引擎，ssrc 为 0，跳过）。
        if (is_video && !line.simulcast_layers.empty() &&
            SdpDirectionSends(local_direction)) {
            EmitSimulcastSsrcBlock(os, line.simulcast_layers, cname, stream_id,
                                   track_id);
        } else if (line.ssrc != 0) {
            const std::uint32_t ssrc = line.ssrc;
            if (rtx_ssrc != 0) {
                os << "a=ssrc-group:FID " << ssrc << " " << rtx_ssrc << "\r\n";
            }
            EmitSsrcLines(os, ssrc, cname, stream_id, track_id);
            if (rtx_ssrc != 0) {
                EmitSsrcLines(os, rtx_ssrc, cname, stream_id, track_id);
            }
        }

        // 候选行（一阶段仅 host）。
        EmitCandidates(os, opt.local_candidates);
    }

    if (opt.include_data_channel) {
        EmitApplicationMLine(os, opt, "actpass",
                             std::to_string(opt.media_lines.size()));
    }

    *out_sdp = os.str();
    return true;
}

bool BuildAnswerSdp(const SdpBuildOptions& opt,
                    const SdpRemoteDescriptionInfo& remote,
                    std::string* out_sdp) {
    if (out_sdp == nullptr) return false;
    if (opt.ice_ufrag.empty() || opt.ice_pwd.empty() ||
        opt.fingerprint_value.empty()) {
        XRTC_LOGE("sdp: answer missing ufrag/pwd/fingerprint");
        return false;
    }
    if (remote.media.empty()) {
        XRTC_LOGE("sdp: answer missing remote media");
        return false;
    }

    std::ostringstream os;
    os << "v=0\r\n"
       << "o=- 4611686018427387903 2 IN IP4 0.0.0.0\r\n"
       << "s=-\r\n"
       << "t=0 0\r\n";

    // a=group:BUNDLE：声明所有 m= 媒体行复用同一条传输通道
    // （同一个 DTLS/ICE 五元组），后面列出每个媒体的 mid 作为标识。
    // RFC 5888：被拒绝（端口 0）的 m-line 不得出现在 BUNDLE 组里。
    bool bundle_first = true;
    std::string bundle_line;
    for (std::size_t i = 0; i < remote.media.size(); ++i) {
        if (remote.media[i].rejected) continue;
        bundle_line += bundle_first ? "a=group:BUNDLE " : " ";
        bundle_line += RemoteMidAt(remote, i);
        bundle_first = false;
    }
    if (!bundle_line.empty()) {
        os << bundle_line << "\r\n";
    }
    os << "a=msid-semantic: WMS\r\n";

    const char* answer_setup =
        (remote.setup == SdpDtlsSetupRole::kActive) ? "passive" : "active";

    for (std::size_t i = 0; i < remote.media.size(); ++i) {
        const auto& media_info = remote.media[i];
        if (media_info.is_application) {
            if (media_info.rejected) {
                // RFC 3264：以端口 0 回绝已拒绝/不支持的应用段。
                os << "m=application 0 UDP/DTLS/SCTP webrtc-datachannel\r\n";
                os << "c=IN IP4 0.0.0.0\r\n";
                os << "a=mid:" << RemoteMidAt(remote, i) << "\r\n";
                continue;
            }
            EmitApplicationMLine(os, opt, answer_setup, RemoteMidAt(remote, i));
            continue;
        }
        if (media_info.rejected) {
            // RFC 3264：以端口 0 回绝；回显 offer 声明的首个 PT 占位。
            const char* media =
                (media_info.kind == SdpMediaKind::kVideo) ? "video" : "audio";
            os << "m=" << media << " 0 UDP/TLS/RTP/SAVPF "
               << static_cast<int>(media_info.first_payload_type) << "\r\n";
            os << "c=IN IP4 0.0.0.0\r\n";
            os << "a=mid:" << RemoteMidAt(remote, i) << "\r\n";
            continue;
        }
        const bool is_video = (media_info.kind == SdpMediaKind::kVideo);
        const std::uint8_t pt = media_info.payload_type != 0
            ? media_info.payload_type
            : (is_video ? kRtpPtH264 : kRtpPtOpus);
        const std::uint8_t rtx_pt = media_info.rtx_payload_type;
        const char* media = is_video ? "video" : "audio";
        // 本地行参数由调用方按 remote.media 下标对齐填充（answer 侧经
        // MakeAnswerMediaLine 生成，direction 已是协商后的最终方向）。
        const SdpMediaLineOptions* line =
            (i < opt.media_lines.size()) ? &opt.media_lines[i] : nullptr;
        const std::uint32_t ssrc = line != nullptr ? line->ssrc : 0;
        const std::uint32_t rtx_ssrc = line != nullptr ? line->rtx_ssrc : 0;

        os << "m=" << media << " 9 UDP/TLS/RTP/SAVPF " << static_cast<int>(pt);
        if (is_video && rtx_pt != 0 && rtx_ssrc != 0) {
            os << " " << static_cast<int>(rtx_pt);
        }
        os << "\r\n";
        os << "c=IN IP4 0.0.0.0\r\n";
        os << "a=rtcp:9 IN IP4 0.0.0.0\r\n";
        EmitTransportHeader(os, opt, answer_setup, RemoteMidAt(remote, i));
        // 行缺失的兜底沿用旧语义：按本地 recvonly 与远端方向求交。
        const SdpDirection answer_dir =
            line != nullptr
                ? line->direction
                : IntersectAnswerDirection(media_info.direction,
                                           SdpDirection::kRecvOnly);
        os << "a=" << DirectionName(answer_dir) << "\r\n";
        // msid 身份（RFC 8830）：优先显式 stream_id/track_id，退回 cname/"trackN"。
        const std::string cname =
            opt.cname.empty() ? std::string("xrtc") : opt.cname;
        const std::string stream_id = OfferStreamIdAt(opt, i, cname);
        const std::string track_id = OfferTrackIdAt(opt, i);
        // answer 含发送方向（sendrecv/sendonly）时输出 m-line 级 a=msid 行。
        if (SdpDirectionSends(answer_dir)) {
            os << "a=msid:" << stream_id << " " << track_id << "\r\n";
        }
        os << "a=rtcp-mux\r\n";

        if (is_video) {
            os << "a=rtpmap:" << static_cast<int>(pt) << " H264/90000\r\n";
            if (media_info.nack_enabled) {
                os << "a=rtcp-fb:" << static_cast<int>(pt) << " nack\r\n";
                os << "a=rtcp-fb:" << static_cast<int>(pt) << " nack pli\r\n";
            }
            os << "a=rtcp-fb:" << static_cast<int>(pt) << " goog-remb\r\n";
            os << "a=rtcp-fb:" << static_cast<int>(pt) << " transport-cc\r\n";
            os << "a=fmtp:" << static_cast<int>(pt)
               << " level-asymmetry-allowed=1;packetization-mode=1;"
                  "profile-level-id=42e01f\r\n";
            if (rtx_pt != 0 && rtx_ssrc != 0) {
                os << "a=rtpmap:" << static_cast<int>(rtx_pt) << " rtx/90000\r\n";
                os << "a=fmtp:" << static_cast<int>(rtx_pt)
                   << " apt=" << static_cast<int>(pt) << "\r\n";
            }
            if (media_info.abs_send_time_ext_id != 0) {
                os << "a=extmap:" << static_cast<int>(media_info.abs_send_time_ext_id)
                   << " http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time\r\n";
            }
            if (media_info.twcc_ext_id != 0) {
                os << "a=extmap:" << static_cast<int>(media_info.twcc_ext_id)
                   << " http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n";
            }
            if (media_info.abs_capture_time_ext_id != 0) {
                os << "a=extmap:" << static_cast<int>(media_info.abs_capture_time_ext_id)
                   << " http://www.webrtc.org/experiments/rtp-hdrext/abs-capture-time\r\n";
            }
            // simulcast：本端协商结果含发送方向且配置了多层时输出。
            if (line != nullptr && !line->simulcast_layers.empty() &&
                SdpDirectionSends(answer_dir)) {
                EmitSimulcastRidLines(os, line->simulcast_layers);
            }
        } else {
            os << "a=rtpmap:" << static_cast<int>(pt) << " opus/48000/2\r\n";
            if (media_info.nack_enabled) {
                os << "a=rtcp-fb:" << static_cast<int>(pt) << " nack\r\n";
            }
            os << "a=rtcp-fb:" << static_cast<int>(pt) << " transport-cc\r\n";
            os << "a=fmtp:" << static_cast<int>(pt) << " minptime=10;useinbandfec=1\r\n";
            if (media_info.twcc_ext_id != 0) {
                os << "a=extmap:" << static_cast<int>(media_info.twcc_ext_id)
                   << " http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n";
            }
        }

        if (is_video && line != nullptr && !line->simulcast_layers.empty() &&
            SdpDirectionSends(answer_dir)) {
            EmitSimulcastSsrcBlock(os, line->simulcast_layers, cname, stream_id,
                                   track_id);
        } else if (ssrc != 0) {
            if (is_video && rtx_ssrc != 0 && rtx_pt != 0) {
                os << "a=ssrc-group:FID " << ssrc << " " << rtx_ssrc << "\r\n";
            }
            EmitSsrcLines(os, ssrc, cname, stream_id, track_id);
            if (is_video && rtx_ssrc != 0 && rtx_pt != 0) {
                EmitSsrcLines(os, rtx_ssrc, cname, stream_id, track_id);
            }
        }

        EmitCandidates(os, opt.local_candidates);
    }

    *out_sdp = os.str();
    return true;
}

}  // namespace xrtc
