// ice_utils.c — ICE 候选优先级、foundation、凭据与 STUN URL 辅助实现。

#include "ice/ice_utils.h"

#include <stdio.h>
#include <string.h>

#include "util/random.h"

static uint32_t type_pref(XrtcIceCandidateType t) {
    switch (t) {
        case XRTC_ICE_CANDIDATE_HOST:
            return XRTC_ICE_TYPE_PREF_HOST;
        case XRTC_ICE_CANDIDATE_PRFLX:
            return XRTC_ICE_TYPE_PREF_PRFLX;
        case XRTC_ICE_CANDIDATE_SRFLX:
            return XRTC_ICE_TYPE_PREF_SRFLX;
    }
    return 0;
}

uint32_t xrtc_ice_compute_priority(XrtcIceCandidateType type,
                                   uint16_t local_pref, uint8_t component) {
    return (type_pref(type) << 24) | ((uint32_t)local_pref << 8) |
           (256u - component);
}

uint64_t xrtc_ice_compute_pair_priority(uint32_t controlling_priority,
                                        uint32_t controlled_priority) {
    const uint64_t g = controlling_priority;
    const uint64_t d = controlled_priority;
    const uint64_t mn = g < d ? g : d;
    const uint64_t mx = g > d ? g : d;
    return (mn << 32) + 2u * mx + (g > d ? 1u : 0u);
}

// 从 sockaddr 提取地址字节供 foundation 哈希使用。
static uint32_t addr_bytes(const XrtcSocketAddress *addr,
                           const uint8_t **out) {
    if (xrtc_addr_is_ipv6(addr)) {
        const struct sockaddr_in6 *sa6 =
            (const struct sockaddr_in6 *)&addr->ss;
        *out = (const uint8_t *)&sa6->sin6_addr;
        return 16;
    }
    const struct sockaddr_in *sa4 = (const struct sockaddr_in *)&addr->ss;
    *out = (const uint8_t *)&sa4->sin_addr;
    return 4;
}

bool xrtc_ice_compute_foundation(char *out, uint32_t out_cap,
                                 XrtcIceCandidateType type,
                                 const XrtcSocketAddress *base_addr) {
    // 使用 djb2 哈希，保证同 base 地址候选的 foundation 稳定。
    uint32_t h = 5381u;
    h = ((h << 5) + h) ^ (uint32_t)type;
    const uint8_t *bytes = NULL;
    const uint32_t n = addr_bytes(base_addr, &bytes);
    for (uint32_t i = 0; i < n; ++i) {
        h = ((h << 5) + h) ^ bytes[i];
    }
    return snprintf(out, out_cap, "%u", h) > 0 &&
           strlen(out) < out_cap;
}

static bool generate_alphanum(char *out, uint32_t out_cap, uint32_t length,
                              uint32_t min_length) {
    if (length < min_length)
        length = min_length;
    if (out_cap < length + 1)
        return false;
    xrtc_random_alphanum(out, length);
    out[length] = '\0';
    return true;
}

bool xrtc_ice_generate_ufrag(char *out, uint32_t out_cap, uint32_t length) {
    return generate_alphanum(out, out_cap, length, 4);
}

bool xrtc_ice_generate_pwd(char *out, uint32_t out_cap, uint32_t length) {
    return generate_alphanum(out, out_cap, length, 22);
}

const char *xrtc_ice_candidate_type_name(XrtcIceCandidateType type) {
    switch (type) {
        case XRTC_ICE_CANDIDATE_HOST:
            return "host";
        case XRTC_ICE_CANDIDATE_SRFLX:
            return "srflx";
        case XRTC_ICE_CANDIDATE_PRFLX:
            return "prflx";
    }
    return "host";
}

bool xrtc_ice_compute_combined_username(char *out, uint32_t out_cap,
                                        const char *remote_ufrag,
                                        const char *local_ufrag) {
    const size_t need = strlen(remote_ufrag) + 1 + strlen(local_ufrag) + 1;
    if (out_cap < need)
        return false;
    int n = snprintf(out, out_cap, "%s:%s", remote_ufrag, local_ufrag);
    return n > 0 && (size_t)n < out_cap;
}

// 完整十进制端口解析：拒绝空串、部分数字与超出 1..65535 的值（atoi 会
// 静默接受 "70000" 并窄化截断）。
static bool parse_port_strict(const char *s, uint32_t len, uint16_t *out) {
    if (len == 0 || len > 5 || out == NULL)
        return false;
    uint32_t v = 0;
    for (uint32_t i = 0; i < len; ++i) {
        const char c = s[i];
        if (c < '0' || c > '9')
            return false;
        v = v * 10u + (uint32_t)(c - '0');
    }
    if (v == 0 || v > 0xFFFFu)
        return false;
    *out = (uint16_t)v;
    return true;
}

bool xrtc_ice_parse_stun_url(const char *url, char *out_host,
                             uint32_t out_host_cap, uint16_t *out_port) {
    static const char kPrefix[] = "stun:";
    if (out_host == NULL || out_port == NULL)
        return false;
    if (strncmp(url, kPrefix, sizeof(kPrefix) - 1) != 0)
        return false;

    // host_port 副本（去掉 '?' 之后的查询串）。
    char host_port[256];
    const char *hp = url + sizeof(kPrefix) - 1;
    size_t hp_len = strcspn(hp, "?");
    if (hp_len >= sizeof(host_port))
        return false;
    memcpy(host_port, hp, hp_len);
    host_port[hp_len] = '\0';
    if (hp_len == 0)
        return false;

    uint16_t port = 3478;
    const char *host = host_port;
    uint32_t host_len = (uint32_t)hp_len;

    if (host_port[0] == '[') {
        // IPv6 字面量：[2001:db8::1]:3478
        const char *rb = strchr(host_port, ']');
        if (rb == NULL)
            return false;
        host = host_port + 1;
        host_len = (uint32_t)(rb - host_port - 1);
        if ((size_t)(rb - host_port) + 1 < hp_len) {
            if (rb[1] != ':')
                return false;
            if (!parse_port_strict(rb + 2,
                                   (uint32_t)(hp_len - (rb - host_port) - 2),
                                   &port)) {
                return false;
            }
        }
    } else {
        const char *colon = strrchr(host_port, ':');
        if (colon != NULL) {
            if (!parse_port_strict(colon + 1,
                                   (uint32_t)(hp_len - (colon - host_port) - 1),
                                   &port)) {
                return false;
            }
            host_len = (uint32_t)(colon - host_port);
        }
    }
    if (host_len == 0 || host_len + 1 > out_host_cap)
        return false;
    memcpy(out_host, host, host_len);
    out_host[host_len] = '\0';
    *out_port = port;
    return true;
}
