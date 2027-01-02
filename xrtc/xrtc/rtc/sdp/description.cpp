// RFC 4566 通用 SDP 解析实现。
//
// 此层只保存行级结构，不解释 ICE、DTLS 或 RTP 语义；协商层基于这些属性再进行
// WebRTC 字段提取。Offer/Answer 文本由 negotiation.cpp 直接生成，本层不做序列化。

#include "rtc/sdp/description.h"

#include <cstring>
#include <string_view>

#include "net/logger.h"

namespace xrtc {

namespace {

constexpr std::string_view kVersion   = "v=";
constexpr std::string_view kSession   = "s=";
constexpr std::string_view kMedia     = "m=";
constexpr std::string_view kAttribute = "a=";

bool StartsWith(std::string_view line, std::string_view prefix) {
    return line.size() >= prefix.size() &&
           std::memcmp(line.data(), prefix.data(), prefix.size()) == 0;
}

SdpAttribute ParseAttribute(std::string_view payload) {
    SdpAttribute attr;
    const auto colon = payload.find(':');
    if (colon == std::string_view::npos) {
        attr.name.assign(payload);
    } else {
        attr.name.assign(payload.substr(0, colon));
        attr.value.assign(payload.substr(colon + 1));
    }
    return attr;
}

bool ParseUint64(std::string_view text, std::uint64_t* out) {
    std::uint64_t value = 0;
    bool has_digit = false;
    for (char c : text) {
        if (c < '0' || c > '9') {
            break;
        }
        value = value * 10 + static_cast<std::uint64_t>(c - '0');
        has_digit = true;
    }
    if (!has_digit) {
        return false;
    }
    *out = value;
    return true;
}

}  // namespace

bool SdpDescription::Deserialize(const std::string& sdp) {
    if (sdp.empty()) {
        return false;
    }
    // 复用对象解析新 SDP 时先清空，避免旧的 m-line / candidate / 属性混入。
    *this = SdpDescription{};
    const char* current = sdp.data();
    const char* const end = current + sdp.size();

    while (current < end) {
        const char* newline = static_cast<const char*>(
            std::memchr(current, '\n', static_cast<std::size_t>(end - current)));
        const char* line_end = newline != nullptr ? newline : end;
        if (line_end > current && *(line_end - 1) == '\r') {
            --line_end;
        }

        const std::string_view line(
            current, static_cast<std::size_t>(line_end - current));
        if (line.size() >= kSdpPrefixLen) {
            const std::string_view payload = line.substr(kSdpPrefixLen);
            if (StartsWith(line, kMedia)) {
                if (media_descriptions.size() >= kMaxSdpMediaCount) {
                    XRTC_LOGW("sdp: too many m= lines, ignoring");
                } else {
                    SdpMediaDescription media;
                    media.media_name.assign(payload);
                    media_descriptions.push_back(std::move(media));
                }
            } else if (!media_descriptions.empty()) {
                if (StartsWith(line, kAttribute)) {
                    auto& media = media_descriptions.back();
                    if (media.attributes.size() < kMaxSdpAttributesCount) {
                        media.attributes.push_back(ParseAttribute(payload));
                    } else {
                        XRTC_LOGW("sdp: media a= attributes exceed limit");
                    }
                }
            } else if (StartsWith(line, kSession)) {
                session_name.assign(payload);
            } else if (StartsWith(line, kVersion)) {
                ParseUint64(payload, &version);
            } else if (StartsWith(line, kAttribute)) {
                if (session_attributes.size() < kMaxSdpAttributesCount) {
                    session_attributes.push_back(ParseAttribute(payload));
                } else {
                    XRTC_LOGW("sdp: session a= attributes exceed limit");
                }
            }
        }

        if (newline == nullptr) {
            break;
        }
        current = newline + 1;
    }
    return true;
}

}  // namespace xrtc
