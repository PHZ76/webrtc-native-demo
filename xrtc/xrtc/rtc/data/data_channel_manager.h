#ifndef XRTC_RTC_DATA_DATA_CHANNEL_MANAGER_H_
#define XRTC_RTC_DATA_DATA_CHANNEL_MANAGER_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "rtc/data/data_channel.h"
#include "rtc/data/data_channel_registry.h"
#include "rtc/data/sctp_session.h"
#include "rtc/xrtc_api.h"

namespace xrtc {

class TaskQueue;
class TimerQueue;

/// @brief DataChannel、DCEP 与 SctpSession 的编排器。
/// @details 所有 usrsctp 操作投递到外部 rtc_queue，避免阻塞 ICE I/O 线程；
/// 用户回调经外部 user_queue 串行交付（PostToUserQueue）。两个队列均非本对象
/// 拥有，由 PeerConnection 注入（external_ 前缀表达借用语义）。内部锁同时
/// 保护无锁的 DataChannelRegistry。
class DataChannelManager {
 public:
    /// @brief 构造时注入两个外部队列（均非拥有）。
    /// @param rtc_queue RTC 内部事件队列，usrsctp 操作在此线程执行。
    /// @param user_queue 用户回调串行队列，用户事件经此投递；为空时同步降级执行。
    DataChannelManager(TimerQueue* rtc_queue, TaskQueue* user_queue);
    ~DataChannelManager();

    DataChannelManager(const DataChannelManager&) = delete;
    DataChannelManager& operator=(const DataChannelManager&) = delete;

    /// @brief 设置远端 DCEP 开通道回调（WebRTC ondatachannel）。
    void SetOnDataChannel(std::function<void(std::shared_ptr<DataChannel>)> cb);

    /// @brief 创建本地通道；SCTP 未启动时会先注册、待关联建立后再 DCEP 开通。
    std::shared_ptr<DataChannel> CreateChannel(const std::string& label,
                                               const DataChannelInit& init);

    // 远端 SDP 含 m=application 时调用（与本地创建通道一样会触发 SCTP 启动）。
    void SetWantDataChannel();
    bool WantDataChannel() const;

    // SDP answer 确定本端 DTLS 角色后调用：SCTP 未启动时按 RFC 8832
    // 重排自动分配的 stream id 奇偶。
    void SetLocalIsDtlsClient(bool is_client);

    /// @brief 在 DTLS 连通后异步启动 SCTP；可重复调用。
    void StartAsync(SctpSession::OutboundFn outbound);

    /// @brief 输入 DTLS 解出的 SCTP 数据；可从 ICE I/O 线程调用。
    void OnSctpPacket(const std::uint8_t* data, std::uint32_t len);

    // 汇总 data-channel 统计条目。
    void AppendStats(std::vector<RtcStats>* out, std::uint64_t timestamp_ms) const;

    /// @brief 关闭 SCTP 并异步通知全部通道 Closed；可重复调用。
    void Close();

 private:
    /// @brief 将用户事件任务投递到 external_user_queue_；队列为空时同步执行。
    void PostToUserQueue(std::function<void()> fn);

    void PostEnsureStarted();
    void PostResetStream(std::uint16_t sid);
    void WireChannelCallbacks(const std::shared_ptr<DataChannelImpl>& channel);
    void OnChannelLocalClose(std::uint16_t sid,
                             const std::shared_ptr<DataChannelImpl>& channel);
    void OnRemoteStreamReset(std::uint16_t sid);
    void EnsureStarted();
    void OpenPendingChannels();
    void OnAssociationUp();
    // SCTP 关联丢失（超长中断）：标记关联下线并关闭全部通道。
    void OnAssociationDown();
    void OnRemoteChannelOpen(std::uint16_t sid,
                             const std::string& label,
                             bool ordered);
    void OnLocalChannelAck(std::uint16_t sid);
    void OnMessage(std::uint16_t sid, bool binary,
                   const std::uint8_t* data, std::uint32_t len);

    TimerQueue* external_rtc_queue_ = nullptr;   // 非拥有（PC 持有），RTC 内部事件
    TaskQueue* external_user_queue_ = nullptr;   // 非拥有（PC 持有），用户回调投递

    // 异步定时器与外部 DataChannel 关闭回调的生命周期令牌：Close() 持锁置空，
    // 确保外部 TimerQueue 长于本对象存活或并发关闭时不会触碰悬空 this。
    struct AliveToken {
        std::recursive_mutex mu;
        DataChannelManager* self = nullptr;
    };
    std::shared_ptr<AliveToken> alive_ = std::make_shared<AliveToken>();

    mutable std::mutex mu_;
    std::shared_ptr<SctpSession> sctp_;
    DataChannelRegistry registry_;
    bool want_ = false;
    bool ready_ = false;
    bool closed_ = false;
    bool association_up_ = false;
    // 缺省按本端为 DTLS client（与 SDP 远端 actpass 缺省一致）；
    // SetLocalIsDtlsClient 在协商后修正。
    bool local_is_dtls_client_ = true;
    SctpSession::OutboundFn outbound_;   // StartAsync 时注入
    std::function<void(std::shared_ptr<DataChannel>)> on_data_channel_;
};

}  // namespace xrtc

#endif  // XRTC_RTC_DATA_DATA_CHANNEL_MANAGER_H_
