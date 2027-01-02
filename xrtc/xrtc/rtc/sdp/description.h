#ifndef XRTC_RTC_SDP_DESCRIPTION_H_
#define XRTC_RTC_SDP_DESCRIPTION_H_

#include <cstdint>
#include <string>
#include <vector>

namespace xrtc {

/// SDP 行类型前缀（例如 "v="、"a="）的长度。
inline constexpr std::size_t kSdpPrefixLen           = 2;
inline constexpr std::size_t kMaxSdpMediaCount       = 32;
inline constexpr std::size_t kMaxSdpAttributesCount  = 256;

/// @brief 一条 SDP 属性（a=）。
/// @note name 必填；value 为空表示无冒号值的属性，例如 a=rtcp-mux。
struct SdpAttribute {
    std::string name;
    std::string value;
};

/// @brief 单条媒体描述及其媒体级属性。
struct SdpMediaDescription {
    std::string media_name;            // m= 行内容（不含 "m=" 前缀）
    std::vector<SdpAttribute> attributes;
};

/// @brief RFC 4566 SDP 文本的内存表示。
///
/// 本类保留通用 SDP 字段，不解释 WebRTC 协商语义；后者由 negotiation.h
/// 中的辅助函数负责。
class SdpDescription {
 public:
    std::uint64_t version = 0;
    std::string session_name;
    std::vector<SdpAttribute> session_attributes;
    std::vector<SdpMediaDescription> media_descriptions;

    /// @brief 解析 SDP 文本并写入当前对象（解析前会先清空已有字段）。
    /// @return 文本格式及数量限制均合法时为 true。
    bool Deserialize(const std::string& sdp);
};

}  // namespace xrtc

#endif  // XRTC_RTC_SDP_DESCRIPTION_H_
