// sdp_description.c — RFC 4566 通用 SDP 解析实现。

#include "sdp/sdp_description.h"

#include <string.h>

#include "util/log.h"

static XrtcSdpStr sdp_str_from(const char *data, uint32_t len) {
    XrtcSdpStr s;
    s.data = data;
    s.len = len;
    return s;
}

static XrtcSdpAttribute sdp_parse_attribute(XrtcSdpStr payload) {
    XrtcSdpAttribute attr;
    attr.name = payload;
    attr.value = sdp_str_from(payload.data + payload.len, 0);
    const char *colon = (const char *)memchr(payload.data, ':', payload.len);
    if (colon != NULL) {
        attr.name.len = (uint32_t)(colon - payload.data);
        attr.value.data = colon + 1;
        attr.value.len = payload.len - attr.name.len - 1;
    }
    return attr;
}

static bool sdp_parse_u64(XrtcSdpStr text, uint64_t *out) {
    uint64_t value = 0;
    bool has_digit = false;
    for (uint32_t i = 0; i < text.len; ++i) {
        const char c = text.data[i];
        if (c < '0' || c > '9')
            break;
        value = value * 10 + (uint64_t)(c - '0');
        has_digit = true;
    }
    if (!has_digit)
        return false;
    *out = value;
    return true;
}

bool xrtc_sdp_parse(XrtcSdpDescription *out, const char *text) {
    if (out == NULL || text == NULL || text[0] == '\0')
        return false;
    memset(out, 0, sizeof(*out));

    const char *current = text;
    while (*current != '\0') {
        const char *newline = strchr(current, '\n');
        const char *line_end = newline != NULL ? newline : current + strlen(current);
        if (line_end > current && line_end[-1] == '\r')
            --line_end;

        const XrtcSdpStr line = sdp_str_from(current, (uint32_t)(line_end - current));
        if (line.len >= XRTC_SDP_PREFIX_LEN) {
            const XrtcSdpStr payload =
                sdp_str_from(line.data + XRTC_SDP_PREFIX_LEN,
                             line.len - XRTC_SDP_PREFIX_LEN);
            if (line.data[0] == 'm' && line.data[1] == '=') {
                if (out->media_count >= XRTC_SDP_MAX_MEDIA) {
                    // 静默丢弃会让后续属性污染最后一个有效媒体段，并生成
                    // m-line 数量不符的 Answer，因此整个描述必须失败。
                    XRTC_LOGE("sdp: too many m= lines");
                    return false;
                } else {
                    XrtcSdpMediaDescription *media = &out->media[out->media_count++];
                    memset(media, 0, sizeof(*media));
                    media->media_name = payload;
                }
            } else if (out->media_count > 0) {
                if (line.data[0] == 'a' && line.data[1] == '=') {
                    XrtcSdpMediaDescription *media = &out->media[out->media_count - 1];
                    if (media->attribute_count < XRTC_SDP_MAX_MEDIA_ATTRS) {
                        media->attributes[media->attribute_count++] =
                            sdp_parse_attribute(payload);
                    } else {
                        XRTC_LOGW("sdp: media a= attributes exceed limit");
                    }
                }
            } else if (line.data[0] == 's' && line.data[1] == '=') {
                out->session_name = payload;
            } else if (line.data[0] == 'v' && line.data[1] == '=') {
                sdp_parse_u64(payload, &out->version);
            } else if (line.data[0] == 'a' && line.data[1] == '=') {
                if (out->session_attribute_count < XRTC_SDP_MAX_SESSION_ATTRS) {
                    out->session_attributes[out->session_attribute_count++] =
                        sdp_parse_attribute(payload);
                } else {
                    XRTC_LOGW("sdp: session a= attributes exceed limit");
                }
            }
        }

        if (newline == NULL)
            break;
        current = newline + 1;
    }
    return true;
}
