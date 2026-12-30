// gcc_controller.h — 发送端 GCC 拥塞控制器。
// 基于 TWCC 反馈的延迟趋势（InterArrival + OLS Trendline）与丢包率（EMA）双路估计，
// 结合 AIMD 节流、确认吞吐封顶与带宽探测输出目标码率。
// 内嵌无锁结构，须由调用方串行化；目标码率变化时同步触发回调。

#ifndef XRTC_CC_GCC_CONTROLLER_H_
#define XRTC_CC_GCC_CONTROLLER_H_

#include <stdbool.h>
#include <stdint.h>

#include "cc/inter_arrival.h"
#include "cc/packet_send_record.h"
#include "cc/probe_controller.h"
#include "cc/trendline.h"

#ifdef __cplusplus
extern "C" {
#endif

/// @brief 目标码率通知回调（上层据此调整编码器码率）。
typedef void (*XrtcGccTargetBitrateFn)(uint32_t target_bps, void *user);

/// @brief 拥塞状态：由 modified_trend 与自适应 gamma 比较驱动。
/// overuse = 排队持续加深（降码率）；underuse = 队列消退（保持）。
typedef enum XrtcGccState {
    XRTC_GCC_STATE_NORMAL = 0,
    XRTC_GCC_STATE_OVERUSE,
    XRTC_GCC_STATE_UNDERUSE,
} XrtcGccState;

typedef struct XrtcGccConfig {
    uint32_t min_bps;   ///< 钳位下限；0 = 默认 30000（30kbps）
    uint32_t max_bps;   ///< 钳位上限；0 = 默认 10000000（10Mbps）
    uint32_t start_bps; ///< 初始目标码率；0 = 默认 300000（300kbps）
    XrtcGccTargetBitrateFn on_target_bitrate; ///< 可空（仅观测 getter）
    void *user;
} XrtcGccConfig;

// 约覆盖 50ms 反馈间隔下的 3.2 秒，迟到确认仅在此范围内纠正。
#define XRTC_GCC_LOSS_WINDOWS 64u

typedef struct XrtcGccController {
    XrtcGccConfig config;
    XrtcPacketSendRecord send_log;
    XrtcProbeController probe;
    uint32_t target_bps;

    // 丢包统计（EMA 平滑的窗口丢包率，0~1）。
    uint64_t last_feedback_ms; // 仅新配对的反馈刷新
    bool has_feedback;
    uint32_t loss_window;
    double loss_weight[XRTC_GCC_LOSS_WINDOWS]; // 各窗口每个丢包对当前 EMA 的贡献
    double loss_ratio_ema;
    bool loss_ema_inited;
    uint32_t feedback_count;  ///< 累计处理的反馈报文数
    uint32_t last_window_lost;    ///< 最近窗口：丢失数（已配对）
    uint32_t last_window_received;///< 最近窗口：到达数（已配对）

    // 排队延迟估计：InterArrival 5ms 分组吸收视频帧内突发，
    // 组间差分 d 与累加延迟 D 由模块维护；inter/accum 为诊断镜像。
    XrtcInterArrival ia;
    int64_t inter_delay_us;   ///< 最近一次组间延迟差（µs，可正可负）
    int64_t accum_delay_us;   ///< 累加延迟 D（µs，可正可负）

    // TWCC reference time 回绕展开（24 位 ×64ms，~12.4 天周期）：
    // 每次反馈取最近展开，arrival_offset 把记录校正到连续 64 位时间轴。
    bool ref_valid;
    int64_t last_ref_us;

    // 趋势估计：窗口化 OLS 回归 + 置信度缩放。
    double smoothed_delay_us; // 回归前的平滑累加延迟
    int64_t delay_history_us[XRTC_TRENDLINE_WINDOW]; // 窗口前的原始 D
    XrtcTrendline trendline;

    // 拥塞状态机：modified_trend 与 gamma 比较 + 迟滞。
    // 进入 overuse 需连续 2 次信号（防单窗口毛刺）；退出即刻生效。
    double gamma;
    uint64_t gamma_update_ms;
    bool gamma_updated;
    XrtcGccState state;
    uint32_t overuse_pending; ///< 连续 overuse 信号计数

    // AIMD 调整节流：同方向两次调整至少间隔 200ms；降后升另有 500ms 恢复等待。
    uint64_t last_adjust_ms;
    int last_adjust_dir; ///< 上次调整方向：+1 升 / -1 降 / 0 无

    // 增长策略：首次拥塞前乘法爬坡，拥塞后加性恢复；underuse 保持不升。
    bool seen_congestion;

    // 确认吞吐估计：1s 翻滚窗口统计确认字节，升码率封顶为确认吞吐的 1.5 倍。
    uint64_t ack_window_start_ms;
    uint64_t ack_window_bytes;
    uint32_t ack_bps;
} XrtcGccController;

/// @brief 初始化；cfg 为 NULL 时全默认。target_bps 初值 = start_bps。
void xrtc_gcc_init(XrtcGccController *g, const XrtcGccConfig *cfg);

/// @brief 记录一个已发出的包（rtp_sender 的 on_twcc_sent 入口）。
void xrtc_gcc_on_sent(XrtcGccController *g, uint16_t twcc_seq,
                      uint32_t bytes, uint64_t send_time_us,
                      uint16_t probe_id, bool is_padding);

/// @brief 处理一条 TWCC 反馈报文（rtcp_handler 的 on_twcc_raw 入口，
/// 含 4 字节公共头的完整单包视图）。
/// @param now_ms 当前单调钟（ms），用于调整节流；自测注入虚拟时间。
void xrtc_gcc_on_feedback(XrtcGccController *g, const uint8_t *data,
                          uint32_t len, uint64_t now_ms);

XrtcProbePlan xrtc_gcc_probe_tick(XrtcGccController *g, bool ready,
                                 uint64_t now_ms);
void xrtc_gcc_probe_finish(XrtcGccController *g, uint16_t probe_id,
                           uint64_t now_ms);
void xrtc_gcc_reset_probe(XrtcGccController *g);

/// @brief 设置起始码率（立即生效为当前目标，用于与编码器初始值对齐）。
/// 0 忽略；视作重新起跑，清空发送记录、估计历史与调整节流状态；目标
/// 变化时同步触发 on_target_bitrate 回调。
void xrtc_gcc_set_start_bps(XrtcGccController *g, uint32_t start_bps);

/// @brief 更新钳位上下限（0 = 默认），当前目标越界时立即钳位并回调。
void xrtc_gcc_set_bitrate_limits(XrtcGccController *g, uint32_t min_bps,
                                 uint32_t max_bps);

/// @brief 当前目标码率（bps）。
uint32_t xrtc_gcc_target_bps(const XrtcGccController *g);

/// @brief 当前 EMA 丢包率（0~1，统计/日志用）。
double xrtc_gcc_loss_ratio(const XrtcGccController *g);

/// @brief 当前延迟趋势（modified trend，与 自适应 gamma 比较判定拥塞）。
double xrtc_gcc_delay_trend(const XrtcGccController *g);

/// @brief 当前拥塞状态。
XrtcGccState xrtc_gcc_state(const XrtcGccController *g);

/// @brief 状态名（日志/测试用）："normal"/"overuse"/"underuse"。
const char *xrtc_gcc_state_name(XrtcGccState state);

/// @brief 状态机迁移（内部函数，on_feedback 调用；自测直接驱动）。
/// @param modified_trend 当前趋势值（ms），与 自适应 gamma 比较。
void xrtc_gcc_update_state(XrtcGccController *g, double modified_trend);

#ifdef __cplusplus
}
#endif

#endif // XRTC_CC_GCC_CONTROLLER_H_
