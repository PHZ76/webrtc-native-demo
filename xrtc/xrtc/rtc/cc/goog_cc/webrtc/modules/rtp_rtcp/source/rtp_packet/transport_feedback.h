/*
 *  Copyright (c) 2015 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_RTP_RTCP_SOURCE_RTCP_PACKET_TRANSPORT_FEEDBACK_H_
#define MODULES_RTP_RTCP_SOURCE_RTCP_PACKET_TRANSPORT_FEEDBACK_H_

#include <cstdint>
#include <cstdlib>
#include <vector>

namespace webrtc {
namespace rtcp {

// Convert to multiples of 0.25ms.
static constexpr int kDeltaScaleFactor = 250;

class ReceivedPacket {
 public:
  ReceivedPacket(uint16_t sequence_number, int16_t delta_ticks)
      : sequence_number_(sequence_number),
        delta_ticks_(delta_ticks),
        received_(true) {}
  explicit ReceivedPacket(uint16_t sequence_number)
      : sequence_number_(sequence_number), received_(false) {}
  ReceivedPacket(const ReceivedPacket&) = default;
  ReceivedPacket& operator=(const ReceivedPacket&) = default;

  uint16_t sequence_number() const { return sequence_number_; }
  int16_t delta_ticks() const { return delta_ticks_; }
  int32_t delta_us() const { return delta_ticks_ * kDeltaScaleFactor; }
  bool received() const { return received_; }

 private:
  uint16_t sequence_number_;
  int16_t delta_ticks_;
  bool received_;
};

// Lightweight parsed transport-wide congestion control feedback container.
class TransportFeedback {
 public:
  static constexpr int64_t kBaseTimeTickMs = 64;
  static constexpr int64_t kTimeWrapPeriodMs = kBaseTimeTickMs * (1LL << 24);

  TransportFeedback() = default;

  void SetBase(uint16_t base_seq_num,
               uint16_t packet_status_count,
               int32_t reference_time_ticks) {
    base_seq_num_ = base_seq_num;
    packet_status_count_ = packet_status_count;
    reference_time_ticks_ = reference_time_ticks;
  }

  void AddReceivedPacket(uint16_t sequence_number, int16_t delta_ticks) {
    received_packets_.emplace_back(sequence_number, delta_ticks);
  }

  uint16_t GetBaseSequence() const { return base_seq_num_; }
  uint16_t GetPacketStatusCount() const { return packet_status_count_; }
  const std::vector<ReceivedPacket>& GetReceivedPackets() const {
    return received_packets_;
  }

  int64_t GetReferenceTimestampMs() const {
    return kTimeWrapPeriodMs +
           static_cast<int64_t>(reference_time_ticks_) * kBaseTimeTickMs;
  }

  int64_t GetBaseTimeUs() const { return GetReferenceTimestampMs() * 1000; }

  int64_t GetBaseDeltaUs(int64_t prev_timestamp_us) const {
    const int64_t prev_ms = prev_timestamp_us / 1000;
    int64_t delta_ms = GetReferenceTimestampMs() - prev_ms;
    if (std::llabs(delta_ms - kTimeWrapPeriodMs) < std::llabs(delta_ms)) {
      delta_ms -= kTimeWrapPeriodMs;
    } else if (std::llabs(delta_ms + kTimeWrapPeriodMs) <
               std::llabs(delta_ms)) {
      delta_ms += kTimeWrapPeriodMs;
    }
    return delta_ms * 1000;
  }

 private:
  uint16_t base_seq_num_ = 0;
  uint16_t packet_status_count_ = 0;
  int32_t reference_time_ticks_ = 0;
  std::vector<ReceivedPacket> received_packets_;
};

}  // namespace rtcp
}  // namespace webrtc
#endif  // MODULES_RTP_RTCP_SOURCE_RTCP_PACKET_TRANSPORT_FEEDBACK_H_
