#ifndef XRTC_RTC_CC_SIMULCAST_RATE_ALLOCATOR_H_
#define XRTC_RTC_CC_SIMULCAST_RATE_ALLOCATOR_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#include "rtc/xrtc_api.h"

namespace xrtc {

/// @brief simulcast 单层的带宽参数（设计档位表见 simulcast-design.md §1）。
struct SimulcastLayerConfig {
    std::uint32_t min_bps = 0;      ///< 砍层线：分不到 min 持续 2s 砍该层
    std::uint32_t target_bps = 0;   ///< 常态目标码率（恢复判定的基准）
    std::uint32_t max_bps = 0;      ///< 上限；0 表示不限
};

/// @brief 层间分配器内部输出：在对应用户可见的 SimulcastLayerUpdate 基础上
///        多出 nack_bps（该层 NACK 重传令牌桶上限），由库内部配置到各层
///        发送流，不外露给应用。索引即 spatial layer。
struct SimulcastLayerInternal {
    bool active = false;
    std::uint32_t bitrate_bps = 0;
    std::uint32_t nack_bps = 0;
};

/// @brief simulcast 视频轨的层间码率分配器（砍层/恢复）。
/// @details 位于 BitrateAllocator 之后：轨级 {media, nack} 预算 → 各层
/// 内部状态 {active, bitrate_bps, nack_bps}（对应用户只看到 active/bitrate）。
/// 算法（simulcast-design.md §3.3）：
/// 1. 分配：低层优先——先按 target 从低层到高层喂，余量再从低层到高层
///    喂到 max；每层分到的量钳在 [min, max]。
/// 2. 砍层：某层分到的量 < min 持续 2s → 该层停用（starvation 期间保持
///    原码率不变，避免质量悬崖）；min=0 的层永不砍。
/// 3. 恢复：层停用后需过 5s 冷却期，且存活层分完后余量 ≥ 该层
///    target×1.2 持续 3s 才重开；冷却期内整轨只许降（不升码率、不升层）。
/// 4. NACK 预算按各层码率比例拆分（内部使用，配置到各层发送流）。
/// 线程模型：非线程安全，由 PC 串行化（同 BitrateAllocator 的调用线程）；
/// 回调在 OnTrackBudget 调用线程同步触发。时间由调用方以 now_ms 注入
/// （单调毫秒），便于确定性测试。
class SimulcastRateAllocator {
 public:
    using UpdateCallback =
        std::function<void(const std::vector<SimulcastLayerInternal>&)>;

    /// @param layers 从低层到高层；至少 1 层（单流时 PC 不走此类）。
    /// @param cb 层状态变化回调（索引 = spatial layer）。
    SimulcastRateAllocator(std::vector<SimulcastLayerConfig> layers,
                           UpdateCallback cb);

    /// @brief 喂入轨级预算（BitrateAllocator 对视频轨的 TrackAllocation）。
    /// @param now_ms  单调毫秒时间戳。
    /// @param media_bps 视频轨媒体预算；0 表示无带宽（各层进入砍层计时）。
    /// @param nack_bps  视频轨 NACK 总预算，按层码率比例拆分（内部使用）。
    void OnTrackBudget(std::uint64_t now_ms, std::uint32_t media_bps,
                       std::uint32_t nack_bps);

    /// @brief 存活层码率之和（回写 GCC desired bitrate 用，防 ALR 震荡）。
    std::uint32_t ActiveBitrateSumBps() const;
    std::size_t ActiveCount() const { return active_count_; }
    /// @brief 最近一次下发的内部层状态（索引 = spatial layer，含 nack_bps）。
    const std::vector<SimulcastLayerInternal>& LastStatus() const {
        return applied_;
    }

 private:
    static constexpr std::int64_t kDropWindowMs = 2000;     ///< 砍层 sustained
    static constexpr std::int64_t kRecoverWindowMs = 3000;  ///< 恢复 sustained
    static constexpr std::int64_t kCooldownMs = 5000;       ///< 砍层冷却
    // 码率下发滞回：层码率纯变化（层集合不变）时变化超过
    // max(25kbps, 5%) 才推给编码器，避免 GCC 抖动刷重建。
    static constexpr std::uint32_t kBitratePushFloorBps = 25u * 1000u;
    static constexpr double kBitratePushRatio = 0.05;
    // 恢复判定冗余系数：余量 ≥ target×1.2 才重开（design §3.3）。
    static constexpr double kRecoverHeadroomRatio = 1.2;

    struct LayerState {
        SimulcastLayerConfig cfg;
        bool active = true;
        std::int64_t below_since_ms = -1;   // 挨饿计时起点；-1 = 未挨饿
        std::int64_t above_since_ms = -1;   // 恢复计时起点；-1 = 未满足
        std::int64_t cooldown_until_ms = -1;  // 砍层冷却截止；-1 = 无冷却
    };

    // 低层优先分配（含 target pass 与 max pass）；返回各层分到的量，
    // 仅统计存活层。调用前须按当前 active 集合语义调用。
    std::vector<std::uint32_t> Allocate(std::uint32_t media_bps) const;
    // 仅 pass 1（各存活层喂到 target）：恢复判定以「存活层喂到 target 后
    // 的剩余量」为基准（对齐设计「带宽 > 该层 target×1.2」的语义）。
    std::vector<std::uint32_t> AllocateTargets(std::uint32_t media_bps) const;
    // 按码率比例把 nack 预算拆给存活层（余数给最低层，保证和精确）。
    std::vector<std::uint32_t> SplitNack(std::uint32_t nack_bps,
                                         const std::vector<std::uint32_t>&
                                             shares) const;
    bool ShouldPushBitrate(std::uint32_t applied, std::uint32_t next) const;
    void Emit(const std::vector<std::uint32_t>& shares,
              const std::vector<std::uint32_t>& nacks);

    std::vector<LayerState> layers_;
    UpdateCallback cb_;
    std::vector<SimulcastLayerInternal> applied_;  // 上次下发的内部层状态
    bool has_emitted_ = false;
    std::size_t active_count_ = 0;
    std::uint32_t active_sum_bps_ = 0;
};

}  // namespace xrtc

#endif  // XRTC_RTC_CC_SIMULCAST_RATE_ALLOCATOR_H_
