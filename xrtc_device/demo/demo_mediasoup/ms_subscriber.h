// ms_subscriber.h — mediasoup SFU 订阅管理器（共享单条接收 PeerConnection）。
// 按 mid 映射 producer 会话，支持服务端重协商（renegotiate）、槽位复用与失败恢复。
// 线程模型：通知回调在 WS 读线程仅解析入队；信令请求与 PC 操作在 worker 线程串行执行。
// 所有权：create 返回 owned，与 destroy 配对（= stop + 释放共享 PC 与全部会话）。

#ifndef MS_SUBSCRIBER_H_
#define MS_SUBSCRIBER_H_

#include <stdbool.h>
#include <stdint.h>

#include "ms_signaling.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MsSubscriber MsSubscriber;

typedef struct MsSubscriberOpts {
    const char *self_peer_id; // join 响应的 peerId（跳过自己）
    const char *self_name;    // 本端 displayName（跳过自己）
} MsSubscriberOpts;

MsSubscriber *ms_subscriber_create(MsSignaling *sig,
                                   const MsSubscriberOpts *opts);

/// @brief 拉存量 producer 目录 + 注册通知 + 启动订阅 worker 线程。
bool ms_subscriber_start(MsSubscriber *s, char *err, uint32_t err_cap);
/// @brief 添加 watch 成员名（仅 start 前调用有效；空集 = 订阅全部）。
bool ms_subscriber_watch(MsSubscriber *s, const char *name);

/// @brief 全部会话（含已关闭）累计收到的媒体帧数。
uint64_t ms_subscriber_total_frames(MsSubscriber *s);
/// @brief 打印各会话状态到 stdout（5s 节拍由调用方控制）。
void ms_subscriber_print_stats(MsSubscriber *s);

void ms_subscriber_destroy(MsSubscriber *s);

#ifdef __cplusplus
}
#endif

#endif // MS_SUBSCRIBER_H_
