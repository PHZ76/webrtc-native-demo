#ifndef XRTC_RTC_CC_TWCC_SEQUENCE_ALLOCATOR_H_
#define XRTC_RTC_CC_TWCC_SEQUENCE_ALLOCATOR_H_

#include <atomic>
#include <cstdint>

namespace xrtc {

/// @brief 会话级 transport-wide 序号分配器。
/// @details GCC 要求同一传输上的所有 RTP 流（媒体/RTX/探测包）共享一个
/// 单调递增的 transport-wide sequence 空间；由 PeerConnectionImpl 持有，
/// 经 shared_ptr 注入各 RtpSender 与 GccController。
class TwccSequenceAllocator {
 public:
    std::uint16_t Next() { return next_.fetch_add(1); }

 private:
    std::atomic<std::uint16_t> next_{0};
};

}  // namespace xrtc

#endif  // XRTC_RTC_CC_TWCC_SEQUENCE_ALLOCATOR_H_
