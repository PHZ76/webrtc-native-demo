// sdp_description.h — RFC 4566 通用 SDP 行级解析。
//
// 仅保存行级结构，不解释 ICE、DTLS 或 RTP 语义（协商层见 sdp_negotiation.h）。
// 所有字符串以指向原文的指针加长度存储，零拷贝无堆分配，调用方须保证 SDP 原文
// 在描述结构使用期间有效。

#ifndef XRTC_SDP_SDP_DESCRIPTION_H_
#define XRTC_SDP_SDP_DESCRIPTION_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/// SDP 行类型前缀（"v=" 等）的长度。
#define XRTC_SDP_PREFIX_LEN 2
/// m-line 数量上限。
#define XRTC_SDP_MAX_MEDIA 16
/// 会话级属性上限。
#define XRTC_SDP_MAX_SESSION_ATTRS 32
/// 每条 m-line 的媒体级属性上限（浏览器多 codec offer 可达 60+）。
#define XRTC_SDP_MAX_MEDIA_ATTRS 96

/// @brief 指向 SDP 原文的一段文本（不拥有内存，不以 NUL 结尾）。
typedef struct XrtcSdpStr {
    const char *data;
    uint32_t len;
} XrtcSdpStr;

/// @brief 一条 SDP 属性（a=）。value.len 为 0 表示无冒号值（如 a=rtcp-mux）。
typedef struct XrtcSdpAttribute {
    XrtcSdpStr name;
    XrtcSdpStr value;
} XrtcSdpAttribute;

/// @brief 单条媒体描述及其媒体级属性。
typedef struct XrtcSdpMediaDescription {
    XrtcSdpStr media_name; // m= 行内容（不含 "m=" 前缀）
    XrtcSdpAttribute attributes[XRTC_SDP_MAX_MEDIA_ATTRS];
    uint32_t attribute_count;
} XrtcSdpMediaDescription;

/// @brief RFC 4566 SDP 文本的内存表示。
typedef struct XrtcSdpDescription {
    uint64_t version;
    XrtcSdpStr session_name;
    XrtcSdpAttribute session_attributes[XRTC_SDP_MAX_SESSION_ATTRS];
    uint32_t session_attribute_count;
    XrtcSdpMediaDescription media[XRTC_SDP_MAX_MEDIA];
    uint32_t media_count;
} XrtcSdpDescription;

/// @brief 解析 SDP 文本并写入 out（解析前先清零）。
/// @param text NUL 结尾的 SDP 文本；必须比 out 存活更久。
/// @return 文本非空且 out 非空时为 true；行级数量超限只告警不失败。
bool xrtc_sdp_parse(XrtcSdpDescription *out, const char *text);

#ifdef __cplusplus
}
#endif

#endif // XRTC_SDP_SDP_DESCRIPTION_H_
