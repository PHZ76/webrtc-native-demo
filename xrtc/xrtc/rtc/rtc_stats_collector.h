#ifndef XRTC_RTC_RTC_STATS_COLLECTOR_H_
#define XRTC_RTC_RTC_STATS_COLLECTOR_H_

#include <cstdint>
#include <memory>
#include <vector>

#include "rtc/xrtc_api.h"

namespace xrtc {

class DataChannelManager;
class RtcpAgent;
class RtpReceiver;
class RtpSender;

/// @brief 聚合传输、RTP 收发器与数据通道的只读统计快照。
/// @details 纯只读：遍历 sender/receiver 及各子模块计数拼装 RtcStats，
/// 不改变任何状态；调用方负责持有 PeerConnection 的状态锁。
std::vector<RtcStats> CollectRtcStats(
    const std::vector<std::shared_ptr<RtpSender>>& senders,
    const std::vector<std::shared_ptr<RtpReceiver>>& receivers,
    RtcpAgent* rtcp,
    const DataChannelManager* data_channels);

}  // namespace xrtc

#endif  // XRTC_RTC_RTC_STATS_COLLECTOR_H_
