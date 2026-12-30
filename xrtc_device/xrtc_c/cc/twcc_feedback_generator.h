// twcc_feedback_generator.h — 接收端 TWCC 反馈生成器。
// 记录入站 RTP 的 transport-wide 序号与到达时刻，周期性编码为 RTCP
// transport-cc feedback（PT=205, FMT=15）发送，供对端 GCC 估计带宽。
// 内部互斥锁保护，发送回调在 maybe_generate 调用线程锁外同步触发。

#ifndef XRTC_CC_TWCC_FEEDBACK_GENERATOR_H_
#define XRTC_CC_TWCC_FEEDBACK_GENERATOR_H_

#include <stdbool.h>
#include <stdint.h>

#include "rtcp/rtcp_handler.h" // XrtcRtcpSendFn

#ifdef __cplusplus
extern "C" {
#endif

typedef struct XrtcTwccFbGen XrtcTwccFbGen;

XrtcTwccFbGen *xrtc_twcc_fb_create(void);
void xrtc_twcc_fb_destroy(XrtcTwccFbGen *g);

/// @brief 明文 RTCP 出站回调，通常绑定 ICE 发送通道。
void xrtc_twcc_fb_set_send(XrtcTwccFbGen *g, XrtcRtcpSendFn fn, void *user);
/// @brief feedback 的 RTCP sender SSRC（通常取 RtcpHandler 的本地 SSRC）。
void xrtc_twcc_fb_set_sender_ssrc(XrtcTwccFbGen *g, uint32_t ssrc);

/// @brief 记录一条到达的包（带 transport-wide 序号）。ICE I/O 线程调用。
/// @param arrival_us 到达时刻（µs 精度单调钟）。
/// @param media_ssrc 包的媒体 SSRC；feedback 的 media source SSRC 字段
/// 取最近收到包的 SSRC（对齐 libwebrtc 行为）。填 0 会被 Chrome 静默丢弃。
void xrtc_twcc_fb_add_packet(XrtcTwccFbGen *g, uint16_t sequence,
                             uint64_t arrival_us, uint32_t media_ssrc);

/// @brief 周期驱动：满足触发条件（距上次反馈 >= 50ms，或缓冲 >= 20 包，
/// 或窗口已满）时构造并发送一条 feedback。TimerQueue 线程调用。
void xrtc_twcc_fb_maybe_generate(XrtcTwccFbGen *g, uint64_t now_ms);

#ifdef __cplusplus
}
#endif

#endif // XRTC_CC_TWCC_FEEDBACK_GENERATOR_H_
