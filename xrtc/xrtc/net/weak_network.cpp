// 进程级弱网模拟实现。
//
// 每个方向独立串联随机丢包、延迟抖动、复制、令牌预算和有界队列。模拟工作在
// UDP 数据报层，不识别上层协议，因此可同时覆盖 ICE、DTLS、媒体和 DataChannel。

#include "net/weak_network.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <mutex>
#include <random>
#include <vector>

#include "net/event_loop.h"

namespace xrtc {
namespace {

using Clock = std::chrono::steady_clock;
using TimePoint = Clock::time_point;

double ClampRate(double rate) { return std::clamp(rate, 0.0, 1.0); }

// —— 网损效果组件：每个组件只负责一种效果的判定 ——

// 独立随机丢包（i.i.d.），rate ∈ [0, 1]。
class LossModel {
 public:
    static bool ShouldDrop(double rate, std::mt19937_64& rng) {
        if (rate <= 0.0) return false;
        return std::uniform_real_distribution<double>(0.0, 1.0)(rng) < rate;
    }
};

// 报文复制：以 rate 概率额外复制一份（最多两份）。
class DuplicateModel {
 public:
    static std::uint32_t Copies(double rate, std::mt19937_64& rng) {
        if (rate <= 0.0) return 1;
        return std::uniform_real_distribution<double>(0.0, 1.0)(rng) < rate ? 2 : 1;
    }
};

// 基础延迟 + 均匀抖动 [-jitter_ms, +jitter_ms]，结果不早于 now。
class DelayModel {
 public:
    static TimePoint ComputeDue(const WeakNetworkLinkConfig& config,
                                TimePoint now, std::mt19937_64& rng) {
        auto due = now + std::chrono::milliseconds(config.base_delay_ms);
        if (config.jitter_ms == 0) return due;
        std::uniform_int_distribution<int> dist(
            -static_cast<int>(config.jitter_ms), static_cast<int>(config.jitter_ms));
        due += std::chrono::milliseconds(dist(rng));
        return std::max(due, now);
    }
};

// 限速整形器：按串行化时间排队，同方向的报文共享一个"发牌时刻"。
class RateShaper {
 public:
    void Reset(TimePoint now) { next_send_ = now; }

    TimePoint Schedule(TimePoint due, std::uint32_t bytes, std::uint64_t bandwidth_bps) {
        if (bandwidth_bps == 0) return due;
        due = std::max(due, next_send_);
        const auto serialization_us =
            (static_cast<std::uint64_t>(bytes) * 8'000'000ULL + bandwidth_bps - 1) /
            bandwidth_bps;
        next_send_ = due + std::chrono::microseconds(serialization_us);
        return due;
    }

 private:
    TimePoint next_send_{};
};

// 有界延迟队列配额。
//
// 正常路径：TryReserve 预留额度并发放逐笔 id，timer 触发时按 id 精确核销
// （抖动使到期顺序不同于入队顺序，不能按 FIFO 弹队头）。异常路径：
// EventLoop 在 timer 到期前被销毁时回调永不执行，预留会变成"孤儿"。每笔
// 预留记录到期时刻，超过 kOrphanGrace 仍未释放的预留按孤儿回收，避免
// EventLoop 销毁后队列被永久占满、后续报文被静默全部丢弃。
class PacketQueue {
 public:
    // 预留 copies 份、每份 bytes_per_copy 字节的额度，预留 id 追加到 out_ids；
    // due 用于孤儿判定。满员返回 false。
    bool TryReserve(std::uint32_t copies, std::uint64_t bytes_per_copy, TimePoint due,
                    std::uint32_t max_packets, std::uint64_t max_bytes,
                    std::vector<std::uint64_t>* out_ids) {
        PurgeOrphans(Clock::now());
        if (queued_packets_ + copies > max_packets ||
            queued_bytes_ + bytes_per_copy * copies > max_bytes) {
            return false;
        }
        queued_packets_ += copies;
        queued_bytes_ += bytes_per_copy * copies;
        for (std::uint32_t i = 0; i < copies; ++i) {
            const std::uint64_t id = ++next_id_;
            pending_.push_back(Entry{id, due + kOrphanGrace, bytes_per_copy});
            out_ids->push_back(id);
        }
        return true;
    }

    // 按 id 核销一份预留（timer 触发或投递失败回滚时调用）。id 可能已被孤儿
    // 回收，此时计数早已调整，直接忽略。
    void Release(std::uint64_t reservation_id) {
        for (auto it = pending_.begin(); it != pending_.end(); ++it) {
            if (it->id != reservation_id) continue;
            queued_packets_ = queued_packets_ > 0 ? queued_packets_ - 1 : 0;
            queued_bytes_ = queued_bytes_ > it->bytes ? queued_bytes_ - it->bytes : 0;
            pending_.erase(it);
            return;
        }
    }

    std::uint64_t queued_packets() const { return queued_packets_; }
    std::uint64_t queued_bytes() const { return queued_bytes_; }

 private:
    // timer 到期后回调通常在毫秒内执行；30s 的宽限足以区分"EventLoop 已销毁"
    // 与"IO 线程短暂繁忙"。
    static constexpr auto kOrphanGrace = std::chrono::seconds(30);

    struct Entry {
        std::uint64_t id;
        TimePoint expires;
        std::uint64_t bytes;
    };

    void PurgeOrphans(TimePoint now) {
        for (auto it = pending_.begin(); it != pending_.end();) {
            if (it->expires > now) {
                ++it;
                continue;
            }
            queued_packets_ = queued_packets_ > 0 ? queued_packets_ - 1 : 0;
            queued_bytes_ = queued_bytes_ > it->bytes ? queued_bytes_ - it->bytes : 0;
            it = pending_.erase(it);
        }
    }

    std::deque<Entry> pending_;
    std::uint64_t next_id_ = 0;
    std::uint64_t queued_packets_ = 0;
    std::uint64_t queued_bytes_ = 0;
};

// 单方向链路调节器：把上面的组件串成一条处理流水线。
// 上行 / 下行各持有一个实例，状态完全独立。
class LinkConditioner {
 public:
    struct Decision {
        bool bypass = false;           // 未启用：立即投递，不占用队列
        bool dropped = false;          // 被丢弃（随机丢包或队列溢出）
        std::uint32_t delay_ms = 0;
        // 每个 id 对应一份待投递额度（复制时为 2 份）。
        std::vector<std::uint64_t> reservation_ids;
    };

    void Configure(const WeakNetworkLinkConfig& config, std::uint64_t seed) {
        std::lock_guard<std::mutex> lock(mu_);
        config_ = config;
        config_.loss_rate = ClampRate(config_.loss_rate);
        config_.duplicate_rate = ClampRate(config_.duplicate_rate);
        if (seed != 0) rng_.seed(seed);
        shaper_.Reset(Clock::now());
    }

    // 判定一个报文的命运并更新统计；返回非 bypass 且非 dropped 的 Decision 时
    // 已完成逐 id 的队列预留，调用方必须保证最终逐 id ReleaseReservation。
    Decision Evaluate(std::uint32_t bytes) {
        std::lock_guard<std::mutex> lock(mu_);
        ++stats_.packets;
        stats_.bytes += bytes;

        Decision d;
        if (!config_.enabled) {
            d.bypass = true;
            return d;
        }
        if (LossModel::ShouldDrop(config_.loss_rate, rng_)) {
            ++stats_.dropped;
            d.dropped = true;
            return d;
        }
        const std::uint32_t copies = DuplicateModel::Copies(config_.duplicate_rate, rng_);
        const auto now = Clock::now();
        auto due = DelayModel::ComputeDue(config_, now, rng_);
        due = shaper_.Schedule(due, bytes, config_.bandwidth_bps);
        if (!queue_.TryReserve(copies, bytes, due,
                               config_.max_queue_packets, config_.max_queue_bytes,
                               &d.reservation_ids)) {
            ++stats_.queue_overflow_dropped;
            d.dropped = true;
            return d;
        }
        // 向上取整，避免亚毫秒的整形延迟被截成 0 而突破限速。
        d.delay_ms = static_cast<std::uint32_t>(
            std::chrono::ceil<std::chrono::milliseconds>(due - now).count());
        if (d.delay_ms != 0) ++stats_.delayed;
        if (d.reservation_ids.size() > 1) ++stats_.duplicated;
        return d;
    }

    // timer 触发或 AddTimer 失败回滚：按 id 核销一份额度。
    void ReleaseReservation(std::uint64_t reservation_id) {
        std::lock_guard<std::mutex> lock(mu_);
        queue_.Release(reservation_id);
    }

    WeakNetworkLinkStats Stats() const {
        std::lock_guard<std::mutex> lock(mu_);
        auto out = stats_;
        out.queued_packets = queue_.queued_packets();
        out.queued_bytes = queue_.queued_bytes();
        return out;
    }

    void ResetStats() {
        std::lock_guard<std::mutex> lock(mu_);
        stats_ = {};
    }

 private:
    mutable std::mutex mu_;
    WeakNetworkLinkConfig config_;
    WeakNetworkLinkStats stats_;
    std::mt19937_64 rng_{std::random_device{}()};
    RateShaper shaper_;
    PacketQueue queue_;
};

LinkConditioner& Link(WeakNetworkDirection direction) {
    static LinkConditioner downlink;
    static LinkConditioner uplink;
    return direction == WeakNetworkDirection::kUplink ? uplink : downlink;
}

}  // namespace

WeakNetwork& WeakNetwork::Instance() { static WeakNetwork instance; return instance; }

void WeakNetwork::Configure(const WeakNetworkConfig& config) {
    // 两个方向使用不同的派生种子，避免上下行的丢包 / 抖动序列完全同步。
    Link(WeakNetworkDirection::kUplink).Configure(config.uplink, config.random_seed);
    Link(WeakNetworkDirection::kDownlink)
        .Configure(config.downlink,
                   config.random_seed == 0 ? 0
                                           : config.random_seed ^ 0x9e3779b97f4a7c15ULL);
}

WeakNetworkStats WeakNetwork::Stats() const {
    WeakNetworkStats out;
    out.uplink = Link(WeakNetworkDirection::kUplink).Stats();
    out.downlink = Link(WeakNetworkDirection::kDownlink).Stats();
    return out;
}

void WeakNetwork::ResetStats() {
    Link(WeakNetworkDirection::kUplink).ResetStats();
    Link(WeakNetworkDirection::kDownlink).ResetStats();
}

bool WeakNetwork::Process(EventLoop* loop, WeakNetworkDirection direction,
                          std::uint32_t bytes, DeliverFn deliver) {
    if (!deliver) return false;
    auto& link = Link(direction);
    const auto decision = link.Evaluate(bytes);
    if (decision.dropped) return true;
    if (decision.bypass) {
        // 不能在持锁状态回调到协议栈，Evaluate 已在返回前释放锁。
        deliver();
        return true;
    }

    // 每一份预留对应一个延迟投递任务；timer 触发时先按 id 核销额度再回调。
    auto schedule = [&link, loop](std::uint32_t delay_ms,
                                  std::uint64_t reservation_id,
                                  DeliverFn callback) {
        return loop != nullptr &&
               loop->AddTimer(std::chrono::milliseconds(delay_ms),
                              std::chrono::milliseconds(0),
                              [&link, reservation_id, callback = std::move(callback)]() mutable {
                                  link.ReleaseReservation(reservation_id);
                                  callback();
                              }) != 0;
    };

    if (!schedule(decision.delay_ms, decision.reservation_ids[0], deliver)) {
        for (const std::uint64_t id : decision.reservation_ids) {
            link.ReleaseReservation(id);
        }
        return false;
    }
    if (decision.reservation_ids.size() > 1 &&
        !schedule(decision.delay_ms + 1, decision.reservation_ids[1],
                  std::move(deliver))) {
        // 第一份已成功入队，第二份不再重复；只回滚第二份的队列额度。
        link.ReleaseReservation(decision.reservation_ids[1]);
    }
    return true;
}

}  // namespace xrtc
