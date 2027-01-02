#ifndef XRTC_RTC_CC_BITRATE_ALLOCATOR_H_
#define XRTC_RTC_CC_BITRATE_ALLOCATOR_H_

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>

namespace xrtc {

/// @brief 轨内「媒体/重传」拆分结果（ComputeRecoveryBudget 的输出）。
struct RecoveryBudget {
    std::uint32_t media_bps = 0;    ///< 下发给编码器的码率
    std::uint32_t rtx_cap_bps = 0;  ///< 重传令牌桶速率上限
};

/// @brief 把轨间分配结果按丢包率/RTT 拆成「编码器码率 + 重传预算」。
/// @details 稳态推导：丢包率 p 下每个媒体包的期望发送次数为 1/(1−p)
/// （重传包同概率再丢的几何级数），故媒体 = A×(1−p)、稳态重传需求 = A×p；
/// 重传令牌桶再乘突发系数 1.5（对齐 SCReAM CWND_OVERHEAD 的突发容忍，
/// 覆盖关键帧丢失的集中补包）并钳到 [100kbps, 20Mbps]（生产环境验证值）。
/// RTT 门（WebRTC 混合 NACK/FEC 思想）：RTT 超过重传有效窗口时重传到达
/// 已过播放期限，不再预留，媒体吃满分配值，RTX 只留地板。媒体下限
/// min_bps/2，上限 min(max_bps, allocated)。
/// @param loss_rate 已滤波的丢包率 [0,1]，内部钳到 [0, 0.5]。
/// @param rtt_ms   平滑 RTT；0 表示未知（按重传有效处理）。
/// 纯函数，无线程与状态要求。
RecoveryBudget ComputeRecoveryBudget(std::uint32_t allocated_bps,
                                     std::uint32_t min_bps,
                                     std::uint32_t max_bps,
                                     double loss_rate,
                                     std::uint32_t rtt_ms);

/// @brief 恢复参数下发滞回：变化不足 max(30kbps, 5%) 时不更新，
/// 避免丢包噪声刷编码器码率。
bool ShouldPushRecoveryUpdate(std::uint32_t applied_bps,
                              std::uint32_t next_bps);

/// @brief 丢包滤波器：1s 短窗取 max，3s 历史窗线性衰减加权取
/// max，输入钳 [0, 0.5]。
/// @details 对突发丢包快速响应（短窗 max），对恢复慢放手（历史窗衰减后仍
/// 参与取 max），防止单次低样本让重传预算瞬间塌掉。非线程安全，由
/// BitrateAllocator 内部锁串行化。
class LossRateFilter {
 public:
    /// @brief 喂入一个原始丢包率样本，返回滤波后的丢包率。
    double Update(double raw_loss, std::uint64_t now_ms);

 private:
    static constexpr std::int64_t kShortWindowMs = 1000;
    static constexpr std::int64_t kHistoryWindowMs = 3000;

    struct HistorySample {
        double loss = 0.0;
        std::int64_t time_ms = -1;
    };

    bool initialized_ = false;
    double short_max_ = 0.0;
    std::int64_t short_start_ms_ = -1;
    std::array<HistorySample, 10> history_{};
};

/// @brief 分配器对每轨的下发结果（经滞回后的生效值）。
struct TrackAllocation {
    std::uint32_t media_bps = 0;  ///< 编码器码率
    std::uint32_t nack_bps = 0;   ///< NACK 重传令牌桶速率上限
};

/// @brief 轨级带宽分配器：把 GCC 的总目标码率拆成各发送轨的
/// {编码器码率, NACK 带宽}。
/// @details 两级流水线：
/// 1. 轨间分配（语义对齐 WebRTC BitrateAllocator）：每路先保 min（total <
///    sum(min) 时也照发 min，允许超过总量）；剩余按 bitrate_priority 比例
///    分配，每路封顶 max（0=不限）。
/// 2. 轨内拆分：视频轨按丢包率/RTT 经 ComputeRecoveryBudget 拆出媒体预算
///    与 NACK 桶（丢包/RTT 来自 OnReceiverReport，GCC 估算不变时丢包变化
///    也会触发重拆）；音频轨不拆分，媒体与 NACK 桶都等于分配值（固定
///    码率，恰好覆盖 50% 丢包的稳态重传需求）。
/// 下发规则：普通轨分配值变化直接生效（去抖 = 分配值变化才回调，保证小步
/// 调整也能收敛到精确值）；simulcast 轨在 GCC 周期通知时持续回调，驱动砍层/
/// 恢复时间窗口。滞回 max(30kbps, 5%) 只作用于丢包/RTT 驱动的重拆（RR 路径），
/// 挡住丢包测量噪声；UpdateConfig 强制重推一次。
/// 线程模型：所有公开接口线程安全；回调在调用线程同步触发（PC 侧负责
/// 经用户任务队列异步转投）。
class BitrateAllocator {
 public:
    using AllocationFn = std::function<void(const TrackAllocation&)>;
    /// @brief 观察者键：调用方自选的不透明标识（PC 用 RtpSender* 地址）。
    using Key = std::uintptr_t;

    /// @brief 注册一路发送轨；若已有上轮目标码率则立即按新成员重分配。
    /// @param ssrc 媒体 SSRC，用于 OnReceiverReport 按 RR 定位本轨。
    void AddObserver(Key key, std::uint32_t min_bps, std::uint32_t max_bps,
                     double priority, std::uint32_t ssrc, bool is_audio,
                     AllocationFn fn);
    void RemoveObserver(Key key);
    /// @brief 设置 simulcast 的生效码率提供者及配置 target 之和。
    /// @details 生效值用于观察实际存活层；GCC desired 取生效值与配置 target
    /// 之和的较大者，避免砍层后探测上限低于层恢复门槛。传空函数恢复普通轨行为。
    void SetEffectiveMediaProvider(
        Key key, std::function<std::uint32_t()> fn,
        std::uint32_t configured_target_bps = 0);
    /// @brief 运行中改配置并立即重分配（以最近一次目标码率为输入）；
    /// 该轨忽略滞回强制重推一次，保证显式配置立即生效。
    void UpdateConfig(Key key, std::uint32_t min_bps, std::uint32_t max_bps,
                      double priority);
    /// @brief GCC 总目标码率更新入口。
    void OnTargetBitrate(std::uint32_t total_bps);
    /// @brief 远端 RR 输入（按 ssrc 定位轨）：更新丢包滤波/RTT 并用最近
    /// 分配值重算轨内拆分——GCC 估算不变、仅丢包率变化时也触发重分配。
    /// @param raw_loss 原始丢包率 [0,1]（内部滤波并钳 [0,0.5]）。
    /// @param rtt_ms   平滑 RTT；0 表示未知。
    void OnReceiverReport(std::uint32_t ssrc, double raw_loss,
                          std::uint32_t rtt_ms);

    /// @brief 各轨分配值之和（轨间分配输出，未拆）。
    std::uint32_t AllocatedSumBps() const;
    /// @brief 回写给 `GccController::SetDesiredBitrate` 的值（ALR/探测调度）；
    /// 普通轨取生效媒体预算，simulcast 另保留配置 target 作为恢复探测空间。
    std::uint32_t DesiredBitrateBps() const;
    std::uint32_t LastTargetBps() const;

 private:
    struct Observer {
        std::uint32_t min_bps = 0;
        std::uint32_t max_bps = 0;  // 0 = 不限
        double priority = 1.0;
        std::uint32_t ssrc = 0;
        bool is_audio = false;
        AllocationFn fn;
        std::uint32_t last_alloc = 0;
        bool has_alloc = false;
        bool force_push = false;  // UpdateConfig 置位，下次重推后清除
        // 轨内拆分状态
        LossRateFilter loss;
        double filtered_loss = 0.0;
        std::uint32_t rtt_ms = 0;              // 0 = 未知
        std::uint32_t applied_media_bps = 0;
        std::uint32_t applied_nack_bps = 0;
        // simulcast 轨的实际生效值与配置 target（空 = 普通轨）。
        std::function<std::uint32_t()> effective_media_fn;
        std::uint32_t configured_target_bps = 0;
    };

    // 以 last_target_bps_ 为输入重算分配，回调在锁外触发。
    void Reallocate();
    // 纯计算：返回每路分配值。调用前须持锁。
    std::map<Key, std::uint32_t> ComputeLocked() const;
    // 由分配值算出该轨的目标拆分（音频不拆）。调用前须持锁。
    TrackAllocation ComputeTrackLocked(const Observer& obs) const;
    // RR 路径滞回比对：变化超 max(30kbps, 5%) 才更新 applied_* 并返回
    // true。调用前须持锁。
    bool ApplyTrackHysteresisLocked(Observer& obs);

    mutable std::mutex mu_;
    std::map<Key, Observer> observers_;  // map 保证确定性迭代顺序
    std::uint32_t last_target_bps_ = 0;
    std::uint32_t allocated_sum_bps_ = 0;
};

}  // namespace xrtc

#endif  // XRTC_RTC_CC_BITRATE_ALLOCATOR_H_
