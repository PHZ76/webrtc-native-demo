// inter_arrival.h — 发送时刻 5ms 分组与组间延迟差分（InterArrival）。
// 将 5ms 内的帧内突发归入同组，以组尾包为代表计算组间延迟差 d 及累加延迟 D，
// 避免帧内突发在链路上展宽导致误判拥塞。零堆分配，须由调用方串行化。

#ifndef XRTC_CC_INTER_ARRIVAL_H_
#define XRTC_CC_INTER_ARRIVAL_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XRTC_INTER_ARRIVAL_GROUP_US 5000u

/// @brief 组间样本（完成一个组间差分时产出）。
typedef struct XrtcInterArrivalSample {
    int64_t arrival_us; ///< 本组代表（组尾包）到达时刻，供 trendline x 轴
    int64_t d_us;       ///< 组间延迟差（µs，可正可负）
    int64_t accum_us;   ///< 累加延迟 D（µs，会话级）
} XrtcInterArrivalSample;

typedef struct XrtcInterArrival {
    bool group_valid;
    uint64_t group_first_send_us;
    uint64_t group_last_send_us;
    int64_t group_last_arrival_us;
    bool prev_valid;
    uint64_t prev_send_us;
    int64_t prev_arrival_us;
    int64_t accum_delay_us;
} XrtcInterArrival;

void xrtc_inter_arrival_init(XrtcInterArrival *ia);

/// @brief 喂入已配对且已接收的包。
/// @return true 表示完成一个组间样本（out 已填）；false 表示组内累积中。
bool xrtc_inter_arrival_add(XrtcInterArrival *ia, uint64_t send_us,
                            int64_t arrival_us, XrtcInterArrivalSample *out);

#ifdef __cplusplus
}
#endif

#endif // XRTC_CC_INTER_ARRIVAL_H_
