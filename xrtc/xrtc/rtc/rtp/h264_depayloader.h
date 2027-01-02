#ifndef XRTC_RTC_RTP_H264_DEPAYLOADER_H_
#define XRTC_RTC_RTP_H264_DEPAYLOADER_H_

#include <cstdint>
#include <memory>
#include <vector>

#include "rtc/rtp/rtp_packet.h"

namespace xrtc {

/// @brief 把同一帧的连续 H.264 RTP 包（按 seq 升序）转为 Annex-B 帧。
/// @details 与发送侧 H264Payloader 互逆；无状态，FU 重组状态按帧局部保存。
/// 支持 Single NALU / STAP-A / STAP-B / FU-A / FU-B；MTAP 等记日志丢弃。
class H264Depayloader {
 public:
    /// @brief 组出一帧 Annex-B（每个 NALU 前缀 00 00 00 01）。
    /// @param packets 同一 RTP 时间戳的连续包，按 seq 升序。
    /// @param out_frame 输出帧缓冲（追加前会先清空）。
    /// @param out_is_keyframe 帧内含 IDR/SPS/PPS（NAL 类型 5/7/8）时置 true。
    /// @return 产出非空帧返回 true。
    static bool Depayload(const std::vector<std::shared_ptr<RtpPacket>>& packets,
                          std::vector<std::uint8_t>* out_frame,
                          bool* out_is_keyframe);

 private:
    // 按 H.264 NAL 头判断是否为关键帧（NAL 类型 5/7/8 之一）。
    static bool IsKeyframe(const std::uint8_t* nalu_bytes, std::uint32_t len);
};

}  // namespace xrtc

#endif  // XRTC_RTC_RTP_H264_DEPAYLOADER_H_
