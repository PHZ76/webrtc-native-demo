// trendline.h — 排队延迟趋势估计（滑动窗口 OLS 线性回归）。
// 对最近 20 个 (到达时刻, 累加延迟 D) 样本做最小二乘回归，输出置信度缩放后的
// modified_trend = slope × min(num_samples, 60) × 4.0，供拥塞状态机与 gamma 比较。

#ifndef XRTC_CC_TRENDLINE_H_
#define XRTC_CC_TRENDLINE_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XRTC_TRENDLINE_WINDOW 20u      ///< 回归窗口样本数
#define XRTC_TRENDLINE_MIN_DELTAS 60u  ///< 置信度满增益所需累计样本数
#define XRTC_TRENDLINE_GAIN 4.0        ///< modified trend 增益

typedef struct XrtcTrendline {
    double x_ms[XRTC_TRENDLINE_WINDOW]; ///< 到达时刻（相对原点，ms）
    double y_ms[XRTC_TRENDLINE_WINDOW]; ///< 累加延迟 D（ms）
    uint32_t count;       ///< 窗口内样本数（≤ WINDOW）
    uint32_t num_samples; ///< 累计样本数（置信度缩放用，无封顶累加）
    double origin_ms;     ///< x 原点（首个样本到达时刻），防大数误差
    bool origin_valid;
    double slope;          ///< 最近一次回归斜率（ms 延迟 / ms 时间）
    double modified_trend; ///< 最近一次置信度缩放后的趋势（与 gamma 比较）
} XrtcTrendline;

void xrtc_trendline_init(XrtcTrendline *t);

/// @brief 喂入一个样本（已配对且已接收的包）。
/// @param arrival_us 到达时刻（TWCC 参考时钟域，µs）。
/// @param accum_delay_us 该样本对应的累加延迟 D（µs）。
/// @return 本次是否完成回归（窗口满后才回归）。
bool xrtc_trendline_add(XrtcTrendline *t, int64_t arrival_us,
                        int64_t accum_delay_us);

/// @brief 最近一次回归斜率（原始值）。
double xrtc_trendline_slope(const XrtcTrendline *t);

/// @brief 最近一次 modified trend（slope × min(num_samples,60) × 4.0）。
double xrtc_trendline_modified_trend(const XrtcTrendline *t);

#ifdef __cplusplus
}
#endif

#endif // XRTC_CC_TRENDLINE_H_
