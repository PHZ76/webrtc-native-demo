// sdp_negotiation.c — WebRTC SDP 协商实现。

#include "sdp/sdp_negotiation.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ice/ice_utils.h"
#include "platform/plat_socket.h"
#include "util/log.h"

// ============================================================================
// 文本辅助（XrtcSdpStr：指针 + 长度，不以 NUL 结尾）
// ============================================================================

static char sdp_tolower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c | 0x20) : c;
}

static bool str_eq(XrtcSdpStr s, const char *lit) {
    const size_t n = strlen(lit);
    return s.len == n && memcmp(s.data, lit, n) == 0;
}

// 大小写不敏感地与字面量比较（字面量视为小写/原样均可）。
static bool str_ieq(XrtcSdpStr s, const char *lit) {
    const size_t n = strlen(lit);
    if (s.len != n)
        return false;
    for (uint32_t i = 0; i < s.len; ++i) {
        if (sdp_tolower(s.data[i]) != sdp_tolower(lit[i]))
            return false;
    }
    return true;
}

static bool str_starts_with(XrtcSdpStr s, const char *prefix) {
    const size_t n = strlen(prefix);
    return s.len >= n && memcmp(s.data, prefix, n) == 0;
}

static bool str_istarts_with(XrtcSdpStr s, const char *prefix) {
    const size_t n = strlen(prefix);
    if (s.len < n)
        return false;
    for (uint32_t i = 0; i < n; ++i) {
        if (sdp_tolower(s.data[i]) != sdp_tolower(prefix[i]))
            return false;
    }
    return true;
}

// 在 s 中查找子串，返回指向命中位置的指针；未命中返回 NULL。
static const char *str_find(XrtcSdpStr s, const char *needle) {
    const size_t n = strlen(needle);
    if (n == 0 || s.len < n)
        return NULL;
    for (uint32_t i = 0; i + n <= s.len; ++i) {
        if (memcmp(s.data + i, needle, n) == 0)
            return s.data + i;
    }
    return NULL;
}

static XrtcSdpStr str_make(const char *data, uint32_t len) {
    XrtcSdpStr s;
    s.data = data;
    s.len = len;
    return s;
}

// 按空格切分：空串产生一个空 token，结尾分隔符产生一个尾部空 token。
typedef struct SdpTokens {
    const char *cur;
    const char *end;
} SdpTokens;

static void tok_init(SdpTokens *t, XrtcSdpStr s) {
    t->cur = s.data;
    t->end = s.data + s.len;
}

static bool tok_next(SdpTokens *t, XrtcSdpStr *out) {
    if (t->cur > t->end)
        return false;
    const char *sp =
        (const char *)memchr(t->cur, ' ', (size_t)(t->end - t->cur));
    if (sp == NULL) {
        out->data = t->cur;
        out->len = (uint32_t)(t->end - t->cur);
        t->cur = t->end + 1;
        return true;
    }
    out->data = t->cur;
    out->len = (uint32_t)(sp - t->cur);
    t->cur = sp + 1;
    return true;
}

// 完整十进制解析并做范围检查；拒绝空串、部分数字（"123abc"）和溢出。
static bool parse_uint_strict(XrtcSdpStr v, uint32_t max, uint32_t *out) {
    if (v.len == 0 || out == NULL)
        return false;
    uint64_t value = 0;
    for (uint32_t i = 0; i < v.len; ++i) {
        const char c = v.data[i];
        if (c < '0' || c > '9')
            return false;
        value = value * 10 + (uint32_t)(c - '0');
        if (value > max)
            return false;
    }
    *out = (uint32_t)value;
    return true;
}

// 纯十进制 PT 解析；非法或越界返回 0。
static uint8_t parse_pt(XrtcSdpStr v) {
    if (v.len == 0)
        return 0;
    uint32_t pt = 0;
    for (uint32_t i = 0; i < v.len; ++i) {
        const char c = v.data[i];
        if (c < '0' || c > '9')
            return 0;
        pt = pt * 10u + (uint32_t)(c - '0');
        if (pt > 0xFFu)
            return 0;
    }
    return (uint8_t)pt;
}

// 拷贝 XrtcSdpStr 到固定容量缓冲（NUL 结尾），超长截断并告警。
static void copy_str(char *dst, uint32_t cap, XrtcSdpStr s) {
    uint32_t n = s.len;
    if (n >= cap) {
        XRTC_LOGW("sdp: string truncated (%u >= cap %u)", s.len, cap);
        n = cap - 1;
    }
    memcpy(dst, s.data, n);
    dst[n] = '\0';
}

// ============================================================================
// SDP 输出 writer（固定缓冲；溢出置标记，整体失败）
// ============================================================================

typedef struct SdpWriter {
    char *buf;
    uint32_t cap;
    uint32_t len;
    bool overflow;
} SdpWriter;

static void sdpw_init(SdpWriter *w, char *buf, uint32_t cap) {
    w->buf = buf;
    w->cap = cap;
    w->len = 0;
    w->overflow = false;
    if (cap > 0)
        buf[0] = '\0';
}

static void sdpw_puts(SdpWriter *w, const char *s) {
    if (w->overflow)
        return;
    const size_t n = strlen(s);
    if (n >= w->cap - w->len) {
        w->overflow = true;
        return;
    }
    memcpy(w->buf + w->len, s, n + 1);
    w->len += (uint32_t)n;
}

static void sdpw_printf(SdpWriter *w, const char *fmt, ...) {
    if (w->overflow)
        return;
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(w->buf + w->len, w->cap - w->len, fmt, ap);
    va_end(ap);
    if (n < 0 || (uint32_t)n >= w->cap - w->len) {
        w->overflow = true;
        return;
    }
    w->len += (uint32_t)n;
}

// ============================================================================
// 诊断开关与常量
// ============================================================================

// 诊断开关：XRTC_DISABLE_TWCC=1 时 offer 不协商 transport-cc（A/B 对照：
// 对端 Chrome 失去 TWCC 反馈后退回 REMB 驱动，用于定位反馈链路问题）。
static bool twcc_disabled_by_env(void) {
    static int cached = -1;
    if (cached < 0) {
        const char *v = getenv("XRTC_DISABLE_TWCC");
        cached = (v != NULL && v[0] == '1') ? 1 : 0;
    }
    return cached != 0;
}

static const char kExtUriAbsSendTime[] =
    "http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time";
static const char kExtUriTwcc[] =
    "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01";
static const char kExtUriAbsCaptureTime[] =
    "http://www.webrtc.org/experiments/rtp-hdrext/abs-capture-time";

// 解析中间表容量上限。
#define SDP_MAX_RTX_PTS 16
#define SDP_MAX_FMTP_APTS 16
#define SDP_MAX_NACK_PTS 16

// ============================================================================
// 远端解析
// ============================================================================

// 仅支持 host/srflx/prflx；TURN relay 与未知（含拼写错误的）type 一律拒绝，
// 避免把不支持的候选伪装成 host 进入检查路径。
static bool parse_candidate_type(XrtcSdpStr value, XrtcIceCandidateType *out) {
    if (str_ieq(value, "host")) {
        *out = XRTC_ICE_CANDIDATE_HOST;
        return true;
    }
    if (str_ieq(value, "srflx")) {
        *out = XRTC_ICE_CANDIDATE_SRFLX;
        return true;
    }
    if (str_ieq(value, "prflx")) {
        *out = XRTC_ICE_CANDIDATE_PRFLX;
        return true;
    }
    return false;
}

// 处理 "a=fingerprint:sha-256 AA:BB:..." 形式。
static void parse_fingerprint(XrtcSdpStr value, XrtcSdpRemoteInfo *out) {
    const char *sp = (const char *)memchr(value.data, ' ', value.len);
    if (sp == NULL)
        return;
    copy_str(out->fingerprint_alg, sizeof(out->fingerprint_alg),
             str_make(value.data, (uint32_t)(sp - value.data)));
    copy_str(out->fingerprint_value, sizeof(out->fingerprint_value),
             str_make(sp + 1, (uint32_t)(value.data + value.len - (sp + 1))));
}

static XrtcSdpDtlsSetupRole parse_setup(XrtcSdpStr value) {
    if (str_eq(value, "active"))
        return XRTC_SDP_SETUP_ACTIVE;
    if (str_eq(value, "passive"))
        return XRTC_SDP_SETUP_PASSIVE;
    return XRTC_SDP_SETUP_ACTPASS;
}

static void scan_attributes(const XrtcSdpAttribute *attrs, uint32_t count,
                            XrtcSdpRemoteInfo *out) {
    for (uint32_t i = 0; i < count; ++i) {
        const XrtcSdpAttribute *a = &attrs[i];
        if (str_eq(a->name, "ice-ufrag")) {
            if (out->ice_ufrag[0] == '\0')
                copy_str(out->ice_ufrag, sizeof(out->ice_ufrag), a->value);
        } else if (str_eq(a->name, "ice-pwd")) {
            if (out->ice_pwd[0] == '\0')
                copy_str(out->ice_pwd, sizeof(out->ice_pwd), a->value);
        } else if (str_eq(a->name, "fingerprint")) {
            if (out->fingerprint_value[0] == '\0')
                parse_fingerprint(a->value, out);
        } else if (str_eq(a->name, "setup")) {
            out->setup = parse_setup(a->value);
        } else if (str_eq(a->name, "ice-lite")) {
            out->ice_lite = true;
        } else if (str_eq(a->name, "candidate")) {
            if (out->candidate_count >= XRTC_SDP_MAX_CANDIDATES) {
                XRTC_LOGW("sdp: remote candidates exceed limit, ignoring");
                continue;
            }
            // candidate 行解析接口要求 NUL 结尾；拷贝到栈缓冲。
            char line[256];
            if (a->value.len >= sizeof(line)) {
                XRTC_LOGW("sdp: candidate line too long, ignoring");
                continue;
            }
            memcpy(line, a->value.data, a->value.len);
            line[a->value.len] = '\0';
            XrtcIceCandidateInfo *c = &out->candidates[out->candidate_count];
            if (xrtc_sdp_parse_candidate_line(line, c))
                ++out->candidate_count;
        }
    }
}

// 扫描属性列表，返回首个 a=ssrc:<num> 中的 SSRC 值；无则返回 0。
static uint32_t extract_ssrc_from_attributes(const XrtcSdpAttribute *attrs,
                                             uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) {
        const XrtcSdpAttribute *a = &attrs[i];
        if (!str_eq(a->name, "ssrc") || a->value.len == 0)
            continue;
        const char *sp = (const char *)memchr(a->value.data, ' ', a->value.len);
        const XrtcSdpStr num_str =
            sp == NULL
                ? a->value
                : str_make(a->value.data, (uint32_t)(sp - a->value.data));
        uint32_t val = 0;
        if (parse_uint_strict(num_str, 0xFFFFFFFFu, &val) && val > 0)
            return val;
    }
    return 0;
}

static XrtcSdpDirection parse_direction_attr(const XrtcSdpAttribute *attrs,
                                             uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) {
        if (str_eq(attrs[i].name, "sendonly"))
            return XRTC_SDP_DIR_SENDONLY;
        if (str_eq(attrs[i].name, "recvonly"))
            return XRTC_SDP_DIR_RECVONLY;
        if (str_eq(attrs[i].name, "inactive"))
            return XRTC_SDP_DIR_INACTIVE;
        if (str_eq(attrs[i].name, "sendrecv"))
            return XRTC_SDP_DIR_SENDRECV;
    }
    return XRTC_SDP_DIR_SENDRECV;
}

static const char *direction_name(XrtcSdpDirection direction) {
    switch (direction) {
    case XRTC_SDP_DIR_SENDONLY:
        return "sendonly";
    case XRTC_SDP_DIR_RECVONLY:
        return "recvonly";
    case XRTC_SDP_DIR_INACTIVE:
        return "inactive";
    case XRTC_SDP_DIR_SENDRECV:
    default:
        return "sendrecv";
    }
}

// 计算远端 Offer 方向与本地能力方向在 Answer 中的交集。
static XrtcSdpDirection intersect_answer_direction(XrtcSdpDirection remote,
                                                   XrtcSdpDirection local) {
    if (remote == XRTC_SDP_DIR_INACTIVE || local == XRTC_SDP_DIR_INACTIVE)
        return XRTC_SDP_DIR_INACTIVE;
    const bool remote_sends =
        remote == XRTC_SDP_DIR_SENDONLY || remote == XRTC_SDP_DIR_SENDRECV;
    const bool remote_recvs =
        remote == XRTC_SDP_DIR_RECVONLY || remote == XRTC_SDP_DIR_SENDRECV;
    const bool local_sends =
        local == XRTC_SDP_DIR_SENDONLY || local == XRTC_SDP_DIR_SENDRECV;
    const bool local_recvs =
        local == XRTC_SDP_DIR_RECVONLY || local == XRTC_SDP_DIR_SENDRECV;
    const bool answer_sends = local_sends && remote_recvs;
    const bool answer_recvs = local_recvs && remote_sends;
    if (answer_sends && answer_recvs)
        return XRTC_SDP_DIR_SENDRECV;
    if (answer_sends)
        return XRTC_SDP_DIR_SENDONLY;
    if (answer_recvs)
        return XRTC_SDP_DIR_RECVONLY;
    return XRTC_SDP_DIR_INACTIVE;
}

static XrtcSdpMediaKind parse_media_kind(XrtcSdpStr media_name) {
    if (str_starts_with(media_name, "audio "))
        return XRTC_SDP_MEDIA_AUDIO;
    return XRTC_SDP_MEDIA_VIDEO;
}

// 取 media_name 第 index 个空格分隔的 token；不足返回 false。
static bool media_name_token(XrtcSdpStr media_name, uint32_t index,
                             XrtcSdpStr *out) {
    SdpTokens t;
    tok_init(&t, media_name);
    XrtcSdpStr tok = {NULL, 0};
    for (uint32_t i = 0; i <= index; ++i) {
        if (!tok_next(&t, &tok))
            return false;
    }
    *out = tok;
    return true;
}

static uint8_t first_payload_from_media_name(XrtcSdpStr media_name) {
    XrtcSdpStr tok;
    if (!media_name_token(media_name, 3, &tok))
        return 0;
    return parse_pt(tok);
}

// 解析 m=<media> <port>[/<count>] <proto> <pts...> 的端口（忽略过时的
// /count 后缀）；解析失败按 0 处理（视为已拒绝）。
static uint16_t parse_media_port(XrtcSdpStr media_name) {
    XrtcSdpStr port_str;
    if (!media_name_token(media_name, 1, &port_str))
        return 0;
    const char *slash =
        (const char *)memchr(port_str.data, '/', port_str.len);
    if (slash != NULL)
        port_str.len = (uint32_t)(slash - port_str.data);
    uint32_t port = 0;
    if (!parse_uint_strict(port_str, 0xFFFFu, &port))
        return 0;
    return (uint16_t)port;
}

// 按本端支持的 codec 从 a=rtpmap 中选择主 PT。远端可能把不支持的 codec
// （如 VP8/AV1）排在 m= 首位，直接取第一个 PT 会把该 PT 当 H264/Opus 应答，
// 导致媒体无法互通。找不到支持的 codec 时返回 0（调用方必须回绝该 m-line，
// 不能回退到首个 PT）。
static uint8_t select_codec_payload_type(const XrtcSdpMediaDescription *m,
                                         XrtcSdpMediaKind kind) {
    const char *codec = (kind == XRTC_SDP_MEDIA_AUDIO) ? "opus/" : "h264/";
    for (uint32_t i = 0; i < m->attribute_count; ++i) {
        const XrtcSdpAttribute *a = &m->attributes[i];
        if (!str_eq(a->name, "rtpmap"))
            continue;
        SdpTokens t;
        tok_init(&t, a->value);
        XrtcSdpStr pt_tok, codec_tok;
        if (!tok_next(&t, &pt_tok) || !tok_next(&t, &codec_tok))
            continue;
        if (str_istarts_with(codec_tok, codec)) {
            const uint8_t pt = parse_pt(pt_tok);
            if (pt != 0)
                return pt;
        }
    }
    return 0;
}

static bool pt_list_contains(const uint8_t *list, uint32_t count, uint8_t pt) {
    for (uint32_t i = 0; i < count; ++i) {
        if (list[i] == pt)
            return true;
    }
    return false;
}

static void parse_remote_media(const XrtcSdpMediaDescription *m,
                               XrtcSdpRemoteMediaInfo *out) {
    if (out == NULL)
        return;
    // mid 对媒体段与应用段都需要（answer 须按 mid 回显/对齐 m-line）。
    for (uint32_t i = 0; i < m->attribute_count; ++i) {
        if (str_eq(m->attributes[i].name, "mid")) {
            copy_str(out->mid, sizeof(out->mid), m->attributes[i].value);
            break;
        }
    }
    out->is_application = str_starts_with(m->media_name, "application ");
    // rejected 行在 answer 中回显首个 PT/媒体类型占位，须在任何 early
    // return 前赋值（否则 video 拒绝行会被当成 audio 回显）。
    out->first_payload_type = first_payload_from_media_name(m->media_name);
    out->kind = parse_media_kind(m->media_name);
    // RFC 3264：m= 端口为 0 表示该媒体已被远端拒绝；answer 须回显端口 0，
    // 不得为其创建 transceiver/receiver。
    if (parse_media_port(m->media_name) == 0) {
        out->rejected = true;
        out->direction = XRTC_SDP_DIR_INACTIVE;
        return;
    }
    if (out->is_application) {
        out->direction = XRTC_SDP_DIR_SENDRECV;
        return;
    }
    out->direction = parse_direction_attr(m->attributes, m->attribute_count);
    out->payload_type = select_codec_payload_type(m, out->kind);
    if (out->payload_type == 0) {
        // 远端未提供本端支持的 codec（如仅 VP8/PCMU）：必须以端口 0 回绝，
        // 不能把不支持的 PT 当 H264/Opus 应答。
        char name_log[80];
        copy_str(name_log, sizeof(name_log), m->media_name);
        XRTC_LOGW("sdp: no supported codec in m-line '%s'", name_log);
        out->rejected = true;
        out->direction = XRTC_SDP_DIR_INACTIVE;
        return;
    }
    out->ssrc = extract_ssrc_from_attributes(m->attributes, m->attribute_count);

    bool nack_wildcard = false;
    uint8_t nack_pts[SDP_MAX_NACK_PTS];
    uint32_t nack_pt_count = 0;
    uint8_t rtx_pts[SDP_MAX_RTX_PTS];
    uint32_t rtx_pt_count = 0;
    // fmtp 中出现的 (pt, apt) 对；事后与 rtx_pts 配对，SDP 属性顺序不具语义。
    uint8_t fmtp_pt[SDP_MAX_FMTP_APTS];
    uint8_t fmtp_apt[SDP_MAX_FMTP_APTS];
    uint32_t fmtp_count = 0;

    for (uint32_t i = 0; i < m->attribute_count; ++i) {
        const XrtcSdpAttribute *a = &m->attributes[i];
        if (str_eq(a->name, "rtpmap")) {
            SdpTokens t;
            tok_init(&t, a->value);
            XrtcSdpStr pt_tok, codec_tok;
            if (!tok_next(&t, &pt_tok) || !tok_next(&t, &codec_tok))
                continue;
            if (str_starts_with(codec_tok, "rtx/")) {
                const uint8_t rtx_pt = parse_pt(pt_tok);
                if (rtx_pt != 0 && rtx_pt_count < SDP_MAX_RTX_PTS)
                    rtx_pts[rtx_pt_count++] = rtx_pt;
            }
        } else if (str_eq(a->name, "fmtp")) {
            SdpTokens t;
            tok_init(&t, a->value);
            XrtcSdpStr pt_tok, params_tok;
            if (!tok_next(&t, &pt_tok) || !tok_next(&t, &params_tok))
                continue;
            const char *apt_pos = str_find(params_tok, "apt=");
            if (apt_pos == NULL)
                continue;
            XrtcSdpStr apt_str = str_make(
                apt_pos + 4,
                (uint32_t)(params_tok.data + params_tok.len - (apt_pos + 4)));
            const char *semi =
                (const char *)memchr(apt_str.data, ';', apt_str.len);
            if (semi != NULL)
                apt_str.len = (uint32_t)(semi - apt_str.data);
            const uint8_t pt = parse_pt(pt_tok);
            const uint8_t apt = parse_pt(apt_str);
            if (pt != 0 && apt != 0 && fmtp_count < SDP_MAX_FMTP_APTS) {
                fmtp_pt[fmtp_count] = pt;
                fmtp_apt[fmtp_count] = apt;
                ++fmtp_count;
            }
        } else if (str_eq(a->name, "ssrc-group")) {
            SdpTokens t;
            tok_init(&t, a->value);
            XrtcSdpStr sem_tok, ssrc_tok, rtx_tok;
            if (!tok_next(&t, &sem_tok) || !tok_next(&t, &ssrc_tok) ||
                !tok_next(&t, &rtx_tok))
                continue;
            if (str_eq(sem_tok, "FID")) {
                uint32_t media_ssrc = 0;
                uint32_t rtx_ssrc = 0;
                if (parse_uint_strict(ssrc_tok, 0xFFFFFFFFu, &media_ssrc) &&
                    parse_uint_strict(rtx_tok, 0xFFFFFFFFu, &rtx_ssrc)) {
                    out->ssrc = media_ssrc;
                    out->rtx_ssrc = rtx_ssrc;
                }
            }
        } else if (str_eq(a->name, "msid")) {
            // m-line 级 a=msid:<stream_id> [<track_id>]（RFC 8830，
            // track 部分可选）；取首条，重复出现忽略。
            if (out->stream_id[0] == '\0') {
                const char *sp =
                    (const char *)memchr(a->value.data, ' ', a->value.len);
                if (sp == NULL) {
                    copy_str(out->stream_id, sizeof(out->stream_id), a->value);
                } else {
                    copy_str(out->stream_id, sizeof(out->stream_id),
                             str_make(a->value.data,
                                      (uint32_t)(sp - a->value.data)));
                    copy_str(out->track_id, sizeof(out->track_id),
                             str_make(sp + 1, (uint32_t)(a->value.data +
                                                         a->value.len -
                                                         (sp + 1))));
                }
            }
        } else if (str_eq(a->name, "extmap")) {
            SdpTokens t;
            tok_init(&t, a->value);
            XrtcSdpStr id_tok, uri_tok;
            if (!tok_next(&t, &id_tok) || !tok_next(&t, &uri_tok))
                continue;
            uint32_t id_value = 0;
            if (!parse_uint_strict(id_tok, 0xFFu, &id_value))
                continue;
            const uint8_t id = (uint8_t)id_value;
            if (str_eq(uri_tok, kExtUriAbsSendTime)) {
                out->abs_send_time_ext_id = id;
            } else if (str_eq(uri_tok, kExtUriTwcc)) {
                out->twcc_ext_id = id;
            } else if (str_eq(uri_tok, kExtUriAbsCaptureTime)) {
                out->abs_capture_time_ext_id = id;
            }
        } else if (str_eq(a->name, "rtcp-fb")) {
            SdpTokens t;
            tok_init(&t, a->value);
            XrtcSdpStr pt_tok, fb_tok;
            if (!tok_next(&t, &pt_tok) || !tok_next(&t, &fb_tok))
                continue;
            // a=rtcp-fb:<pt|*> nack [pli]。只接受当前主媒体 PT 或通配符。
            if (str_eq(fb_tok, "nack")) {
                if (str_eq(pt_tok, "*")) {
                    nack_wildcard = true;
                } else if (nack_pt_count < SDP_MAX_NACK_PTS) {
                    nack_pts[nack_pt_count++] = parse_pt(pt_tok);
                }
            }
        }
    }

    // 多 codec offer 下 RTX 必须与选中的主 PT 配对（apt=<payload_type>）；
    // 无配对信息时退回首个 RTX PT 并回填其 apt。
    if (out->payload_type != 0) {
        for (uint32_t i = 0; i < fmtp_count; ++i) {
            if (fmtp_apt[i] == out->payload_type &&
                pt_list_contains(rtx_pts, rtx_pt_count, fmtp_pt[i])) {
                out->rtx_payload_type = fmtp_pt[i];
                out->rtx_apt_payload_type = fmtp_apt[i];
                break;
            }
        }
    }
    if (out->rtx_payload_type == 0 && rtx_pt_count > 0) {
        out->rtx_payload_type = rtx_pts[0];
        for (uint32_t i = 0; i < fmtp_count; ++i) {
            if (fmtp_pt[i] == out->rtx_payload_type) {
                out->rtx_apt_payload_type = fmtp_apt[i];
                break;
            }
        }
    }
    out->nack_enabled =
        nack_wildcard ||
        pt_list_contains(nack_pts, nack_pt_count, out->payload_type);
    // 视频没有可用 RTX 时不启用主动 NACK：xrtc 视频不重加密同序号 SRTP 包；
    // 音频走原始包重传（同明文同 IV 密文一致，接收端按重复包处理），只需对端
    // 声明 nack。
    if (out->kind != XRTC_SDP_MEDIA_AUDIO) {
        out->nack_enabled = out->nack_enabled &&
                            out->rtx_payload_type != 0 && out->rtx_ssrc != 0 &&
                            out->rtx_apt_payload_type == out->payload_type;
    }

    // 无 m-line 级 a=msid 时退回解析 a=ssrc:<ssrc> msid:<A> [<B>]。
    if (out->stream_id[0] == '\0') {
        for (uint32_t i = 0; i < m->attribute_count; ++i) {
            const XrtcSdpAttribute *a = &m->attributes[i];
            if (!str_eq(a->name, "ssrc"))
                continue;
            const char *pos = str_find(a->value, " msid:");
            if (pos == NULL)
                continue;
            XrtcSdpStr rest = str_make(
                pos + 6, (uint32_t)(a->value.data + a->value.len - (pos + 6)));
            const char *sp = (const char *)memchr(rest.data, ' ', rest.len);
            if (sp == NULL) {
                copy_str(out->stream_id, sizeof(out->stream_id), rest);
            } else {
                copy_str(out->stream_id, sizeof(out->stream_id),
                         str_make(rest.data, (uint32_t)(sp - rest.data)));
                copy_str(out->track_id, sizeof(out->track_id),
                         str_make(sp + 1, (uint32_t)(rest.data + rest.len -
                                                     (sp + 1))));
            }
            break;
        }
    }
}

bool xrtc_sdp_parse_candidate_line(const char *value,
                                   XrtcIceCandidateInfo *out_candidate) {
    if (value == NULL || out_candidate == NULL)
        return false;
    // 字段：foundation comp proto priority address port typ type ...
    XrtcSdpStr tok[8];
    SdpTokens t;
    tok_init(&t, str_make(value, (uint32_t)strlen(value)));
    for (uint32_t i = 0; i < 8; ++i) {
        if (!tok_next(&t, &tok[i]))
            return false;
    }
    if (!str_ieq(tok[2], "udp"))
        return false;
    if (!str_ieq(tok[6], "typ"))
        return false;
    // 实现仅支持 component 1（RTP，rtcp-mux）；其它 component 直接拒绝，
    // 避免把不支持的 component 纳入候选对。
    uint32_t component = 0;
    uint32_t port = 0;
    uint32_t priority = 0;
    if (!parse_uint_strict(tok[1], 0xFFu, &component) || component != 1)
        return false;
    if (!parse_uint_strict(tok[5], 0xFFFFu, &port) || port == 0)
        return false;
    if (!parse_uint_strict(tok[3], 0xFFFFFFFFu, &priority))
        return false;

    char ip[64];
    copy_str(ip, sizeof(ip), tok[4]);
    XrtcSocketAddress sa;
    if (!xrtc_addr_from_string(&sa, ip, (uint16_t)port))
        return false;

    XrtcIceCandidateInfo c;
    memset(&c, 0, sizeof(c));
    copy_str(c.foundation, sizeof(c.foundation), tok[0]);
    c.component = (uint8_t)component;
    c.priority = priority;
    c.address = sa;
    if (!parse_candidate_type(tok[7], &c.type))
        return false;
    *out_candidate = c;
    return true;
}

bool xrtc_sdp_extract_remote_info(const XrtcSdpDescription *sdp,
                                  XrtcSdpRemoteInfo *out) {
    if (sdp == NULL || out == NULL)
        return false;
    memset(out, 0, sizeof(*out));
    scan_attributes(sdp->session_attributes, sdp->session_attribute_count, out);
    for (uint32_t i = 0; i < sdp->media_count; ++i) {
        const XrtcSdpMediaDescription *m = &sdp->media[i];
        scan_attributes(m->attributes, m->attribute_count, out);
        if (out->media_count >= XRTC_SDP_MAX_MEDIA) {
            XRTC_LOGE("sdp: remote media exceed limit");
            return false;
        }
        XrtcSdpRemoteMediaInfo *media = &out->media[out->media_count++];
        memset(media, 0, sizeof(*media));
        parse_remote_media(m, media);
    }
    if (out->ice_ufrag[0] == '\0' || out->ice_pwd[0] == '\0') {
        XRTC_LOGW("sdp: remote missing ice-ufrag/ice-pwd");
        return false;
    }
    if (out->fingerprint_value[0] == '\0') {
        XRTC_LOGW("sdp: remote missing fingerprint");
        return false;
    }
    return true;
}

// ============================================================================
// Answer 媒体行协商
// ============================================================================

XrtcSdpDirection
xrtc_sdp_make_answer_media_line(const XrtcSdpRemoteMediaInfo *remote,
                                const XrtcSdpAnswerLineInput *local,
                                XrtcSdpMediaLineOptions *out_line) {
    if (remote == NULL || local == NULL || out_line == NULL)
        return XRTC_SDP_DIR_INACTIVE;
    if (remote->rejected) {
        // 已拒绝的 m-line：不参与方向协商，answer 以端口 0 回绝。
        out_line->kind = remote->kind;
        out_line->direction = XRTC_SDP_DIR_INACTIVE;
        copy_str(out_line->mid, sizeof(out_line->mid),
                 str_make(remote->mid, (uint32_t)strlen(remote->mid)));
        return XRTC_SDP_DIR_INACTIVE;
    }
    const XrtcSdpDirection answer_dir =
        intersect_answer_direction(remote->direction, local->local_direction);
    // 只有协商方向含发送时才对外公布 SSRC；否则置 0，生成端省略 a=ssrc。
    const bool sends = xrtc_sdp_direction_sends(answer_dir);
    out_line->kind = remote->kind;
    out_line->direction = answer_dir;
    copy_str(out_line->mid, sizeof(out_line->mid),
             str_make(remote->mid, (uint32_t)strlen(remote->mid)));
    out_line->ssrc = sends ? local->ssrc : 0;
    out_line->rtx_ssrc = sends ? local->rtx_ssrc : 0;
    copy_str(out_line->stream_id, sizeof(out_line->stream_id),
             str_make(local->stream_id, (uint32_t)strlen(local->stream_id)));
    copy_str(out_line->track_id, sizeof(out_line->track_id),
             str_make(local->track_id, (uint32_t)strlen(local->track_id)));
    return answer_dir;
}

// ============================================================================
// Offer / Answer 生成
// ============================================================================

// 取第 i 条 m-line 的 mid：优先行内显式给出的 mid，否则退回序号。
static const char *offer_mid_at(const XrtcSdpBuildOptions *opt, uint32_t i,
                                char *fallback) {
    if (i < opt->media_line_count && opt->media_lines[i].mid[0] != '\0')
        return opt->media_lines[i].mid;
    snprintf(fallback, 12, "%u", i);
    return fallback;
}

// 取远端第 i 条 m-line 的 mid（answer 回显用）；远端缺 a=mid 时退回序号。
static const char *remote_mid_at(const XrtcSdpRemoteInfo *remote, uint32_t i,
                                 char *fallback) {
    if (i < remote->media_count && remote->media[i].mid[0] != '\0')
        return remote->media[i].mid;
    snprintf(fallback, 12, "%u", i);
    return fallback;
}

// 取第 i 条 m-line 的 msid stream_id：优先行内显式值，退回 cname
// （保持旧的 "msid:<cname> trackN" 行为）。
static const char *offer_stream_id_at(const XrtcSdpBuildOptions *opt,
                                      uint32_t i, const char *cname) {
    if (i < opt->media_line_count &&
        opt->media_lines[i].stream_id[0] != '\0')
        return opt->media_lines[i].stream_id;
    return cname;
}

// 取第 i 条 m-line 的 msid track_id：优先行内显式值，退回 "trackN" 序号。
static const char *offer_track_id_at(const XrtcSdpBuildOptions *opt, uint32_t i,
                                     char *fallback) {
    if (i < opt->media_line_count &&
        opt->media_lines[i].track_id[0] != '\0')
        return opt->media_lines[i].track_id;
    snprintf(fallback, XRTC_SDP_ID_LEN, "track%u", i);
    return fallback;
}

// ICE/DTLS 头：ice-ufrag/pwd、trickle、fingerprint、setup 角色与 mid。
static void emit_transport_header(SdpWriter *w, const XrtcSdpBuildOptions *opt,
                                  const char *setup, const char *mid) {
    sdpw_printf(w, "a=ice-ufrag:%s\r\n", opt->ice_ufrag);
    sdpw_printf(w, "a=ice-pwd:%s\r\n", opt->ice_pwd);
    sdpw_puts(w, "a=ice-options:trickle\r\n");
    sdpw_printf(w, "a=fingerprint:sha-256 %s\r\n", opt->fingerprint_value);
    sdpw_printf(w, "a=setup:%s\r\n", setup);
    sdpw_printf(w, "a=mid:%s\r\n", mid);
}

// 候选序列化，末尾补 a=end-of-candidates。
static void emit_candidates(SdpWriter *w,
                            const XrtcIceCandidateInfo *candidates,
                            uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) {
        const XrtcIceCandidateInfo *c = &candidates[i];
        char ip[64];
        if (!xrtc_addr_ip_to_string(&c->address, ip, sizeof(ip)))
            continue;
        sdpw_printf(w, "a=candidate:%s %u UDP %u %s %u typ %s generation 0\r\n",
                    c->foundation, (unsigned)c->component, c->priority, ip,
                    (unsigned)xrtc_addr_port(&c->address),
                    xrtc_ice_candidate_type_name(c->type));
    }
    sdpw_puts(w, "a=end-of-candidates\r\n");
}

// 单个 SSRC 的 cname/msid/mslabel/label 四连行。
static void emit_ssrc_lines(SdpWriter *w, uint32_t ssrc, const char *cname,
                            const char *stream_id, const char *track_id) {
    sdpw_printf(w, "a=ssrc:%u cname:%s\r\n", ssrc, cname);
    sdpw_printf(w, "a=ssrc:%u msid:%s %s\r\n", ssrc, stream_id, track_id);
    sdpw_printf(w, "a=ssrc:%u mslabel:%s\r\n", ssrc, cname);
    sdpw_printf(w, "a=ssrc:%u label:%s\r\n", ssrc, track_id);
}

// application m-line（数据通道）整块：m=/c=、ICE/DTLS 头、SCTP 参数与候选。
static void emit_application_mline(SdpWriter *w,
                                   const XrtcSdpBuildOptions *opt,
                                   const char *setup, const char *mid) {
    sdpw_puts(w, "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n");
    sdpw_puts(w, "c=IN IP4 0.0.0.0\r\n");
    emit_transport_header(w, opt, setup, mid);
    sdpw_puts(w, "a=sctp-port:5000\r\n");
    sdpw_puts(w, "a=max-message-size:262144\r\n");
    emit_candidates(w, opt->local_candidates, opt->local_candidate_count);
}

static void emit_session_header(SdpWriter *w) {
    sdpw_puts(w, "v=0\r\n");
    sdpw_puts(w, "o=- 4611686018427387903 2 IN IP4 0.0.0.0\r\n");
    sdpw_puts(w, "s=-\r\n");
    sdpw_puts(w, "t=0 0\r\n");
}

static bool build_options_valid(const XrtcSdpBuildOptions *opt,
                                const char *what) {
    if (opt->ice_ufrag[0] == '\0' || opt->ice_pwd[0] == '\0' ||
        opt->fingerprint_value[0] == '\0') {
        XRTC_LOGE("sdp: %s missing ufrag/pwd/fingerprint", what);
        return false;
    }
    return true;
}

bool xrtc_sdp_build_offer(const XrtcSdpBuildOptions *opt, char *out_sdp,
                          uint32_t out_cap) {
    if (opt == NULL || out_sdp == NULL || out_cap == 0)
        return false;
    if (!build_options_valid(opt, "offer"))
        return false;
    if (opt->media_line_count == 0 ||
        opt->media_line_count > XRTC_SDP_MAX_MEDIA) {
        XRTC_LOGE("sdp: offer has no transceiver");
        return false;
    }

    SdpWriter w;
    sdpw_init(&w, out_sdp, out_cap);
    emit_session_header(&w);

    // BUNDLE：列出所有 mid。
    sdpw_puts(&w, "a=group:BUNDLE");
    for (uint32_t i = 0; i < opt->media_line_count; ++i) {
        char fallback[12];
        sdpw_printf(&w, " %s", offer_mid_at(opt, i, fallback));
    }
    if (opt->include_data_channel)
        sdpw_printf(&w, " %u", opt->media_line_count);
    sdpw_puts(&w, "\r\n");
    sdpw_puts(&w, "a=msid-semantic: WMS\r\n");

    for (uint32_t i = 0; i < opt->media_line_count; ++i) {
        const XrtcSdpMediaLineOptions *line = &opt->media_lines[i];
        const bool is_video = (line->kind == XRTC_SDP_MEDIA_VIDEO);
        const uint8_t pt = is_video ? XRTC_SDP_PT_H264 : XRTC_SDP_PT_OPUS;
        const uint8_t rtx_pt = XRTC_SDP_PT_H264_RTX;
        const char *media = is_video ? "video" : "audio";
        // 音频使用原始包重传，不协商 RTX。
        const uint32_t rtx_ssrc = is_video ? line->rtx_ssrc : 0;

        sdpw_printf(&w, "m=%s 9 UDP/TLS/RTP/SAVPF %u", media, (unsigned)pt);
        if (rtx_ssrc != 0)
            sdpw_printf(&w, " %u", (unsigned)rtx_pt);
        sdpw_puts(&w, "\r\n");
        sdpw_puts(&w, "c=IN IP4 0.0.0.0\r\n");
        sdpw_puts(&w, "a=rtcp:9 IN IP4 0.0.0.0\r\n");

        // ICE / DTLS 头。
        char mid_fallback[12];
        emit_transport_header(&w, opt, "actpass",
                              offer_mid_at(opt, i, mid_fallback));
        const XrtcSdpDirection local_direction = line->direction;
        sdpw_printf(&w, "a=%s\r\n", direction_name(local_direction));
        // msid 身份（RFC 8830）：优先显式 stream_id/track_id，退回
        // cname/"trackN"。
        const char *cname =
            opt->cname[0] != '\0' ? opt->cname : "xrtc";
        const char *stream_id = offer_stream_id_at(opt, i, cname);
        char track_fallback[XRTC_SDP_ID_LEN];
        const char *track_id = offer_track_id_at(opt, i, track_fallback);
        // 发送方向（sendrecv/sendonly）输出 m-line 级 a=msid 行。
        if (xrtc_sdp_direction_sends(local_direction))
            sdpw_printf(&w, "a=msid:%s %s\r\n", stream_id, track_id);
        sdpw_puts(&w, "a=rtcp-mux\r\n");

        const bool twcc_off = twcc_disabled_by_env();
        if (is_video) {
            sdpw_printf(&w, "a=rtpmap:%u H264/90000\r\n", (unsigned)pt);
            sdpw_printf(&w, "a=rtcp-fb:%u nack\r\n", (unsigned)pt);
            sdpw_printf(&w, "a=rtcp-fb:%u nack pli\r\n", (unsigned)pt);
            sdpw_printf(&w, "a=rtcp-fb:%u goog-remb\r\n", (unsigned)pt);
            if (!twcc_off)
                sdpw_printf(&w, "a=rtcp-fb:%u transport-cc\r\n", (unsigned)pt);
            sdpw_printf(&w,
                        "a=fmtp:%u level-asymmetry-allowed=1;"
                        "packetization-mode=1;profile-level-id=42e01f\r\n",
                        (unsigned)pt);
            if (rtx_ssrc != 0) {
                sdpw_printf(&w, "a=rtpmap:%u rtx/90000\r\n", (unsigned)rtx_pt);
                sdpw_printf(&w, "a=fmtp:%u apt=%u\r\n", (unsigned)rtx_pt,
                            (unsigned)pt);
            }
            sdpw_printf(&w, "a=extmap:%u %s\r\n",
                        (unsigned)XRTC_SDP_EXT_ID_ABS_SEND_TIME,
                        kExtUriAbsSendTime);
            if (!twcc_off)
                sdpw_printf(&w, "a=extmap:%u %s\r\n",
                            (unsigned)XRTC_SDP_EXT_ID_TWCC, kExtUriTwcc);
            sdpw_printf(&w, "a=extmap:%u %s\r\n",
                        (unsigned)XRTC_SDP_EXT_ID_ABS_CAPTURE_TIME,
                        kExtUriAbsCaptureTime);
        } else {
            sdpw_printf(&w, "a=rtpmap:%u opus/48000/2\r\n", (unsigned)pt);
            sdpw_printf(&w, "a=rtcp-fb:%u nack\r\n", (unsigned)pt);
            if (!twcc_off) {
                sdpw_printf(&w, "a=rtcp-fb:%u transport-cc\r\n", (unsigned)pt);
                sdpw_printf(&w, "a=extmap:%u %s\r\n",
                            (unsigned)XRTC_SDP_EXT_ID_TWCC, kExtUriTwcc);
            }
            sdpw_printf(&w,
                        "a=fmtp:%u minptime=10;useinbandfec=1\r\n",
                        (unsigned)pt);
        }

        // SSRC 描述（recvonly/inactive 的 transceiver 无发送引擎，ssrc 为 0，
        // 跳过）。
        if (line->ssrc != 0) {
            if (rtx_ssrc != 0)
                sdpw_printf(&w, "a=ssrc-group:FID %u %u\r\n", line->ssrc,
                            rtx_ssrc);
            emit_ssrc_lines(&w, line->ssrc, cname, stream_id, track_id);
            if (rtx_ssrc != 0)
                emit_ssrc_lines(&w, rtx_ssrc, cname, stream_id, track_id);
        }

        // 候选行。
        emit_candidates(&w, opt->local_candidates,
                        opt->local_candidate_count);
    }

    if (opt->include_data_channel) {
        char mid[12];
        snprintf(mid, sizeof(mid), "%u", opt->media_line_count);
        emit_application_mline(&w, opt, "actpass", mid);
    }

    return !w.overflow;
}

bool xrtc_sdp_build_answer(const XrtcSdpBuildOptions *opt,
                           const XrtcSdpRemoteInfo *remote, char *out_sdp,
                           uint32_t out_cap) {
    if (opt == NULL || remote == NULL || out_sdp == NULL || out_cap == 0)
        return false;
    if (!build_options_valid(opt, "answer"))
        return false;
    if (remote->media_count == 0) {
        XRTC_LOGE("sdp: answer missing remote media");
        return false;
    }

    SdpWriter w;
    sdpw_init(&w, out_sdp, out_cap);
    emit_session_header(&w);

    // a=group:BUNDLE：声明所有 m= 媒体行复用同一条传输通道
    // （同一个 DTLS/ICE 五元组），后面列出每个媒体的 mid 作为标识。
    // RFC 5888：被拒绝（端口 0）的 m-line 不得出现在 BUNDLE 组里。
    bool bundle_first = true;
    for (uint32_t i = 0; i < remote->media_count; ++i) {
        if (remote->media[i].rejected)
            continue;
        char fallback[12];
        sdpw_printf(&w, bundle_first ? "a=group:BUNDLE %s" : " %s",
                    remote_mid_at(remote, i, fallback));
        bundle_first = false;
    }
    if (!bundle_first)
        sdpw_puts(&w, "\r\n");
    sdpw_puts(&w, "a=msid-semantic: WMS\r\n");

    for (uint32_t i = 0; i < remote->media_count; ++i) {
        const XrtcSdpRemoteMediaInfo *media_info = &remote->media[i];
        char mid_fallback[12];
        const char *mid = remote_mid_at(remote, i, mid_fallback);
        if (media_info->is_application) {
            if (media_info->rejected) {
                // RFC 3264：以端口 0 回绝已拒绝/不支持的应用段。
                sdpw_puts(&w,
                          "m=application 0 UDP/DTLS/SCTP webrtc-datachannel\r\n");
                sdpw_puts(&w, "c=IN IP4 0.0.0.0\r\n");
                sdpw_printf(&w, "a=mid:%s\r\n", mid);
                continue;
            }
            emit_application_mline(&w, opt, "active", mid);
            continue;
        }
        if (media_info->rejected) {
            // RFC 3264：以端口 0 回绝；回显 offer 声明的首个 PT 占位。
            const char *media =
                (media_info->kind == XRTC_SDP_MEDIA_VIDEO) ? "video" : "audio";
            sdpw_printf(&w, "m=%s 0 UDP/TLS/RTP/SAVPF %u\r\n", media,
                        (unsigned)media_info->first_payload_type);
            sdpw_puts(&w, "c=IN IP4 0.0.0.0\r\n");
            sdpw_printf(&w, "a=mid:%s\r\n", mid);
            continue;
        }
        const bool is_video = (media_info->kind == XRTC_SDP_MEDIA_VIDEO);
        const uint8_t pt = media_info->payload_type != 0
                               ? media_info->payload_type
                               : (is_video ? XRTC_SDP_PT_H264 : XRTC_SDP_PT_OPUS);
        const uint8_t rtx_pt = media_info->rtx_payload_type;
        const char *media = is_video ? "video" : "audio";
        // 本地行参数由调用方按 remote.media 下标对齐填充（answer 侧经
        // MakeAnswerMediaLine 生成，direction 已是协商后的最终方向）。
        const XrtcSdpMediaLineOptions *line =
            i < opt->media_line_count ? &opt->media_lines[i] : NULL;
        const uint32_t ssrc = line != NULL ? line->ssrc : 0;
        const uint32_t rtx_ssrc = line != NULL ? line->rtx_ssrc : 0;

        sdpw_printf(&w, "m=%s 9 UDP/TLS/RTP/SAVPF %u", media, (unsigned)pt);
        if (is_video && rtx_pt != 0)
            sdpw_printf(&w, " %u", (unsigned)rtx_pt);
        sdpw_puts(&w, "\r\n");
        sdpw_puts(&w, "c=IN IP4 0.0.0.0\r\n");
        sdpw_puts(&w, "a=rtcp:9 IN IP4 0.0.0.0\r\n");
        emit_transport_header(&w, opt, "active", mid);
        // 行缺失的兜底沿用旧语义：按本地 recvonly 与远端方向求交。
        const XrtcSdpDirection answer_dir =
            line != NULL
                ? line->direction
                : intersect_answer_direction(media_info->direction,
                                             XRTC_SDP_DIR_RECVONLY);
        sdpw_printf(&w, "a=%s\r\n", direction_name(answer_dir));
        // msid 身份（RFC 8830）：优先显式 stream_id/track_id，退回
        // cname/"trackN"。
        const char *cname =
            opt->cname[0] != '\0' ? opt->cname : "xrtc";
        const char *stream_id = offer_stream_id_at(opt, i, cname);
        char track_fallback[XRTC_SDP_ID_LEN];
        const char *track_id = offer_track_id_at(opt, i, track_fallback);
        // answer 含发送方向（sendrecv/sendonly）时输出 m-line 级 a=msid 行。
        if (xrtc_sdp_direction_sends(answer_dir))
            sdpw_printf(&w, "a=msid:%s %s\r\n", stream_id, track_id);
        sdpw_puts(&w, "a=rtcp-mux\r\n");

        if (is_video) {
            sdpw_printf(&w, "a=rtpmap:%u H264/90000\r\n", (unsigned)pt);
            if (media_info->nack_enabled) {
                sdpw_printf(&w, "a=rtcp-fb:%u nack\r\n", (unsigned)pt);
                sdpw_printf(&w, "a=rtcp-fb:%u nack pli\r\n", (unsigned)pt);
            }
            sdpw_printf(&w, "a=rtcp-fb:%u goog-remb\r\n", (unsigned)pt);
            sdpw_printf(&w, "a=rtcp-fb:%u transport-cc\r\n", (unsigned)pt);
            sdpw_printf(&w,
                        "a=fmtp:%u level-asymmetry-allowed=1;"
                        "packetization-mode=1;profile-level-id=42e01f\r\n",
                        (unsigned)pt);
            if (rtx_pt != 0) {
                sdpw_printf(&w, "a=rtpmap:%u rtx/90000\r\n", (unsigned)rtx_pt);
                sdpw_printf(&w, "a=fmtp:%u apt=%u\r\n", (unsigned)rtx_pt,
                            (unsigned)pt);
            }
            if (media_info->abs_send_time_ext_id != 0)
                sdpw_printf(&w, "a=extmap:%u %s\r\n",
                            (unsigned)media_info->abs_send_time_ext_id,
                            kExtUriAbsSendTime);
            if (media_info->twcc_ext_id != 0)
                sdpw_printf(&w, "a=extmap:%u %s\r\n",
                            (unsigned)media_info->twcc_ext_id, kExtUriTwcc);
            if (media_info->abs_capture_time_ext_id != 0)
                sdpw_printf(&w, "a=extmap:%u %s\r\n",
                            (unsigned)media_info->abs_capture_time_ext_id,
                            kExtUriAbsCaptureTime);
        } else {
            sdpw_printf(&w, "a=rtpmap:%u opus/48000/2\r\n", (unsigned)pt);
            if (media_info->nack_enabled)
                sdpw_printf(&w, "a=rtcp-fb:%u nack\r\n", (unsigned)pt);
            sdpw_printf(&w, "a=rtcp-fb:%u transport-cc\r\n", (unsigned)pt);
            sdpw_printf(&w,
                        "a=fmtp:%u minptime=10;useinbandfec=1\r\n",
                        (unsigned)pt);
            if (media_info->twcc_ext_id != 0)
                sdpw_printf(&w, "a=extmap:%u %s\r\n",
                            (unsigned)media_info->twcc_ext_id, kExtUriTwcc);
        }

        if (ssrc != 0) {
            if (is_video && rtx_ssrc != 0 && rtx_pt != 0)
                sdpw_printf(&w, "a=ssrc-group:FID %u %u\r\n", ssrc, rtx_ssrc);
            emit_ssrc_lines(&w, ssrc, cname, stream_id, track_id);
            if (is_video && rtx_ssrc != 0 && rtx_pt != 0)
                emit_ssrc_lines(&w, rtx_ssrc, cname, stream_id, track_id);
        }

        emit_candidates(&w, opt->local_candidates,
                        opt->local_candidate_count);
    }

    return !w.overflow;
}

// ============================================================================
// 方向工具
// ============================================================================

XrtcSdpDirection xrtc_sdp_reverse_direction(XrtcSdpDirection direction) {
    switch (direction) {
    case XRTC_SDP_DIR_SENDONLY:
        return XRTC_SDP_DIR_RECVONLY;
    case XRTC_SDP_DIR_RECVONLY:
        return XRTC_SDP_DIR_SENDONLY;
    default:
        return direction;
    }
}

bool xrtc_sdp_direction_sends(XrtcSdpDirection direction) {
    return direction == XRTC_SDP_DIR_SENDONLY ||
           direction == XRTC_SDP_DIR_SENDRECV;
}
