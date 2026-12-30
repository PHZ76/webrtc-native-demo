// ms_publisher.h — mediasoup SFU 发布会话。
// 流程：create → create_offer → publish → set_answer → start_capture → stop_capture → destroy。
// 支持远端 PLI/FIR 触发编码器强制 IDR 及 GCC 目标码率联动。
// 所有权：create 返回 owned，与 destroy 配对。

#ifndef MS_PUBLISHER_H_
#define MS_PUBLISHER_H_

#include <stdbool.h>
#include <stdint.h>

#include "xrtc.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MsPublisher MsPublisher;

typedef struct MsPublisherOpts {
    bool send_video;
    bool send_audio;
    const char *input_file; // NULL = lavfi 虚拟源（testsrc + anullsrc）
} MsPublisherOpts;

MsPublisher *ms_publisher_create(const MsPublisherOpts *opts);

/// @brief 建 PC、挂 sendonly 轨（v0/a0，stream s0）并生成 offer。
/// @param out_sdp 输出缓冲（建议 >= 16 KB），成功时 NUL 结尾。
bool ms_publisher_create_offer(MsPublisher *p, char *out_sdp, uint32_t cap);
/// @brief 应用 publish 响应里的服务端 answer SDP。
bool ms_publisher_set_answer(MsPublisher *p, const char *answer_sdp);

/// @brief 启动采集编码线程（视频/音频按 opts 开关）。
bool ms_publisher_start_capture(MsPublisher *p);
void ms_publisher_stop_capture(MsPublisher *p);

XrtcPeerConnectionState ms_publisher_state(MsPublisher *p);
/// @brief 汇总发送统计（outbound-rtp 条目的 packets/bytes 合计）。
void ms_publisher_send_stats(MsPublisher *p, uint64_t *packets,
                             uint64_t *bytes);

void ms_publisher_destroy(MsPublisher *p);

#ifdef __cplusplus
}
#endif

#endif // MS_PUBLISHER_H_
