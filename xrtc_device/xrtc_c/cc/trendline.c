// trendline.c — 窗口化最小二乘回归实现。

#include "cc/trendline.h"

#include <string.h>

void xrtc_trendline_init(XrtcTrendline *t) {
    if (t != NULL)
        memset(t, 0, sizeof(*t));
}

// 窗口满后做 OLS：slope = (nΣxy - ΣxΣy) / (nΣx² - (Σx)²)。
static void trendline_regress(XrtcTrendline *t) {
    double sum_x = 0.0, sum_y = 0.0, sum_xy = 0.0, sum_x2 = 0.0;
    for (uint32_t i = 0; i < t->count; ++i) {
        sum_x += t->x_ms[i];
        sum_y += t->y_ms[i];
        sum_xy += t->x_ms[i] * t->y_ms[i];
        sum_x2 += t->x_ms[i] * t->x_ms[i];
    }
    const double n = (double)t->count;
    const double denom = n * sum_x2 - sum_x * sum_x;
    if (denom == 0.0)
        return; // 全部样本 x 相同（异常输入），保留上次结果
    t->slope = (n * sum_xy - sum_x * sum_y) / denom;
    const uint32_t confidence =
        t->num_samples < XRTC_TRENDLINE_MIN_DELTAS ? t->num_samples
                                                   : XRTC_TRENDLINE_MIN_DELTAS;
    t->modified_trend = t->slope * (double)confidence * XRTC_TRENDLINE_GAIN;
}

bool xrtc_trendline_add(XrtcTrendline *t, int64_t arrival_us,
                        int64_t accum_delay_us) {
    if (t == NULL)
        return false;
    const double arrival_ms = (double)arrival_us / 1000.0;
    if (!t->origin_valid) {
        t->origin_ms = arrival_ms;
        t->origin_valid = true;
    }
    // 窗口满则滑动一格（丢弃最老样本）。
    if (t->count == XRTC_TRENDLINE_WINDOW) {
        memmove(t->x_ms, t->x_ms + 1, (XRTC_TRENDLINE_WINDOW - 1u) *
                                          sizeof(t->x_ms[0]));
        memmove(t->y_ms, t->y_ms + 1, (XRTC_TRENDLINE_WINDOW - 1u) *
                                          sizeof(t->y_ms[0]));
        --t->count;
    }
    t->x_ms[t->count] = arrival_ms - t->origin_ms;
    t->y_ms[t->count] = (double)accum_delay_us / 1000.0;
    ++t->count;
    ++t->num_samples;

    if (t->count < XRTC_TRENDLINE_WINDOW)
        return false;
    trendline_regress(t);
    return true;
}

double xrtc_trendline_slope(const XrtcTrendline *t) {
    return t != NULL ? t->slope : 0.0;
}

double xrtc_trendline_modified_trend(const XrtcTrendline *t) {
    return t != NULL ? t->modified_trend : 0.0;
}
