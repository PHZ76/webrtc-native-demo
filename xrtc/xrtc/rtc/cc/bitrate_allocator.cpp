// 轨级带宽分配器实现。算法语义对齐 WebRTC BitrateAllocator：
// 先保各路 min，剩余按 bitrate_priority 比例分配（封顶 max），不足时保底
// 允许超过总量。本文件另含轨内「媒体/重传」拆分（ComputeRecoveryBudget，
// 丢包率/RTT 驱动）、下发滞回（ShouldPushRecoveryUpdate）与丢包滤波器
// （LossRateFilter）——三者为纯计算，由 PeerConnection 在 GCC 与 RR
// 回调链上调用。

#include "rtc/cc/bitrate_allocator.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>
#include <vector>

#include "net/time_utils.h"

namespace xrtc {

namespace {
constexpr std::uint32_t kUnlimited = std::numeric_limits<std::uint32_t>::max();

// 恢复预算常量：突发系数对齐 SCReAM CWND_OVERHEAD(1.5) 的突发容忍；地板/
// 封顶与滞回阈值取生产环境验证值；丢率上限与 RTT 门为设计取值（RTT 超过
// 1000ms 时一次重传往返已超出常规播放缓冲，重传预算才失去意义；门值
// 放宽到 1s 以覆盖大缓冲场景——直播/远程桌面下高 RTT 重传仍有效）。
constexpr double kRecoveryMaxLossRate = 0.5;
constexpr double kRecoveryRtxBurstFactor = 1.5;
constexpr std::uint32_t kRecoveryRtxFloorBps = 100u * 1024u;
constexpr std::uint32_t kRecoveryRtxCeilBps = 20u * 1024u * 1024u;
constexpr std::uint32_t kRecoveryMaxUsefulRttMs = 1000;
constexpr std::uint32_t kRecoveryMinUpdateDeltaBps = 30u * 1000u;
constexpr double kRecoveryMinUpdateDeltaRatio = 0.05;
}  // namespace

RecoveryBudget ComputeRecoveryBudget(std::uint32_t allocated_bps,
                                     std::uint32_t min_bps,
                                     std::uint32_t max_bps,
                                     double loss_rate,
                                     std::uint32_t rtt_ms) {
    RecoveryBudget out;
    if (allocated_bps == 0) return out;
    const std::uint32_t ceiling =
        max_bps != 0 ? std::min(max_bps, allocated_bps) : allocated_bps;
    if (rtt_ms > kRecoveryMaxUsefulRttMs) {
        // 重传赶不上播放期限：媒体吃满，RTX 只留地板（偶发关键帧补包）。
        out.media_bps = ceiling;
        out.rtx_cap_bps = kRecoveryRtxFloorBps;
        return out;
    }
    const double p = std::clamp(loss_rate, 0.0, kRecoveryMaxLossRate);
    std::uint64_t media =
        static_cast<std::uint64_t>(std::llround(allocated_bps * (1.0 - p)));
    media = std::max<std::uint64_t>(media, min_bps / 2);
    out.media_bps = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(media, ceiling));
    const std::uint64_t rtx = static_cast<std::uint64_t>(
        std::llround(allocated_bps * p * kRecoveryRtxBurstFactor));
    out.rtx_cap_bps = static_cast<std::uint32_t>(
        std::clamp<std::uint64_t>(rtx, kRecoveryRtxFloorBps,
                                  kRecoveryRtxCeilBps));
    return out;
}

bool ShouldPushRecoveryUpdate(std::uint32_t applied_bps,
                              std::uint32_t next_bps) {
    if (applied_bps == 0) return next_bps != 0;
    const std::uint64_t delta = applied_bps > next_bps
        ? applied_bps - next_bps : next_bps - applied_bps;
    const std::uint64_t threshold = std::max<std::uint64_t>(
        kRecoveryMinUpdateDeltaBps,
        static_cast<std::uint64_t>(applied_bps *
                                   kRecoveryMinUpdateDeltaRatio));
    return delta >= threshold;
}

double LossRateFilter::Update(double raw_loss, std::uint64_t now_ms) {
    const double sample =
        std::isfinite(raw_loss) ? std::clamp(raw_loss, 0.0, 0.5) : 0.0;
    const auto now = static_cast<std::int64_t>(now_ms);
    if (!initialized_) {
        initialized_ = true;
        short_max_ = sample;
        short_start_ms_ = now;
        return short_max_;
    }
    if (short_start_ms_ < 0 || now - short_start_ms_ >= kShortWindowMs) {
        for (std::size_t i = history_.size() - 1; i > 0; --i) {
            history_[i] = history_[i - 1];
        }
        history_[0] = {short_max_,
                       short_start_ms_ >= 0 ? short_start_ms_ : now};
        short_start_ms_ = now;
        short_max_ = sample;
    } else {
        short_max_ = std::max(short_max_, sample);
    }
    double filtered = short_max_;
    for (const auto& h : history_) {
        if (h.time_ms < 0) continue;
        const std::int64_t age = now - h.time_ms;
        if (age > kHistoryWindowMs) continue;
        const double weight = std::clamp(
            static_cast<double>(kHistoryWindowMs - age) /
                (kHistoryWindowMs - kShortWindowMs),
            0.0, 1.0);
        filtered = std::max(filtered, h.loss * weight);
    }
    return std::clamp(filtered, 0.0, 0.5);
}

void BitrateAllocator::AddObserver(Key key, std::uint32_t min_bps,
                                   std::uint32_t max_bps, double priority,
                                   std::uint32_t ssrc, bool is_audio,
                                   AllocationFn fn) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        Observer obs;
        obs.min_bps = min_bps;
        obs.max_bps = max_bps;
        obs.priority = priority > 0 ? priority : 1.0;
        obs.ssrc = ssrc;
        obs.is_audio = is_audio;
        obs.fn = std::move(fn);
        observers_[key] = std::move(obs);
    }
    Reallocate();
}

void BitrateAllocator::RemoveObserver(Key key) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        observers_.erase(key);
    }
    Reallocate();
}

void BitrateAllocator::SetEffectiveMediaProvider(
    Key key, std::function<std::uint32_t()> fn,
    std::uint32_t configured_target_bps) {
    std::lock_guard<std::mutex> lk(mu_);
    const auto it = observers_.find(key);
    if (it != observers_.end()) {
        it->second.effective_media_fn = std::move(fn);
        it->second.configured_target_bps = configured_target_bps;
    }
}

void BitrateAllocator::UpdateConfig(Key key, std::uint32_t min_bps,
                                    std::uint32_t max_bps, double priority) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = observers_.find(key);
        if (it == observers_.end()) return;
        it->second.min_bps = min_bps;
        it->second.max_bps = max_bps;
        it->second.priority = priority > 0 ? priority : 1.0;
        // 显式配置立即生效：下次重分配跳过变化检测强制重推。
        it->second.force_push = true;
    }
    Reallocate();
}

void BitrateAllocator::OnTargetBitrate(std::uint32_t total_bps) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        last_target_bps_ = total_bps;
    }
    Reallocate();
}

void BitrateAllocator::OnReceiverReport(std::uint32_t ssrc, double raw_loss,
                                        std::uint32_t rtt_ms) {
    AllocationFn fn;
    TrackAllocation applied;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& [key, obs] : observers_) {
            if (obs.ssrc != ssrc) continue;
            obs.rtt_ms = rtt_ms;
            obs.filtered_loss = obs.loss.Update(raw_loss, NowUptimeMs());
            // GCC 估算不变、仅丢包/RTT 变化：用最近分配值重算轨内拆分
            // （滞回挡住丢包测量噪声）。
            if (obs.last_alloc > 0 && ApplyTrackHysteresisLocked(obs)) {
                fn = obs.fn;
                applied = {obs.applied_media_bps, obs.applied_nack_bps};
            }
            break;
        }
    }
    if (fn) fn(applied);
}

std::uint32_t BitrateAllocator::AllocatedSumBps() const {
    std::lock_guard<std::mutex> lk(mu_);
    return allocated_sum_bps_;
}

std::uint32_t BitrateAllocator::DesiredBitrateBps() const {
    std::uint64_t sum = 0;
    std::lock_guard<std::mutex> lk(mu_);
    for (const auto& [key, obs] : observers_) {
        if (obs.effective_media_fn) {
            // 存活层决定当前实际发送；配置 target 保留恢复所需的探测空间。
            sum += std::max(obs.effective_media_fn(), obs.configured_target_bps);
        } else {
            sum += obs.applied_media_bps;
        }
    }
    return static_cast<std::uint32_t>(
        std::min<std::uint64_t>(sum, std::numeric_limits<std::uint32_t>::max()));
}

std::uint32_t BitrateAllocator::LastTargetBps() const {
    std::lock_guard<std::mutex> lk(mu_);
    return last_target_bps_;
}

TrackAllocation BitrateAllocator::ComputeTrackLocked(const Observer& obs) const {
    if (obs.is_audio) {
        // 音频不拆分：媒体即分配值，NACK 桶固定 = 码率（覆盖 50% 丢包的
        // 稳态重传需求 rate×p/(1−p)，音质优先且线上流量 ≤ 2×码率）。
        return {obs.last_alloc, obs.last_alloc};
    }
    const RecoveryBudget b = ComputeRecoveryBudget(
        obs.last_alloc, obs.min_bps, obs.max_bps, obs.filtered_loss,
        obs.rtt_ms);
    return {b.media_bps, b.rtx_cap_bps};
}

bool BitrateAllocator::ApplyTrackHysteresisLocked(Observer& obs) {
    const TrackAllocation target = ComputeTrackLocked(obs);
    bool changed = false;
    if (ShouldPushRecoveryUpdate(obs.applied_media_bps, target.media_bps)) {
        obs.applied_media_bps = target.media_bps;
        changed = true;
    }
    if (ShouldPushRecoveryUpdate(obs.applied_nack_bps, target.nack_bps)) {
        obs.applied_nack_bps = target.nack_bps;
        changed = true;
    }
    return changed;
}

void BitrateAllocator::Reallocate() {
    struct PendingCb {
        AllocationFn fn;
        TrackAllocation ta;
    };
    std::vector<PendingCb> pending;
    {
        std::lock_guard<std::mutex> lk(mu_);
        // 尚无 GCC 估计值（未连通/已断开）时不分配：避免把 min 值当作真实
        // 码率先行推给编码器。
        if (last_target_bps_ == 0) return;
        const auto result = ComputeLocked();
        std::uint64_t sum = 0;
        for (const auto& [key, bps] : result) {
            sum += bps;
            Observer& obs = observers_[key];
            // 分配值变化（或 UpdateConfig 强制）才回调，直接生效不走滞回：
            // 保证小步调整也能收敛到精确值。
            const bool changed =
                !obs.has_alloc || obs.last_alloc != bps || obs.force_push;
            obs.last_alloc = bps;
            obs.has_alloc = true;
            obs.force_push = false;
            // simulcast 的砍层/恢复还依赖时间窗口：即使预算没变，也要在 GCC
            // 周期通知时继续喂给层分配器，否则稳定低预算会永远停在首次回调。
            // effective_media_fn 是 simulcast 观察者的标识；普通轨仍只在变化时回调。
            if (obs.fn && (changed || obs.effective_media_fn)) {
                const TrackAllocation ta = ComputeTrackLocked(obs);
                obs.applied_media_bps = ta.media_bps;
                obs.applied_nack_bps = ta.nack_bps;
                pending.push_back({obs.fn, ta});
            }
        }
        allocated_sum_bps_ = static_cast<std::uint32_t>(sum);
    }
    for (auto& p : pending) {
        p.fn(p.ta);
    }
}

std::map<BitrateAllocator::Key, std::uint32_t>
BitrateAllocator::ComputeLocked() const {
    std::map<Key, std::uint32_t> alloc;
    if (observers_.empty()) return alloc;

    std::uint64_t sum_min = 0;
    for (const auto& [key, obs] : observers_) {
        alloc[key] = obs.min_bps;
        sum_min += obs.min_bps;
    }
    // WebRTC 语义：total 低于 sum(min) 时仍保 min，允许超过总量。
    if (last_target_bps_ <= sum_min) return alloc;

    std::uint64_t remaining = last_target_bps_ - sum_min;
    auto cap_of = [this](Key key) -> std::uint64_t {
        const Observer& obs = observers_.at(key);
        return obs.max_bps == 0 ? kUnlimited : obs.max_bps;
    };

    // 剩余量按 priority 比例在「尚未封顶」的路之间分配；因封顶留下的余额
    // 继续迭代分配，直到分完或全部封顶。
    while (remaining > 0) {
        std::vector<Key> active;
        double weight_sum = 0;
        for (const auto& [key, obs] : observers_) {
            if (alloc[key] < cap_of(key)) {
                active.push_back(key);
                weight_sum += obs.priority;
            }
        }
        if (active.empty() || weight_sum <= 0) break;

        std::uint64_t distributed = 0;
        for (Key key : active) {
            const Observer& obs = observers_.at(key);
            const std::uint64_t share = static_cast<std::uint64_t>(
                static_cast<long double>(remaining) * obs.priority / weight_sum);
            const std::uint64_t headroom = cap_of(key) - alloc[key];
            const std::uint64_t give = std::min<std::uint64_t>(share, headroom);
            alloc[key] += static_cast<std::uint32_t>(give);
            distributed += give;
        }
        if (distributed == 0) {
            // 比例取整后全为 0：按序逐路补 1bps 直到分完（保持确定性）。
            for (Key key : active) {
                if (remaining == 0) break;
                const std::uint64_t headroom = cap_of(key) - alloc[key];
                const std::uint64_t give = std::min<std::uint64_t>(1, headroom);
                alloc[key] += static_cast<std::uint32_t>(give);
                remaining -= give;
            }
            break;
        }
        remaining -= distributed;
    }
    return alloc;
}

}  // namespace xrtc
