/*
 *  Copyright (c) 2015 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_PACING_PACKET_ROUTER_H_
#define MODULES_PACING_PACKET_ROUTER_H_

#include "api/transport/network_types.h"
#include "rtc_base/constructor_magic.h"

#include <stddef.h>
#include <stdint.h>

namespace webrtc {

// PacketRouter routes probe/padding generation requests from PacedSender
// to the host transport layer.
class PacketRouter {
 public:
  PacketRouter() = default;
  virtual ~PacketRouter() = default;

  // Emits a padding/probe packet of approximately |target_size_bytes| and
  // returns the actual aligned byte size emitted (0 if none sent).
  virtual size_t SendPadding(size_t target_size_bytes,
                             const PacedPacketInfo& cluster_info) = 0;
};

}  // namespace webrtc
#endif  // MODULES_PACING_PACKET_ROUTER_H_
