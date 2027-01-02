// simulcast 视频轨层间码率分配器实现。算法见 simulcast_rate_allocator.h
// 与 simulcast-design.md §3.3：低层优先分配、min 砍层线（持续 2s）、
// target×1.2 持续 3s + 5s 冷却恢复、冷却期只许降、NACK 按层码率比例拆分。

#include "rtc/cc/simulcast_rate_allocator.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace xrtc {

SimulcastRateAllocator::SimulcastRateAllocator(
    std::vector<SimulcastLayerConfig> layers, UpdateCallback cb)
    : cb_(std::move(cb)) {
    for (SimulcastLayerConfig& cfg : layers) {
        // 配置消毒：target 夹在 [min, max]（max=0 表示不限，只夹下界）。
        if (cfg.target_bps < cfg.min_bps) cfg.target_bps = cfg.min_bps;
        if (cfg.max_bps != 0) {
            if (cfg.target_bps > cfg.max_bps) cfg.target_bps = cfg.max_bps;
            if (cfg.min_bps > cfg.max_bps) cfg.min_bps = cfg.max_bps;
        }
        LayerState st;
        st.cfg = cfg;
        layers_.push_back(st);
        applied_.push_back(SimulcastLayerInternal{true, 0, 0});
    }
    active_count_ = layers_.size();
}

std::uint32_t SimulcastRateAllocator::ActiveBitrateSumBps() const {
    return active_sum_bps_;
}

bool SimulcastRateAllocator::ShouldPushBitrate(std::uint32_t applied,
                                               std::uint32_t next) const {
    if (applied == 0) return next != 0;
    const std::uint64_t delta = applied > next ? applied - next
                                               : next - applied;
    const std::uint64_t threshold = std::max<std::uint64_t>(
        kBitratePushFloorBps,
        static_cast<std::uint64_t>(applied * kBitratePushRatio));
    return delta >= threshold;
}

std::vector<std::uint32_t> SimulcastRateAllocator::AllocateTargets(
    std::uint32_t media_bps) const {
    std::vector<std::uint32_t> shares(layers_.size(), 0);
    std::uint64_t remaining = media_bps;
    // pass 1：低层优先喂到 target。
    for (std::size_t i = 0; i < layers_.size(); ++i) {
        if (!layers_[i].active) continue;
        const std::uint64_t give =
            std::min<std::uint64_t>(remaining, layers_[i].cfg.target_bps);
        shares[i] = static_cast<std::uint32_t>(give);
        remaining -= give;
    }
    return shares;
}

std::vector<std::uint32_t> SimulcastRateAllocator::Allocate(
    std::uint32_t media_bps) const {
    std::vector<std::uint32_t> shares = AllocateTargets(media_bps);
    std::uint64_t remaining = media_bps;
    for (std::uint32_t s : shares) remaining -= s;
    // pass 2：余量低层优先喂到 max（max=0 表示不限）。
    for (std::size_t i = 0; i < layers_.size(); ++i) {
        if (!layers_[i].active) continue;
        const std::uint64_t cap = layers_[i].cfg.max_bps != 0
            ? layers_[i].cfg.max_bps
            : std::numeric_limits<std::uint32_t>::max();
        const std::uint64_t headroom =
            cap > shares[i] ? cap - shares[i] : 0;
        const std::uint64_t give = std::min<std::uint64_t>(remaining, headroom);
        shares[i] += static_cast<std::uint32_t>(give);
        remaining -= give;
    }
    return shares;
}

std::vector<std::uint32_t> SimulcastRateAllocator::SplitNack(
    std::uint32_t nack_bps,
    const std::vector<std::uint32_t>& shares) const {
    std::vector<std::uint32_t> out(layers_.size(), 0);
    std::uint64_t sum = 0;
    for (std::uint32_t s : shares) sum += s;
    if (nack_bps == 0 || sum == 0) return out;
    std::uint64_t assigned = 0;
    std::size_t first_active = layers_.size();
    for (std::size_t i = 0; i < layers_.size(); ++i) {
        if (!layers_[i].active || shares[i] == 0) continue;
        if (first_active == layers_.size()) first_active = i;
        const std::uint64_t part = static_cast<std::uint64_t>(nack_bps) *
            shares[i] / sum;
        out[i] = static_cast<std::uint32_t>(part);
        assigned += part;
    }
    // 取整余数给最低存活层，保证各层之和精确等于总预算。
    if (first_active != layers_.size() && assigned < nack_bps) {
        out[first_active] +=
            static_cast<std::uint32_t>(nack_bps - assigned);
    }
    return out;
}

void SimulcastRateAllocator::OnTrackBudget(std::uint64_t now_ms,
                                           std::uint32_t media_bps,
                                           std::uint32_t nack_bps) {
    const auto now = static_cast<std::int64_t>(now_ms);

    // 清理到期的冷却计时，得到本拍冷却状态（冷却期内整轨只许降）。
    bool cooldown_active = false;
    for (auto& l : layers_) {
        if (l.cooldown_until_ms >= 0) {
            if (now >= l.cooldown_until_ms) {
                l.cooldown_until_ms = -1;
            } else {
                cooldown_active = true;
            }
        }
    }

    // 1. 低层优先分配（仅存活层参与）。
    std::vector<std::uint32_t> shares = Allocate(media_bps);

    // 2. 砍层判定：分不到 min 持续 2s（min=0 的层永不砍）。
    for (std::size_t i = 0; i < layers_.size(); ++i) {
        auto& l = layers_[i];
        if (!l.active || l.cfg.min_bps == 0) continue;
        if (shares[i] < l.cfg.min_bps) {
            if (l.below_since_ms < 0) l.below_since_ms = now;
            if (now - l.below_since_ms >= kDropWindowMs) {
                l.active = false;
                l.cooldown_until_ms = now + kCooldownMs;
                l.below_since_ms = -1;
                l.above_since_ms = -1;
                shares[i] = 0;
                --active_count_;
            }
        } else {
            l.below_since_ms = -1;
        }
    }

    // 3. 恢复判定：低层优先检查各停用层——存活层喂到 target 后的余量
    //    ≥ 该层 target×1.2 持续 3s，且已过该层冷却期，才重开（重开后喂
    //    target）。
    std::int64_t leftover = static_cast<std::int64_t>(media_bps);
    for (std::uint32_t s : AllocateTargets(media_bps)) leftover -= s;
    for (std::size_t i = 0; i < layers_.size(); ++i) {
        auto& l = layers_[i];
        if (l.active) continue;
        const std::int64_t need = static_cast<std::int64_t>(std::llround(
            l.cfg.target_bps * kRecoverHeadroomRatio));
        const bool enough = leftover >= need;
        if (enough && l.cfg.target_bps > 0) {
            if (l.above_since_ms < 0) l.above_since_ms = now;
            const bool past_cooldown =
                l.cooldown_until_ms < 0 || now >= l.cooldown_until_ms;
            if (past_cooldown && now - l.above_since_ms >= kRecoverWindowMs) {
                l.active = true;
                const std::uint32_t give =
                    leftover >= static_cast<std::int64_t>(l.cfg.target_bps)
                        ? l.cfg.target_bps
                        : static_cast<std::uint32_t>(std::max<std::int64_t>(leftover, 0));
                shares[i] = give;
                leftover -= give;
                l.above_since_ms = -1;
                ++active_count_;
            }
        } else {
            l.above_since_ms = -1;
        }
    }

    // 4. 生成目标层状态：挨饿未砍的层保持原码率（质量悬崖缓冲）；
    //    冷却期内只许降。
    std::vector<SimulcastLayerInternal> next(layers_.size());
    bool set_changed = !has_emitted_;
    for (std::size_t i = 0; i < layers_.size(); ++i) {
        auto& l = layers_[i];
        if (!l.active) {
            next[i] = SimulcastLayerInternal{false, 0, 0};
            set_changed = set_changed || applied_[i].active;
            continue;
        }
        std::uint32_t br = shares[i];
        if (br < l.cfg.min_bps && applied_[i].bitrate_bps != 0) {
            br = applied_[i].bitrate_bps;  // 挨饿保持
        }
        if (cooldown_active && applied_[i].bitrate_bps != 0 &&
            br > applied_[i].bitrate_bps) {
            br = applied_[i].bitrate_bps;  // 冷却期只许降
        }
        next[i] = SimulcastLayerInternal{true, br, 0};
        set_changed = set_changed || !applied_[i].active;
    }

    // 5. 层集合不变时按滞回过滤纯码率变化；NACK 按层码率比例拆分。
    if (!set_changed) {
        for (std::size_t i = 0; i < layers_.size(); ++i) {
            if (!layers_[i].active) continue;
            if (!ShouldPushBitrate(applied_[i].bitrate_bps, next[i].bitrate_bps)) {
                next[i].bitrate_bps = applied_[i].bitrate_bps;
            }
        }
    }
    std::vector<std::uint32_t> nacks = SplitNack(nack_bps, [&] {
        std::vector<std::uint32_t> eff(layers_.size(), 0);
        for (std::size_t i = 0; i < layers_.size(); ++i) {
            eff[i] = layers_[i].active ? next[i].bitrate_bps : 0;
        }
        return eff;
    }());

    bool changed = false;
    std::uint32_t next_sum = 0;
    for (std::size_t i = 0; i < layers_.size(); ++i) {
        next[i].nack_bps = nacks[i];
        if (layers_[i].active) next_sum += next[i].bitrate_bps;
        if (next[i].active != applied_[i].active ||
            next[i].bitrate_bps != applied_[i].bitrate_bps ||
            next[i].nack_bps != applied_[i].nack_bps) {
            changed = true;
        }
    }
    if (!changed) return;

    applied_ = next;
    has_emitted_ = true;
    active_sum_bps_ = next_sum;
    if (cb_) cb_(applied_);
}

}  // namespace xrtc
