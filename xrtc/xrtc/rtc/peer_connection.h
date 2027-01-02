#ifndef XRTC_RTC_PEER_CONNECTION_H_
#define XRTC_RTC_PEER_CONNECTION_H_

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "net/network.h"
#include "net/task_queue.h"
#include "net/timer_queue.h"
#include "rtc/cc/bitrate_allocator.h"
#include "rtc/cc/gcc_controller.h"
#include "rtc/cc/simulcast_rate_allocator.h"
#include "rtc/cc/twcc_feedback_generator.h"
#include "rtc/cc/twcc_sequence_allocator.h"
#include "rtc/crypto/dtls_types.h"
#include "rtc/ice/ice_agent.h"
#include "rtc/media_track.h"
#include "rtc/rtcp/rtcp_agent.h"
#include "rtc/sdp/negotiation.h"
#include "rtc/xrtc_api.h"

namespace xrtc {

class DataChannelManager;
class RtpReceiver;
class RtpSender;

/// @brief PeerConnection 的内部编排实现。
///
/// 该类协调 ICE/DTLS/SRTP、RTP 收发、RTCP、SDP 和数据通道。它采用 Unified
/// Plan：transceivers_ 的顺序即 SDP m-line 顺序；用户回调始终经 user_queue_
/// 异步交付。实例仅由 PeerConnection::Create() 创建并以接口指针暴露。
/// 库内部实现头，不属于公开 API（公开接口见 rtc/xrtc_api.h）。
class PeerConnectionImpl final : public PeerConnection {
 public:
    PeerConnectionImpl();
    ~PeerConnectionImpl() override;

    PeerConnectionImpl(const PeerConnectionImpl&) = delete;
    PeerConnectionImpl& operator=(const PeerConnectionImpl&) = delete;

    /// @brief 分配 ICE、DTLS、RTCP 与回调队列等运行时资源。
    bool Init(const RtcConfiguration& config) override;

    /// @brief 幂等关闭连接并停止内部工作线程。
    void Close() override;

    // -------------------------------------------------------------------------
    // SDP 协商与 ICE 候选
    // -------------------------------------------------------------------------
    /// @brief 生成本地 offer SDP，不执行信令传输。
    bool CreateOffer(std::string* out_sdp) override;

    /// @brief 根据已设置的远端 offer 生成本地 answer SDP。
    bool CreateAnswer(std::string* out_sdp) override;

    /// @brief 保存本地 SDP 并设置 ICE controlling 角色。
    bool SetLocalDescription(SdpType type, const std::string& sdp) override;

    /// @brief 解析远端 SDP，配置 ICE/DTLS 并建立或匹配 transceiver。
    bool SetRemoteDescription(SdpType type, const std::string& sdp) override;

    /// @brief 喂入远端 ICE 候选（WebRTC 风格字符串）。
    bool AddIceCandidate(const std::string& candidate_sdp) override;

    /// @brief 读取已设置的本地描述；尚未设置时返回 false。
    bool GetLocalDescription(SdpType* type, std::string* sdp) const override;

    /// @brief 查询当前 ICE 角色是否为 controlling。
    bool IsIceControlling() const;

    // -------------------------------------------------------------------------
    // 媒体轨与收发器
    // -------------------------------------------------------------------------
    /// @brief 创建用于喂入编码帧的本地轨。
    std::shared_ptr<MediaTrack> CreateLocalTrack(
        MediaTrackKind kind, const std::string& track_id) override;

    /// @brief 将本地轨挂接到 transceiver；必要时新建 sendrecv transceiver。
    std::shared_ptr<RtpTransceiver> AddTrack(
        std::shared_ptr<MediaTrack> local_track,
        const std::string& stream_id) override;
    bool ReplaceTrack(const std::string& mid,
                      std::shared_ptr<MediaTrack> local_track) override;
    bool RemoveTrack(const std::string& mid) override;

    /// @brief 创建指定方向的 transceiver；recvonly 可用于纯拉流端。
    std::shared_ptr<RtpTransceiver> AddTransceiver(
        MediaTrackKind kind, const RtpTransceiverInit& init) override;

    /// @brief 按 m-line 顺序返回全部 transceiver 的快照。
    std::vector<std::shared_ptr<RtpTransceiver>> GetTransceivers()
        const override;

    // -------------------------------------------------------------------------
    // 回调注册与码率控制
    // -------------------------------------------------------------------------
    /// @brief 设置本地 ICE 候选回调；候选由应用经信令通道发送。
    void SetOnIceCandidateCallback(OnIceCandidateCallback callback) override;

    /// @brief 设置连接状态迁移回调，在用户任务队列异步执行。
    void SetOnConnectionStateChangeCallback(
        OnConnectionStateChangeCallback callback) override;

    /// @brief 设置远端轨回调。
    void SetOnTrackCallback(
        std::function<void(std::shared_ptr<RtpTransceiver>)> cb) override;

    /// @brief 设置 GCC 目标码率更新回调，在用户任务队列异步执行。
    void SetOnTargetBitrateChangeCallback(
        OnTargetBitrateChangeCallback callback) override;

    /// @brief 设置远端关键帧请求（PLI/FIR）回调，在用户任务队列异步执行。
    void SetOnKeyFrameRequestedCallback(
        OnKeyFrameRequestedCallback callback) override;

    /// @brief 告知拥塞控制当前编码器目标码率（各发送流之和，bps）。
    void SetDesiredSendBitrate(std::uint32_t bitrate_bps) override;

    /// @brief 运行时调整 GCC 发送带宽总探测范围（bps）；传 0 的维保持不变。
    void SetSendBitrateLimits(std::uint32_t min_bps,
                              std::uint32_t max_bps) override;

    // -------------------------------------------------------------------------
    // 数据通道
    // -------------------------------------------------------------------------
    /// @brief 设置远端 DataChannel 创建回调。
    void SetOnDataChannelCallback(
        std::function<void(std::shared_ptr<DataChannel>)> cb) override;

    /// @brief 创建本地 DataChannel；SCTP association 就绪后自动通过 DCEP 打开。
    std::shared_ptr<DataChannel> CreateDataChannel(
        const std::string& label, const DataChannelInit& init) override;

    // -------------------------------------------------------------------------
    // 统计与状态查询
    // -------------------------------------------------------------------------
    /// @brief 返回当前统计快照；时间戳采用 wall clock 毫秒。
    std::vector<RtcStats> GetStats() const override;

    /// @brief 无锁读取当前聚合连接状态。
    PeerConnectionState GetConnectionState() const override;

 private:
    // -------------------------------------------------------------------------
    // 子模块初始化与装配
    // -------------------------------------------------------------------------
    /// @brief 创建并初始化 ICE/DTLS 传输，配置 STUN 与全部上抛回调。
    /// @return 初始化成功返回 true；失败时 ice_agent_ 可能处于半初始化状态，由调用方处理。
    /// @note SetOnSctpData 回调会在 SCTP 数据到达时触发，此时 data_channels_
    ///       已在 Init 后续步骤中创建，故回调内做空指针判断即可。
    bool InitIceAgent(const RtcConfiguration& cfg);

    /// @brief 创建 RtcpAgent 并装配发送通道与入站回调（关键帧请求等）。
    /// @return 初始化成功返回 true。
    bool InitRtcp();

    /// @brief 创建并装配 GCC 拥塞控制：会话级 TWCC 序列空间、控制器、
    ///     探测/目标码率回调、RtcpAgent 的 TWCC/RR 注入回调，以及接收端
    ///     TWCC 反馈生成器。
    /// @return 初始化成功返回 true。
    bool InitGcc(const RtcConfiguration& cfg);

    // -------------------------------------------------------------------------
    // 收发器装配：创建发送引擎、挂接码率观察者
    // -------------------------------------------------------------------------
    /// @brief 为具备发送方向、但尚无发送引擎的收发器创建 RtpSender。
    /// @pre 调用方持有 state_mu_。
    /// @note 创建时会分配 SSRC 并绑定当前本地轨。
    void CreateRtpSender(const std::shared_ptr<RtpTransceiverImpl>& tx);

    /// @brief 按远端协商出的媒体行同步更新该收发器下所有 RtpSender 的 PT/RTX/扩展 ID。
    /// @pre 调用方持有 state_mu_。
    void ApplyNegotiatedSenderParams(
        const std::shared_ptr<RtpTransceiverImpl>& tx,
        const SdpRemoteMediaInfo& m);

    /// @brief 把发送轨注册进 BitrateAllocator 并挂接配置变更通知。
    /// @param senders 该 transceiver 的全部发送流（simulcast 时逐层一个；
    ///     下标 = spatial layer）；单流时恰好一个元素。
    /// @pre 调用方持有 state_mu_。
    void RegisterBitrateObserver(
        const std::shared_ptr<RtpTransceiverImpl>& tx,
        const std::vector<RtpSender*>& senders);

    /// @brief simulcast 视频轨：轨级分配结果经 SimulcastRateAllocator 做
    /// 层间分配（砍层/恢复），逐层下发 sender 暂停与 NACK 桶。
    /// @pre 调用方持有 state_mu_。
    void RegisterSimulcastBitrateObserver(
        const std::shared_ptr<RtpTransceiverImpl>& tx,
        const std::vector<RtpSender*>& senders,
        std::uint32_t min_bps, std::uint32_t max_bps, double prio);

    // -------------------------------------------------------------------------
    // 收发器查找与远端 m-line 复用
    // -------------------------------------------------------------------------
    /// @brief 按 MID 查找已配对的收发器。
    /// @pre 调用方持有 state_mu_。
    /// @return MID 为空或未匹配时返回 nullptr。
    std::shared_ptr<RtpTransceiverImpl> FindTransceiverByMid(
        const std::string& mid) const;

    /// @brief 按媒体序号（m-line 下标）查找收发器。
    /// @pre 调用方持有 state_mu_。
    std::shared_ptr<RtpTransceiverImpl> FindTransceiverByIndex(
        std::size_t media_ordinal) const;

    /// @brief 为远端 offer 的 m-line 复用或创建收发器。
    /// @pre 调用方持有 state_mu_。
    /// @details 优先复用未分配 MID 的同类收发器；否则创建一个方向反转、MID
    /// 回显的新收发器。
    std::shared_ptr<RtpTransceiverImpl> AdoptOrCreateTransceiver(
        const SdpRemoteMediaInfo& m, std::size_t media_ordinal);

    /// @brief 查找协商后的远端媒体参数。
    /// @pre 调用方持有 state_mu_。
    /// @return 优先按 MID 匹配；未匹配时按媒体序号回退，仍未匹配则为 nullptr。
    const SdpRemoteMediaInfo* FindRemoteMediaByMid(
        const std::string& mid) const;

    // -------------------------------------------------------------------------
    // 用户任务投递：跨线程把回调安全交付到用户线程
    // -------------------------------------------------------------------------
    /// @brief 将任务投递到 user_queue_ 串行执行。
    void PostUserTask(std::function<void()> fn);

    /// @brief 将接收帧安全地投递给用户回调。
    /// @details Frame 载荷来自 JitterBuffer 的临时组帧缓冲；在 IO 线程深拷贝
    /// 后经 user_queue_ 交付，避免回调访问失效内存。
    void PostFrame(std::shared_ptr<MediaTrackImpl> track, const Frame& frame);

    // -------------------------------------------------------------------------
    // ICE 事件回调
    // -------------------------------------------------------------------------
    /// @brief 本端 gather 到新 ICE 候选时触发，经 user_queue_ 上抛。
    void OnLocalCandidate(const IceCandidateInfo& c);

    /// @brief 处理 ICE 解复用和 SRTP 解密后的明文 RTP/RTCP。
    void OnIcePacket(const std::uint8_t* data, std::uint32_t len,
                     const SocketAddress& from);

    /// @brief ICE 连接状态变化时更新 PC 连接状态。
    void OnIceStateChange(IceAgentState s);

    // -------------------------------------------------------------------------
    // DTLS 与接收路径
    // -------------------------------------------------------------------------
    /// @brief 判断本端应否作为 DTLS client。
    /// @pre 调用方持有 state_mu_。
    bool LocalIsDtlsClient() const {
        return remote_setup_ != SdpDtlsSetupRole::kActive;
    }

    /// @brief 将入站明文 RTP 路由至对应的 RtpReceiver。
    /// @return 报文被接收器接受时为 true；先按 SSRC，再按 payload type 匹配。
    bool HandleIncomingRtp(const std::uint8_t* data, std::uint32_t len);

    /// @brief 在 DTLS 连通后创建所有 RTP 接收器并接入远端轨回调链。
    void CreateRtpReceivers();
    void StopReceiverForMid(const std::string& mid);

    /// @brief DTLS 传输状态变化回调。
    void OnDtlsStateChange(DtlsTransportState dtls_state);

    // -------------------------------------------------------------------------
    // 其它内部调度
    // -------------------------------------------------------------------------
    /// @brief 启动 5 ms 周期的 RTC 节拍定时器（驱动 RTCP/GCC/TWCC）。
    void StartRtcTick();

    /// @brief 变更连接状态并经 user_queue_ 通知用户。
    void SetConnectionState(PeerConnectionState new_state);

    // =========================================================================
    // 成员变量
    // =========================================================================

    // --- 同步与线程基础设施 ---
    /// 保护协商状态、收发器表与描述信息的互斥锁。
    mutable std::mutex state_mu_;
    /// RTC 内部事件队列（DTLS/SCTP/RTCP 轮询等），与 user_queue_ 对称。
    std::unique_ptr<TimerQueue> rtc_queue_;
    /// 用户回调串行投递队列，保证回调在同一线程按序触发。
    std::unique_ptr<TaskQueue> user_queue_;

    // --- 传输与协议栈 ---
    std::unique_ptr<IceAgent> ice_agent_;                       ///< ICE agent（UDP 选路）。
    std::unique_ptr<RtcpAgent> rtcp_agent_;                     ///< RTCP 收发与统计。
    std::unique_ptr<DataChannelManager> data_channels_;   ///< SCTP 数据通道管理。

    // --- 媒体收发 ---
    /// 收发器表，顺序即 SDP m-line 顺序。
    std::vector<std::shared_ptr<RtpTransceiverImpl>> transceivers_;
    std::vector<std::shared_ptr<RtpSender>> senders_;
    std::vector<std::shared_ptr<RtpReceiver>> receivers_;
    std::set<std::string> receiver_mids_;
    std::map<std::string, std::shared_ptr<RtpReceiver>> receiver_by_mid_;
    /// SSRC（含 RTX SSRC）→ receiver 直路由表，与 receivers_ 同锁增删；
    /// 避免线性试探把新 mid 的包先送到旧 receiver 拒收。
    std::map<std::uint32_t, std::shared_ptr<RtpReceiver>> receiver_by_ssrc_;
    std::vector<IceCandidateInfo> local_ice_candidates_;    ///< 已 gather 的本端候选。

    // --- 本地 SDP 描述状态 ---
    bool has_local_description_ = false;                  ///< 是否已设置本地描述。
    SdpType local_description_type_ = SdpType::kOffer;    ///< 本地描述类型。
    std::string local_description_sdp_;                   ///< 本地描述原文。

    // --- 远端协商信息 ---
    SdpDtlsSetupRole remote_setup_ = SdpDtlsSetupRole::kActPass;  ///< 对端 DTLS setup。
    bool remote_ice_lite_ = false;                        ///< 对端是否 ice-lite。
    SdpRemoteDescriptionInfo remote_sdp_info_;            ///< 远端会话级描述信息。
    std::vector<SdpRemoteMediaInfo> remote_media_;        ///< 远端各 m-line 媒体参数。

    // --- 拥塞控制与码率分配 ---
    // GCC 拥塞控制（GoogCC 发送端估计）；twcc_sequence_allocator_ 为会话级共享的
    // transport-wide 序号空间，注入各 RtpSender。
    std::shared_ptr<TwccSequenceAllocator> twcc_sequence_allocator_;
    std::unique_ptr<GccController> gcc_controller_;
    // GCC 总目标码率的轨级分配 + 轨内媒体/NACK 拆分（含丢包滤波、RTT 门、
    // 滞回，全部内聚在 BitrateAllocator 内），输出逐轨 {编码器码率,
    // NACK 带宽}：媒体经 transceiver 回调上抛，NACK 带宽下调 sender。
    BitrateAllocator bitrate_allocator_;
    // simulcast 视频轨的层间分配器（与 transceiver 一一对应，随 PC 析构；
    // 回调只发生在 GCC/RR 处理线程，传输停止后即不再触发）。
    std::map<BitrateAllocator::Key, std::unique_ptr<SimulcastRateAllocator>>
        simulcast_allocators_;
    // 接收端 TWCC 反馈生成：记录入站包到达时刻并周期回送 transport-cc 反馈。
    TwccFeedbackGenerator twcc_feedback_generator_;
    std::atomic<std::uint32_t> inbound_rtp_packets_seen_{0};  ///< 入站 RTP 包计数。

    // --- 定时器 ---
    TimerQueue::TimerId rtc_tick_timer_ = 0;         ///< RTC 周期节拍定时器句柄（驱动 RTCP/GCC/TWCC）。

    // --- 用户回调 ---
    OnIceCandidateCallback on_ice_candidate_;                       ///< 本端候选回调。
    OnConnectionStateChangeCallback on_state_;                 ///< 连接状态回调。
    OnTargetBitrateChangeCallback on_target_bitrate_;          ///< 目标码率回调。
    OnKeyFrameRequestedCallback on_key_frame_;                 ///< 关键帧请求回调。
    std::function<void(std::shared_ptr<RtpTransceiver>)> on_track_;  ///< 远端轨回调。

    // --- 连接状态 ---
    std::atomic<bool> closed_{false};
    std::atomic<PeerConnectionState> state_{PeerConnectionState::kNew};
};

}  // namespace xrtc

#endif  // XRTC_RTC_PEER_CONNECTION_H_
