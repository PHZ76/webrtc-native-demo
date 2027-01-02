#ifndef XRTC_ICE_ICE_TYPES_H_
#define XRTC_ICE_ICE_TYPES_H_

#include <cstdint>
#include <string>

#include "net/network.h"

namespace xrtc {

/// @brief ICE 候选类型；当前不支持 relay。
enum class IceCandidateType : std::uint8_t {
    kHost = 0,
    kSrflx = 1,
    kPrflx = 2,
};

/// @brief 本地或远端 ICE 候选。
struct IceCandidateInfo {
    IceCandidateType type = IceCandidateType::kHost;
    std::string foundation;
    std::uint32_t priority = 0;
    SocketAddress address;
    /// 反射候选（srflx/prflx）对应的本地宿主 socket 绑定地址；host 候选与 address 相同。
    SocketAddress base_address;
    std::uint8_t  component = 1;
    /// ICE 代际标记（恒为 0；ICE restart 机制已移除，保留字段以兼容
    /// pair 同代际过滤逻辑，避免改动候选/pair 打标代码）。
    std::uint32_t generation = 0;
};

}  // namespace xrtc

#endif  // XRTC_ICE_ICE_TYPES_H_
