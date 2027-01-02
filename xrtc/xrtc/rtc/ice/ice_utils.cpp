// ICE 候选优先级、foundation、凭据与 STUN URL 辅助实现。

#include "rtc/ice/ice_utils.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <utility>

#include "net/random_utils.h"

namespace xrtc {

namespace {

std::uint32_t TypePref(IceCandidateType t) {
    switch (t) {
        case IceCandidateType::kHost:  return kIceTypePrefHost;
        case IceCandidateType::kPrflx: return kIceTypePrefPrflx;
        case IceCandidateType::kSrflx: return kIceTypePrefSrflx;
    }
    return 0;
}

}  // namespace

std::uint32_t IceComputePriority(IceCandidateType type,
                                 std::uint16_t local_pref,
                                 std::uint8_t component) {
    return (TypePref(type) << 24) |
           (static_cast<std::uint32_t>(local_pref) << 8) |
           (256u - component);
}

std::uint64_t IceComputePairPriority(std::uint32_t controlling_priority,
                                     std::uint32_t controlled_priority) {
    const std::uint64_t g = controlling_priority;
    const std::uint64_t d = controlled_priority;
    const std::uint64_t mn = std::min(g, d);
    const std::uint64_t mx = std::max(g, d);
    return (mn << 32) + 2u * mx + (g > d ? 1u : 0u);
}

std::string IceComputeFoundation(IceCandidateType type,
                                 const SocketAddress& base_addr) {
    // 与 KVS 行为对齐：counter++ 即可（这里用 djb2 让同 base 候选 foundation 稳定）。
    std::uint32_t h = 5381u;
    h = ((h << 5) + h) ^ static_cast<std::uint32_t>(type);
    for (auto b : base_addr.addr) {
        h = ((h << 5) + h) ^ b;
    }
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%u", h);
    return buf;
}

std::string IceGenerateUfrag(std::size_t length) {
    if (length < 4) length = 4;
    return RandomAlphanum(length);
}

std::string IceGeneratePwd(std::size_t length) {
    if (length < 22) length = 22;
    return RandomAlphanum(length);
}

const char* IceCandidateTypeName(IceCandidateType type) {
    switch (type) {
        case IceCandidateType::kHost:  return "host";
        case IceCandidateType::kSrflx: return "srflx";
        case IceCandidateType::kPrflx: return "prflx";
    }
    return "host";
}

bool IceSocketAddressEquals(const SocketAddress& a, const SocketAddress& b) {
    if (a.family != b.family || a.port != b.port) {
        return false;
    }
    const std::size_t n = (a.family == IpFamily::kIPv4) ? 4u : 16u;
    return std::memcmp(a.addr.data(), b.addr.data(), n) == 0;
}

namespace {

// 完整十进制端口解析：拒绝空串、部分数字与超出 1..65535 的值（atoi 会
// 静默接受 "70000" 并窄化截断）。
bool ParsePortStrict(std::string_view s, std::uint16_t* out) {
    if (s.empty() || s.size() > 5 || out == nullptr) return false;
    std::uint32_t v = 0;
    for (const char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10u + static_cast<std::uint32_t>(c - '0');
    }
    if (v == 0 || v > 0xFFFFu) return false;
    *out = static_cast<std::uint16_t>(v);
    return true;
}

}  // namespace

std::string IceComputeCombinedUserName(const std::string& remote_ufrag,
                                       const std::string& local_ufrag) {
    std::string out;
    out.reserve(remote_ufrag.size() + 1 + local_ufrag.size());
    out.append(remote_ufrag);
    out.push_back(':');
    out.append(local_ufrag);
    return out;
}

bool IceParseStunUrl(const std::string& url, std::string* out_host,
                     std::uint16_t* out_port) {
    if (out_host == nullptr || out_port == nullptr) return false;
    constexpr std::string_view prefix = "stun:";
    if (url.rfind(std::string(prefix), 0) != 0) return false;
    std::string host_port = url.substr(prefix.size());
    const auto q = host_port.find('?');
    if (q != std::string::npos) host_port.resize(q);
    std::uint16_t port = 3478;
    std::string host;
    if (!host_port.empty() && host_port.front() == '[') {
        // IPv6 字面量：[2001:db8::1]:3478
        const auto rb = host_port.find(']');
        if (rb == std::string::npos) return false;
        host = host_port.substr(1, rb - 1);
        if (rb + 1 < host_port.size()) {
            if (host_port[rb + 1] != ':') return false;
            if (!ParsePortStrict(
                    std::string_view(host_port).substr(rb + 2), &port)) {
                return false;
            }
        }
    } else {
        const auto colon = host_port.rfind(':');
        if (colon != std::string::npos) {
            if (!ParsePortStrict(
                    std::string_view(host_port).substr(colon + 1), &port)) {
                return false;
            }
            host = host_port.substr(0, colon);
        } else {
            host = host_port;
        }
    }
    if (host.empty()) return false;
    *out_host = std::move(host);
    *out_port = port;
    return true;
}

}  // namespace xrtc
