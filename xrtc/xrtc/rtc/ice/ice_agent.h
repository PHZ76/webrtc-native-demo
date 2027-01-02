#ifndef XRTC_ICE_ICE_AGENT_H_
#define XRTC_ICE_ICE_AGENT_H_

#include <atomic>
#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <mbedtls/pk.h>
#include <mbedtls/x509_crt.h>

#include "net/event_loop.h"
#include "net/timer_queue.h"
#include "rtc/crypto/certificate.h"
#include "rtc/crypto/dtls_session.h"
#include "rtc/ice/ice_types.h"
#include "rtc/ice/ice_utils.h"
#include "net/network.h"
#include "net/udp_transport.h"

namespace xrtc {

class SrtpSession;
class StunMessage;

/// @brief ICE 连通性检查与提名的生命周期状态。
enum class IceAgentState : std::uint8_t {
    kNew = 0,
    kCheckConnection,
    kConnected,
    kNominating,
    kReady,
    kDisconnected,
    kFailed,
    kClosed,
};

/// @brief 返回状态的稳定文本名称。
const char* IceAgentStateName(IceAgentState s);

/// @brief 判断状态迁移是否允许。
/// @note 任意状态可迁移至 Closed；非法迁移由调用方忽略。
bool IceAgentStateCanTransition(IceAgentState from, IceAgentState to);

inline constexpr std::chrono::milliseconds kIceCheckPollingInterval{50};
inline constexpr std::chrono::milliseconds kIceKeepAliveInterval{1000};
inline constexpr std::chrono::milliseconds kIceConnectivityTimeout{12000};
inline constexpr std::chrono::milliseconds kIceNominationTimeout{12000};
// controlling 方 USE-CANDIDATE 提名请求的重传间隔（RFC 5389 RTO 初始值）。
inline constexpr std::chrono::milliseconds kIceNominationRetransmitInterval{500};
// 连通后静默超过该时长（无任何入站包：STUN 心跳 / DTLS / 媒体）即降级为
// kDisconnected，但仍继续发送 STUN 心跳，对端恢复后可自愈回 kReady。
inline constexpr std::chrono::milliseconds kIceDisconnectGrace{15000};
// 进入 kDisconnected 后再静默超过该时长仍无任何入站包，则判定连接彻底死亡，
// 迁移 kFailed 终态（不再尝试）。两段合计 30s。
inline constexpr std::chrono::milliseconds kIceDisconnectFailGrace{15000};

/// @brief ICE 候选对检查状态。
enum class IceCandidatePairState : std::uint8_t {
    kFrozen = 0,
    kWaiting,
    kInProgress,
    kSucceeded,
    kFailed,
};

/// @brief 使用一个本地 UDP socket 与一个远端地址构成的候选对。
struct IceCandidatePair {
    IceCandidateInfo local;
    IceCandidateInfo remote;
    UdpTransport*    local_transport = nullptr;  // 非拥有；指向 local_sockets_ 内 transport
    std::uint64_t    priority = 0;
    IceCandidatePairState state = IceCandidatePairState::kFrozen;
    bool             nominated = false;
    // 该 pair 所属 ICE 代际（与候选的 generation 一致）；恒为 0
    // （ICE restart 机制已移除，保留字段以兼容 pair 同代际过滤逻辑）。
    std::uint32_t    generation = 0;
    std::array<std::uint8_t, 12> last_tid{};
    bool             tid_valid = false;
    bool             last_request_use_candidate = false;
    // 上次检查请求携带的角色（RFC 8445 §7.2.5.1：收到 487 后须切到与所发
    // 请求相反的角色——角色可能在请求发出后已因对端请求切换过，不能读现值）。
    bool             last_request_controlling = true;
    bool             srflx_probe = false;
    std::uint8_t     srflx_probe_retries = 0;
    std::chrono::steady_clock::time_point last_request_at{};
    std::chrono::steady_clock::time_point last_succeeded_at{};
};

struct LocalHostSocket {
    IceCandidateInfo candidate;
    std::unique_ptr<UdpTransport> transport;
};

/// @brief UDP ICE agent，并承担 RFC 5764 的 DTLS/SRTP 边界分流。
/// @details 每个 host 候选使用独立 socket。选中的候选对承载 STUN、DTLS、
/// SRTP/SRTCP 和 SCTP/DTLS；协议回调均从其 EventLoop I/O 线程触发。
class IceAgent {
 public:
    using OnDataReceivedFn = std::function<void(const std::uint8_t* data,
                                                std::uint32_t len,
                                                const SocketAddress& from)>;
    using OnStateChangeFn  = std::function<void(IceAgentState state)>;
    using OnLocalCandidateFn =
        std::function<void(const IceCandidateInfo& candidate)>;
    /// @brief 从 DTLS 解出的 SCTP 应用数据回调。
    using OnSctpDataFn =
        std::function<void(const std::uint8_t* data, std::uint32_t len)>;
    IceAgent();
    ~IceAgent();

    IceAgent(const IceAgent&) = delete;
    IceAgent& operator=(const IceAgent&) = delete;

    /// @brief 初始化 ICE、事件循环和 DTLS；rtc_queue 用于 DTLS 客户端重传（非拥有）。
    bool Init(TimerQueue* rtc_queue);
    bool Start();

    /// @brief 添加已解析 STUN 服务器；Start 后会补做一轮 srflx 收集。
    void AddStunServer(const SocketAddress& server);
    /// @brief 添加 STUN URL 并异步解析。
    /// @note Close 或析构后的迟到 DNS 回调会被安全丢弃。
    void AddStunServer(const std::string& url);
    void SetRemoteIceCredentials(std::string ufrag, std::string pwd);
    void SetControlling(bool controlling);
    bool IsControlling() const;

    const std::string& LocalUfrag() const { return local_ufrag_; }
    const std::string& LocalPwd()   const { return local_pwd_; }

    bool AddRemoteCandidate(const IceCandidateInfo& candidate);

    /// @brief 发送 DTLS 或明文 RTP/RTCP 数据。
    /// @details DTLS 记录原样发送；RTP/RTCP 仅在 SRTP 就绪后由本类加密发送。
    bool SendData(const std::uint8_t* data, std::uint32_t len);

    /// @brief 返回用于 SDP a=fingerprint 的本端 SHA-256 指纹。
    std::string LocalDtlsFingerprint() const;
    /// @brief 设置远端 SDP DTLS 指纹和角色。
    /// @param remote_is_active 远端 setup=active 时本端充当 DTLS server。
    void SetRemoteDtlsParameters(std::string fingerprint, bool remote_is_active);
    /// @brief 设置 DTLS 状态回调；Connected 时 SRTP 已就绪，且回调在锁外调用。
    void SetOnDtlsStateChange(std::function<void(DtlsTransportState)> fn);
    /// @brief 设置 DTLS 解出的 SCTP 明文回调。
    void SetOnSctpData(OnSctpDataFn fn);
    /// @brief 将 SCTP 数据封装为 DTLS application data 发送。
    bool SendApplicationData(const std::uint8_t* data, std::uint32_t len);

    void SetOnDataReceived(OnDataReceivedFn fn);
    void SetOnStateChange(OnStateChangeFn fn);
    void SetOnLocalCandidate(OnLocalCandidateFn fn);

    /// @brief 停止检查、关闭 socket 和 DTLS，并使异步 DNS 回调失效。
    void Close();

    IceAgentState State() const;

    EventLoop* Loop() { return loop_.get(); }

 private:
    void StepStateMachine();
    void TransitionTo(IceAgentState new_state);

    // 边界分流与 DTLS/SRTP（发送侧 Raw 发送不加密）。
    bool SendRaw(const std::uint8_t* data, std::uint32_t len);
    void HandleDtlsPacket(UdpTransport* recv_transport,
                          const std::uint8_t* data,
                          std::uint32_t len,
                          const SocketAddress& from);
    void HandleMediaPacket(UdpTransport* recv_transport,
                           const std::uint8_t* data,
                           std::uint32_t len,
                           const SocketAddress& from);
    // ICE 连通且远端指纹就绪后启动 DTLS（幂等）。
    void TryStartDtls();
    void OnDtlsStateChange(DtlsTransportState state);

    void GatherHostCandidates();
    void GatherSrflxCandidates();

    // 首次调用生成 IceAgent 长期持有的 ECDSA P-256 证书；之后幂等。
    bool EnsureCertificate();
    // 用 IceAgent 长期证书（借用）创建并接线一个新 DTLS 会话。
    bool CreateBorrowedDtlsSession();

    void HandlePacket(UdpTransport* recv_transport,
                      const std::uint8_t* data,
                      std::uint32_t len,
                      const SocketAddress& from);

    bool IsStunPacket(const std::uint8_t* data, std::uint32_t len) const;
    void HandleStunPacket(UdpTransport* recv_transport,
                          const std::uint8_t* data,
                          std::uint32_t len,
                          const SocketAddress& from);
    void OnStunBindingRequest(UdpTransport* recv_transport,
                              const std::uint8_t* data,
                              std::uint32_t len,
                              const SocketAddress& from);

    // ---- OnStunBindingRequest 子步骤 ----
    /// @brief 反序列化 STUN 请求并校验 MESSAGE-INTEGRITY；本地 pwd 失败时
    /// 回退远端 pwd（兼容对端以自身凭据构造请求的场景）。
    std::unique_ptr<StunMessage> DeserializeStunRequest(const std::uint8_t* data,
                                                        std::uint32_t len);
    /// @brief RFC 8445 §7.3.1.1 角色冲突裁决；发生冲突时回 487 并返回 true。
    bool HandleRoleConflict(const StunMessage& msg,
                            UdpTransport* recv_transport,
                            const SocketAddress& from);
    /// @brief 请求来自当前本地 socket 且 pair 不存在时，学习 prflx 候选并建 pair。
    void LearnPeerReflexiveCandidate(UdpTransport* recv_transport,
                                     const SocketAddress& from,
                                     std::uint32_t remote_priority);
    /// @brief controlled 方接受 USE-CANDIDATE：标记 pair 成功并提名。
    void HandleUseCandidateNomination(UdpTransport* recv_transport,
                                      const SocketAddress& from,
                                      bool has_use_candidate);
    /// @brief 构造并发送 Binding Success（XOR-MAPPED-ADDRESS + MI）；
    /// 发送成功后把对应 pair 加入 triggered check 队列。
    void SendStunBindingSuccess(UdpTransport* recv_transport,
                                const StunMessage& req,
                                const SocketAddress& from);
    void OnStunBindingSuccess(UdpTransport* recv_transport,
                              const std::uint8_t* data,
                              std::uint32_t len,
                              const SocketAddress& from);

    // ---- OnStunBindingSuccess 子步骤 ----
    /// @brief 反序列化 STUN 响应并用远端 pwd 校验 MESSAGE-INTEGRITY。
    std::unique_ptr<StunMessage> DeserializeStunResponse(const std::uint8_t* data,
                                                         std::uint32_t len);
    /// @brief srflx 探测响应（STUN 服务器所回，无 MI）：学习 server-reflexive
    /// 本地候选并对所有远端候选建 pair。返回 true 表示已处理，
    /// 不再走连通性检查路径。
    bool HandleSrflxProbeResponse(const std::uint8_t* data, std::uint32_t len);
    /// @brief 成功响应的 XOR-MAPPED-ADDRESS 与 pair 本地地址不一致时，
    /// 学习 prflx 本地候选并更新 pair。
    void LearnLocalPrflxFromMappedAddress(IceCandidatePair* p,
                                          UdpTransport* recv_transport,
                                          const StunMessage& msg);
    void OnStunBindingError(UdpTransport* recv_transport,
                            const std::uint8_t* data,
                            std::uint32_t len,
                            const SocketAddress& from);
    /// @brief RFC 8445 §7.3.1.1 角色冲突裁决后切换角色；调用方须持 mu_。
    /// @details 切为 controlling 且已连通时立即发起提名。
    void SwitchRole(bool controlling);

    bool SendBindingRequest(IceCandidatePair* pair, bool with_use_candidate);
    bool SendBindingIndication(IceCandidatePair* pair);

    void OnCheckTimer();
    void OnKeepAliveTimer();

    void EnsurePair(const IceCandidateInfo& remote);
    UdpTransport* FindTransportForLocal(const SocketAddress& local_addr);
    void AttachLocalTransport(IceCandidatePair* pair);
    IceCandidatePair* FindPairByLocalTransportAndRemote(
        UdpTransport* local_transport,
        const SocketAddress& remote);
    IceCandidatePair* FindPairByRemote(const SocketAddress& remote);
    IceCandidatePair* FindPairByTransactionId(const std::uint8_t tid[12]);
    IceCandidatePair* SelectHighestPrioritySucceeded();
    void NominateBestPair();
    void OnRemoteDataOnSendingPair(UdpTransport* recv_transport,
                                      const SocketAddress& from);
    void StartKeepAlive();

    std::unique_ptr<EventLoop> loop_;
    std::vector<std::unique_ptr<LocalHostSocket>> local_sockets_;

    std::string local_ufrag_;
    std::string local_pwd_;
    std::string remote_ufrag_;
    std::string remote_pwd_;

    mutable std::recursive_mutex mu_;
    std::vector<IceCandidateInfo> local_candidates_;
    std::vector<IceCandidateInfo> remote_candidates_;
    std::vector<SocketAddress> stun_servers_;
    std::vector<std::unique_ptr<IceCandidatePair>> pairs_;
    std::deque<IceCandidatePair*> triggered_checks_;
    IceCandidatePair* nominated_pair_ = nullptr;
    bool application_data_confirmed_ = false;
    bool keep_alive_started_ = false;
    bool is_controlling_ = true;
    // Start() 已调用、候选收集已开启；此后 AddStunServer 需补跑 srflx 收集。
    bool gathering_started_ = false;
    std::uint64_t tie_breaker_ = 0;

    // ICE 代际标记：恒为 0（ICE restart 机制已移除，保留字段避免改动候选/pair
    // 的代际打标与 pair 过滤逻辑）。
    std::atomic<std::uint32_t> generation_{0};
    TimerQueue* rtc_queue_ = nullptr;  // 非拥有，创建 DTLS 会话时传入

    OnDataReceivedFn   on_data_;
    OnStateChangeFn    on_state_;
    OnLocalCandidateFn on_local_cand_;

    std::atomic<IceAgentState> state_{IceAgentState::kNew};

    // ---- DTLS / SRTP（ICE 边界安全层）----
    std::unique_ptr<DtlsSession> dtls_;
    std::unique_ptr<SrtpSession> srtp_;
    // 跨会话复用的长期证书：所有权在 IceAgent，所有 DtlsSession
    // 均以借用方式使用，保证 a=fingerprint 稳定不变。
    mbedtls_x509_crt owned_cert_{};
    mbedtls_pk_context owned_key_{};
    bool certificate_ready_ = false;
    std::string remote_fingerprint_;
    bool dtls_local_is_server_ = false;
    bool dtls_started_ = false;
    bool dtls_ready_ = false;   // Start 成功，入站 DTLS 可直接处理
    struct PendingDtlsPacket { std::vector<std::uint8_t> bytes; };
    std::vector<PendingDtlsPacket> pending_dtls_packets_;
    std::function<void(DtlsTransportState)> on_dtls_state_;
    OnSctpDataFn on_sctp_data_;

    // DNS 回调的生命周期令牌：Close() 在锁内置 false；回调必须持同一把锁
    // 检查标志并使用 this。锁保证回调与 Close/析构互斥——纯 atomic 标志无法
    // 防止"检查通过后对象被另一线程析构"的窗口。
    struct DnsAliveToken {
        std::mutex mu;
        bool alive = true;
    };
    std::shared_ptr<DnsAliveToken> alive_ = std::make_shared<DnsAliveToken>();

    IoTimer check_timer_;
    IoTimer keep_alive_timer_;

    std::chrono::steady_clock::time_point check_start_at_{};
    std::chrono::steady_clock::time_point disconnected_at_{};
    std::chrono::steady_clock::time_point last_data_at_{};
};

}  // namespace xrtc

#endif  // XRTC_ICE_ICE_AGENT_H_
