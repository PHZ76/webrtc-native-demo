#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <queue>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "rtc/xrtc_api.h"

namespace demo {
class MediaGrid;
}  // namespace demo

namespace ms {

class SignalingClient;
class SubscribeSession;
struct Notification;

// 订阅管理器：全部 producer 共用一个接收 PC，按 mid 维护逻辑媒体流。
//
// 「看谁」：默认（Options::subscribe_all=true）watch 集为空=订阅全部远端
// producer，非空=只订命中成员名的 producer；subscribe_all=false（UI 按需
// 订阅）时默认谁都不订，只对 watch 集命中的成员发起订阅。目标未进房则挂
// 在已知 producer 目录里等 newProducer 命中再发起；永远跳过自己（按
// peerId，辅以名字）。
//
// 线程模型：
//   - 信令通知（newProducer/producerClosed）在信令读线程触发，只做入队/erase；
//   - subscribe/subscribeAnswer 在内部 worker 线程串行执行（Request 阻塞等
//     响应，直接在读线程调用会自死锁）；
//   - Watch/Unwatch/Snapshot 可在任意线程调用（如 stdin 线程）。
class SubscriberManager {
public:
    struct Options {
        std::string self_peer_id;  // join 响应的本端 peerId
        std::string self_name;
        // true（默认，CLI 语义）：watch 集为空=订阅全部，非空=只订命中成员；
        // false（UI 按需订阅）：默认谁都不订，只有 watch 集命中的成员才订阅。
        bool subscribe_all = true;
    };

    // 一路已知远端 producer 的只读快照（供 UI 成员/流列表渲染，加锁拷贝 POD/string）。
    struct ProducerInfo {
        std::string producer_id;
        std::string peer_id;
        std::string name;
        std::string kind;   // "video" | "audio"
        // 发布方的空间层数（服务端按 producer RTP 参数统计：simulcast=
        // encodings 数，svc=scalabilityMode 的 L 值，单流=1）。选档 UI
        // 据此只提供实际存在的档位。
        int spatial_layers = 1;
        bool active = false;  // 是否已建立订阅会话
        int conn_state = 0;   // xrtc::PeerConnectionState（active 时有效）
        std::uint64_t frames = 0;
        std::uint64_t bytes = 0;
    };

    struct Snapshot {
        std::vector<ProducerInfo> producers;  // 目录内全部已知 producer
        std::vector<std::string> watch;       // 当前 watch 名单（空=订阅全部）
        std::string stream_type = "auto";     // 全局默认下行选档
        // 每成员选档覆盖（成员名→auto|0|1|2）；不在表中的成员用 stream_type。
        std::map<std::string, std::string> member_stream_types;
        std::size_t active_sessions = 0;
        std::size_t receive_peer_connections = 0;
        std::size_t receive_transceivers = 0;
        std::uint64_t total_frames = 0;
    };

    // grid 可空（--headless）。非空时按 peer 建渲染源：视频进格子，
    // 音频只进混音（方案 §7/§8：音频 producer 不占视频格子）。
    SubscriberManager(SignalingClient& sig, Options options, demo::MediaGrid* grid);
    ~SubscriberManager();

    SubscriberManager(const SubscriberManager&) = delete;
    SubscriberManager& operator=(const SubscriberManager&) = delete;

    // 拉取房间现有 producer、注册通知回调、启动订阅 worker 线程。
    bool Start(std::string* error);
    // 停 worker、销毁逻辑会话并关闭共享接收 PC。幂等。
    void Stop();

    // watch 过滤（线程安全）。Watch 命中但未订阅的已知 producer 会立即补订；
    // Unwatch 同时回收该名字的活跃会话。
    void Watch(const std::string& name);
    void Unwatch(const std::string& name);
    std::vector<std::string> WatchList() const;

    // simulcast 下行选档（auto/0/1/2，simulcast-design.md §4.2）：保存为后续
    // 订阅的默认档，并对全部活跃视频订阅立即发 setStreamType 改档（preferred
    // 上限语义，带宽不足仍会被自动压低）。
    void SetStreamType(const std::string& type);
    std::string StreamType() const;
    // 按成员指定选档（auto|0|1|2）：覆盖全局默认值，对该成员已有及将来
    // 订阅的视频立即/届时生效。
    void SetMemberStreamType(const std::string& name, const std::string& type);

    // 收帧总数（含已销毁会话的持久计数），--duration 退出断言用。
    std::uint64_t TotalFramesReceived() const;
    std::size_t ActiveSessionCount() const;
    // DataChannel 收到消息总数（含已销毁会话的持久计数），--duration 退出断言用。
    std::uint64_t TotalDataMessagesReceived() const;
    std::size_t ActiveDataSessionCount() const;
    // 周期统计打印（主线程调用）。
    void PrintStats() const;
    // 只读快照（UI 线程调用，内部加锁，不触碰信令/网络）。
    Snapshot GetSnapshot() const;

    // 订阅端 DataChannel 收到消息时的可选回调（仅读，不提供发送入口）。
    using OnDataMessageCallback = std::function<void(
        const std::string& peer_name,
        const std::string& label,
        const std::string& payload,
        bool binary)>;
    void SetOnDataMessageCallback(OnDataMessageCallback cb);

private:
    struct RemoteProducer {
        std::string peer_id;
        std::string producer_id;
        std::string kind;  // "video" | "audio"
        std::string name;
        int spatial_layers = 1;  // 发布方空间层数（服务端 layers 字段）
    };

    struct RemoteDataProducer {
        std::string peer_id;
        std::string data_producer_id;
        std::string label;
        std::string protocol;
        std::string name;
    };

    struct ReceiveTask {
        enum class Type {
            kSubscribe,
            kSubscribeData,
            kRenegotiate,
            kResetReceive,
            kRecoverReceive,
        };
        Type type = Type::kSubscribe;
        std::uint64_t epoch = 0;
        RemoteProducer producer;
        RemoteDataProducer data_producer;
        std::string session_id;
        std::string sdp_offer;
    };

    struct ProducerSession {
        std::string producer_id;
        std::string peer_id;
        std::string kind;
        std::string mid;
        std::string consumer_id;
        std::atomic<std::uint64_t> frames{0};
        std::atomic<std::uint64_t> bytes{0};
    };

    struct DataSession {
        std::string data_producer_id;
        std::string data_consumer_id;
        std::string peer_id;
        std::string name;
        std::string label;
        std::string protocol;
        std::uint16_t stream_id = 0;
        std::shared_ptr<xrtc::DataChannel> channel;
        std::atomic<std::uint64_t> messages{0};
        std::atomic<std::uint64_t> bytes{0};
    };

    void OnNotification(const Notification& n);
    void OnRemoteTrack(const std::string& mid,
                       std::shared_ptr<xrtc::RtpTransceiver> transceiver);
    void Enqueue(RemoteProducer rp);
    void EnqueueData(RemoteDataProducer rdp);
    void EnqueueRenegotiation(const std::string& json);
    void EnqueueResetReceive();
    void EnqueueRecovery();
    bool RecoverReceive();
    void WorkerLoop();
    bool CompleteRenegotiation(const ReceiveTask& task);
    bool StartSession(const RemoteProducer& rp);  // worker 线程
    bool StartDataSession(const RemoteDataProducer& rdp);  // worker 线程
    void EnsureReceiveSessionLocked();
    void DropSession(const std::string& producer_id, bool notify_server = false);
    void DropDataSession(const std::string& data_producer_id, bool notify_server = false);
    bool WatchedLocked(const std::string& name) const;
    bool PeerHasVideoLocked(const std::string& peer_id) const;
    void EraseDirectoryEntry(const std::string& producer_id);  // 清理 directory_ 残留 + 回收 UI 源
    void MaybeAddGridSource(const RemoteProducer& rp);

    SignalingClient& sig_;
    Options options_;
    demo::MediaGrid* grid_;  // 不拥有；可空

    mutable std::mutex mu_;
    // 已知远端 producer 目录（含未订阅的），供 watch 命中补订与名字匹配。
    std::map<std::string, RemoteProducer> directory_;  // producer_id -> info
    std::map<std::string, std::shared_ptr<ProducerSession>> sessions_;
    std::map<std::string, std::shared_ptr<ProducerSession>> sessions_by_mid_;
    std::unique_ptr<SubscribeSession> receive_session_;
    std::set<std::string> watch_;                 // 空 = 订阅全部
    std::string stream_type_ = "auto";            // simulcast 下行选档（mu_ 保护）
    // 每成员选档覆盖（成员名→auto|0|1|2），mu_ 保护；空=跟随 stream_type_。
    std::map<std::string, std::string> member_stream_type_;
    std::set<std::string> inflight_;              // 已入队/活跃的 producer_id
    std::map<std::string, int> grid_refcount_;    // peer_id -> 使用该渲染源的会话数
    std::uint64_t closed_sessions_frames_ = 0;    // 已销毁会话的持久收帧计数

    // 订阅侧 DataChannel 目录与活跃会话（与 AV 共享同一 receive_session_ PC）。
    std::map<std::string, RemoteDataProducer> data_directory_;
    std::map<std::string, std::shared_ptr<DataSession>> data_sessions_;
    std::set<std::string> data_inflight_;
    std::uint64_t closed_data_messages_ = 0;
    OnDataMessageCallback on_data_message_;

    std::queue<ReceiveTask> pending_;
    std::mutex pending_mu_;
    std::mutex receive_op_mu_;
    std::uint64_t receive_epoch_ = 0;
    std::condition_variable pending_cv_;
    std::atomic<bool> worker_stop_{false};
    std::thread worker_;
};

}  // namespace ms
