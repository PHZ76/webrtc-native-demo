// ICE 传输核心实现。
//
// 该文件以候选对为发送单位：STUN 检查选定一个本地 socket 与远端地址后，DTLS、
// SRTP/SRTCP 与 SCTP/DTLS 都复用该对。所有收包路径先在此完成 RFC 5764 分流；
// 明文媒体才向上交付，从而确保上层永不接触 STUN 或密文数据。

#include "rtc/ice/ice_agent.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <variant>
#include <vector>

#include "net/io_buffer.h"
#include "net/logger.h"
#include "net/random_utils.h"
#include "net/dns_resolver.h"
#include "rtc/crypto/srtp_session.h"
#include "rtc/ice/stun_message.h"
#include "rtc/rtp/rtp_packet.h"

namespace xrtc {

namespace {

inline std::chrono::steady_clock::time_point Now() {
    return std::chrono::steady_clock::now();
}

// SRTP 原地加密的缓冲尾部预留（覆盖 AES_CM_HMAC_SHA1_80 的 10B auth tag）。
constexpr std::uint32_t kSrtpTailReserve = 32;
// DTLS 启动前到达的入站 DTLS 包缓存上限（防握手乱序丢包）。
constexpr std::size_t kMaxPendingDtlsPackets = 8;
// RFC 8445 §7.2.5.1 / §7.3.1.1：角色冲突错误码。
constexpr std::uint16_t kStunErrorRoleConflict = 487;

// 两遍式 STUN 序列化：先探测所需长度再实际写出；失败返回空 vector
// （合法 STUN 消息至少含 20 字节头，空 vector 与失败无歧义）。
std::vector<std::uint8_t> SerializeStunToVector(
        const StunMessage& msg,
        const std::uint8_t* password, std::uint32_t password_len,
        bool generate_message_integrity) {
    std::uint32_t need = 0;
    if (!msg.Serialize(password, password_len,
                       /*mi=*/generate_message_integrity, /*fp=*/true,
                       nullptr, &need)) {
        return {};
    }
    std::vector<std::uint8_t> wire(need);
    std::uint32_t actual = need;
    if (!msg.Serialize(password, password_len,
                       /*mi=*/generate_message_integrity, /*fp=*/true,
                       wire.data(), &actual)) {
        return {};
    }
    wire.resize(actual);
    return wire;
}

}  // namespace

// 状态转移表将迁移合法性集中在此，调用侧只请求迁移而不重复编码规则。
const char* IceAgentStateName(IceAgentState s) {
    switch (s) {
        case IceAgentState::kNew:             return "New";
        case IceAgentState::kCheckConnection: return "CheckConnection";
        case IceAgentState::kConnected:       return "Connected";
        case IceAgentState::kNominating:      return "Nominating";
        case IceAgentState::kReady:           return "Ready";
        case IceAgentState::kDisconnected:    return "Disconnected";
        case IceAgentState::kFailed:          return "Failed";
        case IceAgentState::kClosed:          return "Closed";
    }
    return "?";
}

bool IceAgentStateCanTransition(IceAgentState from, IceAgentState to) {
    if (to == IceAgentState::kClosed) {
        return true;  // 任意状态可关闭。
    }
    if (from == IceAgentState::kClosed) {
        return false;
    }
    if (to == IceAgentState::kFailed) {
        return from != IceAgentState::kFailed;
    }
    switch (from) {
        case IceAgentState::kNew:
            return to == IceAgentState::kCheckConnection;
        case IceAgentState::kCheckConnection:
            return to == IceAgentState::kCheckConnection ||
                   to == IceAgentState::kConnected;
        case IceAgentState::kConnected:
            return to == IceAgentState::kNominating;
        case IceAgentState::kNominating:
            return to == IceAgentState::kReady;
        case IceAgentState::kReady:
            return to == IceAgentState::kReady ||
                   to == IceAgentState::kDisconnected;
        case IceAgentState::kDisconnected:
            // 收到入站包自愈回 kReady；超过宽限期则走终态 kFailed（由上方
            // to == kFailed 的通用分支放行）。
            return to == IceAgentState::kReady;
        case IceAgentState::kFailed:
        case IceAgentState::kClosed:
            return false;
    }
    return false;
}

IceAgent::IceAgent() : tie_breaker_(RandomU64()) {
    mbedtls_x509_crt_init(&owned_cert_);
    mbedtls_pk_init(&owned_key_);
}

IceAgent::~IceAgent() {
    Close();
    // 长期证书在此统一释放；借用它的 DtlsSession 均不持有所有权。
    FreeCertificateAndKey(&owned_cert_, &owned_key_);
}

bool IceAgent::EnsureCertificate() {
    if (certificate_ready_) {
        return true;
    }
    if (!CreateCertificateAndKey(/*generate_rsa=*/false,
                                 &owned_cert_, &owned_key_)) {
        XRTC_LOGE("ice: create long-lived cert+key failed");
        return false;
    }
    certificate_ready_ = true;
    return true;
}

bool IceAgent::CreateBorrowedDtlsSession() {
    if (!EnsureCertificate() || rtc_queue_ == nullptr) {
        return false;
    }
    auto session = std::make_unique<DtlsSession>();
    if (!session->InitBorrowedCertificate(rtc_queue_,
                                          &owned_cert_, &owned_key_)) {
        XRTC_LOGE("ice: borrowed-cert DTLS init failed");
        return false;
    }
    session->SetPacketSendCallback(
        [this](const std::uint8_t* d, std::uint32_t n) -> bool {
        return SendData(d, n);  // DTLS 记录在 SendData 中原样透传
    });
    session->SetOnStateChange(
        [this](DtlsTransportState s) { OnDtlsStateChange(s); });
    dtls_ = std::move(session);
    return true;
}

bool IceAgent::Init(TimerQueue* rtc_queue) {
    rtc_queue_ = rtc_queue;
    loop_ = std::make_unique<EventLoop>();
    if (!loop_->Init()) {
        XRTC_LOGE("ice: event loop init failed");
        return false;
    }
    if (local_ufrag_.empty()) {
        local_ufrag_ = IceGenerateUfrag();
        local_pwd_   = IceGeneratePwd();
    }
    // DTLS 会话随 ICE 创建；证书由 IceAgent 长期持有（ECDSA P-256），
    // 会话仅借用——IceAgent 长期持有同一证书、指纹不变。握手延迟到 ICE 连通
    // 且远端指纹就绪后由 TryStartDtls 触发。
    if (!CreateBorrowedDtlsSession()) {
        XRTC_LOGE("ice: dtls init failed");
        return false;
    }
    return true;
}

std::string IceAgent::LocalDtlsFingerprint() const {
    char buf[kCertificateFingerprintBufLen] = {};
    if (dtls_ != nullptr &&
        dtls_->GetLocalCertificateFingerprint(buf, sizeof(buf))) {
        return buf;
    }
    return {};
}

void IceAgent::SetRemoteDtlsParameters(std::string fingerprint,
                                       bool remote_is_active) {
    {
        std::lock_guard<std::recursive_mutex> g(mu_);
        remote_fingerprint_ = std::move(fingerprint);
        dtls_local_is_server_ = remote_is_active;
    }
    // 若 ICE 已连通（远端参数晚于连通到达），立即补启动。
    TryStartDtls();
}

void IceAgent::SetOnDtlsStateChange(std::function<void(DtlsTransportState)> fn) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    on_dtls_state_ = std::move(fn);
}

void IceAgent::SetOnSctpData(OnSctpDataFn fn) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    on_sctp_data_ = std::move(fn);
}

bool IceAgent::SendApplicationData(const std::uint8_t* data, std::uint32_t len) {
    DtlsSession* dtls = nullptr;
    {
        std::lock_guard<std::recursive_mutex> g(mu_);
        dtls = dtls_.get();
    }
    return dtls != nullptr &&
           dtls->PutApplicationData(data, static_cast<std::int32_t>(len));
}

void IceAgent::TryStartDtls() {
    {
        std::lock_guard<std::recursive_mutex> g(mu_);
        if (dtls_started_ || dtls_ == nullptr || remote_fingerprint_.empty()) {
            return;
        }
        const auto st = state_.load();
        if (st != IceAgentState::kConnected &&
            st != IceAgentState::kNominating &&
            st != IceAgentState::kReady) {
            return;
        }
        dtls_started_ = true;  // 占位防重入
    }
    XRTC_LOGI("ice: starting DTLS as %s",
              dtls_local_is_server_ ? "server(passive)" : "client(active)");
    if (!dtls_->Start(dtls_local_is_server_)) {
        std::lock_guard<std::recursive_mutex> g(mu_);
        dtls_started_ = false;
        pending_dtls_packets_.clear();
        return;
    }
    std::vector<PendingDtlsPacket> pending;
    {
        std::lock_guard<std::recursive_mutex> g(mu_);
        dtls_ready_ = true;
        pending.swap(pending_dtls_packets_);
    }
    for (auto& packet : pending) {
        std::int32_t n = static_cast<std::int32_t>(packet.bytes.size());
        if (dtls_->ProcessPacket(packet.bytes.data(), &n) && n > 0) {
            OnSctpDataFn cb;
            {
                std::lock_guard<std::recursive_mutex> g(mu_);
                cb = on_sctp_data_;
            }
            if (cb) cb(packet.bytes.data(), static_cast<std::uint32_t>(n));
        }
    }
}

void IceAgent::OnDtlsStateChange(DtlsTransportState state) {
    if (state == DtlsTransportState::kConnected) {
        // DtlsSession 的状态回调无去重（重传的 Finished 可能再次触发
        // kConnected）；SRTP 只初始化一次，避免重建会话导致 replay window 清零。
        bool srtp_ready = false;
        {
            std::lock_guard<std::recursive_mutex> g(mu_);
            srtp_ready = (srtp_ != nullptr);
        }
        // 校验远端证书指纹（与 SDP a=fingerprint 比对），导出 SRTP 密钥。
        if (!srtp_ready) {
            std::string fingerprint;
            bool we_are_server = false;
            {
                std::lock_guard<std::recursive_mutex> g(mu_);
                fingerprint = remote_fingerprint_;
                we_are_server = dtls_local_is_server_;
            }
            if (!fingerprint.empty() &&
                !dtls_->VerifyRemoteCertificateFingerprint(fingerprint.c_str())) {
                XRTC_LOGE("ice: remote DTLS fingerprint mismatch");
                state = DtlsTransportState::kFailed;
            } else {
                DtlsKeyingMaterial km;
                if (!dtls_->PopulateKeyingMaterial(&km)) {
                    XRTC_LOGE("ice: dtls key export failed");
                    state = DtlsTransportState::kFailed;
                } else {
                    // 本端是 DTLS server → 用 server write key 发送、client 收。
                    const std::uint8_t* tx_key = we_are_server
                        ? km.server_write_key : km.client_write_key;
                    const std::uint8_t* rx_key = we_are_server
                        ? km.client_write_key : km.server_write_key;
                    auto srtp = std::make_unique<SrtpSession>();
                    if (!srtp->Init(rx_key, tx_key, km.srtp_profile)) {
                        XRTC_LOGE("ice: srtp init failed");
                        state = DtlsTransportState::kFailed;
                    } else {
                        std::lock_guard<std::recursive_mutex> g(mu_);
                        srtp_ = std::move(srtp);
                        XRTC_LOGI("ice: DTLS connected, SRTP ready");
                    }
                }
            }
        }
    }
    std::function<void(DtlsTransportState)> cb;
    {
        std::lock_guard<std::recursive_mutex> g(mu_);
        cb = on_dtls_state_;
    }
    if (cb) cb(state);  // 锁外通知上层
}

bool IceAgent::Start() {
    if (loop_ == nullptr) return false;
    if (!loop_->Start()) return false;

    {
        std::lock_guard<std::recursive_mutex> g(mu_);
        gathering_started_ = true;
    }
    GatherHostCandidates();
    GatherSrflxCandidates();

    // 在 IO 线程上启动状态机定时器。
    loop_->PostTask([this]() {
        check_start_at_ = Now();
        TransitionTo(IceAgentState::kCheckConnection);
        check_timer_.Start(loop_.get(), kIceCheckPollingInterval,
                           [this]() { OnCheckTimer(); }, /*periodic=*/true);
    });
    return true;
}

void IceAgent::AddStunServer(const SocketAddress& server) {
    bool gathering_started = false;
    {
        std::lock_guard<std::recursive_mutex> g(mu_);
        stun_servers_.push_back(server);
        gathering_started = gathering_started_;
    }
    // STUN 地址可能由异步 DNS 在 Start 后才解析到，补一轮 srflx 收集。
    if (gathering_started) {
        GatherSrflxCandidates();
    }
}

void IceAgent::AddStunServer(const std::string& url) {
    std::string host;
    std::uint16_t port = 3478;
    if (!IceParseStunUrl(url, &host, &port)) {
        XRTC_LOGW("ice: ignore invalid stun url: %s", url.c_str());
        return;
    }
    // 域名异步解析（不阻塞调用方）；回调在 DnsResolver worker 线程触发，
    // 可能晚于本对象 Close/析构才到达——持令牌锁检查存活标志，保证使用
    // this 期间对象不会被析构。
    auto alive = alive_;
    DnsResolver::Instance().Resolve(host, port,
        [this, alive](bool ok, const SocketAddress& addr) {
            if (!ok) return;
            std::lock_guard<std::mutex> lk(alive->mu);
            if (alive->alive) {
                AddStunServer(addr);
            }
        });
}

void IceAgent::SetRemoteIceCredentials(std::string ufrag, std::string pwd) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    remote_ufrag_ = std::move(ufrag);
    remote_pwd_   = std::move(pwd);
}

void IceAgent::SetControlling(bool controlling) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    is_controlling_ = controlling;
}

bool IceAgent::IsControlling() const {
    std::lock_guard<std::recursive_mutex> g(mu_);
    return is_controlling_;
}

bool IceAgent::AddRemoteCandidate(const IceCandidateInfo& candidate) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    // 候选打上当前代际标记（恒为 0；保留字段以兼容 pair 同代际过滤）。
    IceCandidateInfo gen_candidate = candidate;
    gen_candidate.generation = generation_.load();
    remote_candidates_.push_back(gen_candidate);
    EnsurePair(gen_candidate);
    return true;
}

bool IceAgent::SendRaw(const std::uint8_t* data, std::uint32_t len) {
    UdpTransport* tx = nullptr;
    SocketAddress to;
    {
        std::lock_guard<std::recursive_mutex> g(mu_);
        if (nominated_pair_ == nullptr ||
            nominated_pair_->local_transport == nullptr) {
            return false;
        }
        tx = nominated_pair_->local_transport;
        to = nominated_pair_->remote.address;
    }
    return tx->SendTo(data, len, to);
}

bool IceAgent::SendData(const std::uint8_t* data, std::uint32_t len) {
    if (data == nullptr || len == 0) return false;
    const std::uint8_t b0 = data[0];
    if (IsDtlsPacket(b0)) {
        return SendRaw(data, len);  // DTLS 记录原样透传
    }
    if (IsRtpOrRtcpPacket(b0)) {
        SrtpSession* srtp = nullptr;
        bool can_send = false;
        {
            std::lock_guard<std::recursive_mutex> g(mu_);
            srtp = srtp_.get();
            // 加密前确认存在有效发送 pair。否则 protect 一旦执行就会推进
            // libsrtp 的 replay 窗口，而 RTP 序号因随后 SendRaw 失败不递增，
            // 重试同一序号时 protect 报 replay_fail(err=9)，序号永久卡死。
            // 连接未建立/已断开时 nominated_pair_ 为空，这里直接拒发，
            // 等 pair 就绪后由 RtpSender 以原序号干净重试。
            can_send = nominated_pair_ != nullptr &&
                       nominated_pair_->local_transport != nullptr;
        }
        // SRTP 未就绪或暂无发送路径：返回 false，发送方视为失败（不入重传缓存）。
        if (srtp == nullptr || !can_send) return false;
        // 边界加密：常规 MTU 包直接用栈缓冲原地加密，消除每包一次堆分配。
        constexpr std::uint32_t kStackWireCap = 2048;
        std::array<std::uint8_t, kStackWireCap> stack_wire;
        std::vector<std::uint8_t> heap_wire;
        std::uint8_t* wire_ptr = nullptr;
        if (len + kSrtpTailReserve <= kStackWireCap) {
            std::memcpy(stack_wire.data(), data, len);
            wire_ptr = stack_wire.data();
        } else {
            heap_wire.resize(len + kSrtpTailReserve);
            std::memcpy(heap_wire.data(), data, len);
            wire_ptr = heap_wire.data();
        }
        std::int32_t out_len = static_cast<std::int32_t>(len);
        const bool ok = (len >= 2 && IsRtcpPayloadType(data[1]))
            ? srtp->EncryptRtcpPacket(wire_ptr, &out_len)
            : srtp->EncryptRtpPacket(wire_ptr, &out_len);
        if (!ok) return false;
        return SendRaw(wire_ptr, static_cast<std::uint32_t>(out_len));
    }
    return false;  // 未知流量不发送
}

void IceAgent::SetOnDataReceived(OnDataReceivedFn fn) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    on_data_ = std::move(fn);
}
void IceAgent::SetOnStateChange(OnStateChangeFn fn) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    on_state_ = std::move(fn);
}
void IceAgent::SetOnLocalCandidate(OnLocalCandidateFn fn) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    on_local_cand_ = std::move(fn);
}

void IceAgent::Close() {
    // 先失效 DNS 存活令牌：持令牌锁置位，保证正在使用 this 的回调完整执行
    // 完毕后才能继续关闭，此后到达的异步解析结果直接丢弃。
    {
        std::lock_guard<std::mutex> lk(alive_->mu);
        alive_->alive = false;
    }
    // DTLS 先关（close_notify 需经 nominated pair 发出），再停 socket/loop。
    if (dtls_ != nullptr) {
        dtls_->Shutdown();
    }
    if (loop_ != nullptr && loop_->IsInitialized()) {
        loop_->RunInLoopAndWait([this]() {
            check_timer_.Cancel();
            keep_alive_timer_.Cancel();
            keep_alive_started_ = false;
            application_data_confirmed_ = false;
        });
    }
    // Close 会同步派发到 IO 线程。不能持有 mu_ 等待它完成：正在运行的 UDP
    // 回调也可能进入 HandlePacket() 并等待同一把锁，造成关闭死锁。
    std::vector<UdpTransport*> transports;
    {
        std::lock_guard<std::recursive_mutex> g(mu_);
        transports.reserve(local_sockets_.size());
        for (const auto& ls : local_sockets_) {
            if (ls->transport != nullptr) transports.push_back(ls->transport.get());
        }
    }
    for (auto* transport : transports) {
        transport->Close();
    }
    {
        std::lock_guard<std::recursive_mutex> g(mu_);
        local_sockets_.clear();
    }
    if (loop_ != nullptr) {
        loop_->Stop();
    }
    TransitionTo(IceAgentState::kClosed);
}

IceAgentState IceAgent::State() const {
    return state_.load();
}

// ---- 状态机 ------------------------------------------------------------

void IceAgent::TransitionTo(IceAgentState new_state) {
    const auto from = state_.load();
    if (from == new_state) return;
    if (!IceAgentStateCanTransition(from, new_state)) {
        XRTC_LOGW("ice: illegal transition %s -> %s",
                  IceAgentStateName(from), IceAgentStateName(new_state));
        return;
    }
    state_.store(new_state);
    XRTC_LOGI("ice: state %s -> %s",
              IceAgentStateName(from), IceAgentStateName(new_state));
    if (new_state == IceAgentState::kDisconnected) {
        disconnected_at_ = Now();
    }

    OnStateChangeFn cb;
    {
        std::lock_guard<std::recursive_mutex> g(mu_);
        if (new_state == IceAgentState::kFailed) {
            keep_alive_timer_.Cancel();
            keep_alive_started_ = false;
        } else if (new_state == IceAgentState::kConnected) {
            if (is_controlling_) {
                NominateBestPair();
            } else if (nominated_pair_ == nullptr) {
                nominated_pair_ = SelectHighestPrioritySucceeded();
            }
            StartKeepAlive();
        } else if (new_state == IceAgentState::kReady) {
            // 无论 controlling 还是 controlled，进入 Ready 后冻结其余非提名 pair，
            // 停止对不可达远端候选/STUN 服务器的后台 50ms 持续探测。
            for (auto& p : pairs_) {
                if (p.get() != nominated_pair_ &&
                    p->state != IceCandidatePairState::kFailed) {
                    p->state = IceCandidatePairState::kFrozen;
                }
            }
        }
        cb = on_state_;
    }
    if (cb) cb(new_state);
    // ICE 连通后启动 DTLS（远端指纹未就绪时等 SetRemoteDtlsParameters 补触发）。
    if (new_state == IceAgentState::kConnected ||
        new_state == IceAgentState::kNominating ||
        new_state == IceAgentState::kReady) {
        TryStartDtls();
    }
}

void IceAgent::StepStateMachine() {
    const auto now = Now();
    const auto cur = state_.load();
    switch (cur) {
        case IceAgentState::kCheckConnection: {
            std::lock_guard<std::recursive_mutex> g(mu_);
            for (auto& p : pairs_) {
                // srflx 探测成功只代表 STUN 服务器可达，不代表对端连通，
                // 不能据此进入 Connected（否则 NominateBestPair 选不到
                // 真实 pair，静默返回后无人再发起提名，直至提名超时）。
                if (!p->srflx_probe &&
                    p->state == IceCandidatePairState::kSucceeded) {
                    TransitionTo(IceAgentState::kConnected);
                    break;
                }
            }
            if (state_.load() == IceAgentState::kCheckConnection &&
                now - check_start_at_ > kIceConnectivityTimeout) {
                XRTC_LOGE("ice: connectivity check timeout");
                TransitionTo(IceAgentState::kFailed);
            }
            break;
        }
        case IceAgentState::kConnected: {
            TransitionTo(IceAgentState::kNominating);
            break;
        }
        case IceAgentState::kNominating: {
            std::lock_guard<std::recursive_mutex> g(mu_);
            if (nominated_pair_ != nullptr &&
                nominated_pair_->nominated &&
                nominated_pair_->state == IceCandidatePairState::kSucceeded &&
                nominated_pair_->last_succeeded_at >= check_start_at_) {
                TransitionTo(IceAgentState::kReady);
                StartKeepAlive();
            } else if (now - check_start_at_ > kIceNominationTimeout) {
                XRTC_LOGE("ice: nomination timeout");
                TransitionTo(IceAgentState::kFailed);
            } else if (is_controlling_) {
                // 提名自愈：进入 Nominating 时可能尚无真实 succeeded pair
                // （NominateBestPair 静默返回），或 USE-CANDIDATE 请求/响应
                // 丢包——两者都无重传路径，只能等超时。这里周期补齐。
                if (nominated_pair_ != nullptr &&
                    nominated_pair_->state == IceCandidatePairState::kFailed) {
                    nominated_pair_ = nullptr;
                }
                if (nominated_pair_ == nullptr) {
                    NominateBestPair();
                } else if (!nominated_pair_->nominated &&
                           nominated_pair_->state ==
                               IceCandidatePairState::kSucceeded &&
                           now - nominated_pair_->last_request_at >=
                               kIceNominationRetransmitInterval) {
                    SendBindingRequest(nominated_pair_,
                                       /*with_use_candidate=*/true);
                }
            }
            break;
        }
        case IceAgentState::kReady: {
            // 连通后静默 15s（无任何入站包）降级为 kDisconnected：仍继续发送
            // STUN 心跳，对端恢复后可自愈。
            if (last_data_at_.time_since_epoch().count() != 0 &&
                now - last_data_at_ > kIceDisconnectGrace) {
                TransitionTo(IceAgentState::kDisconnected);
            }
            break;
        }
        case IceAgentState::kDisconnected: {
            // 收到任何入站包（心跳 / DTLS / 媒体）即自愈回 kReady。
            if (last_data_at_ > disconnected_at_) {
                TransitionTo(IceAgentState::kReady);
            } else if (now - disconnected_at_ > kIceDisconnectFailGrace) {
                // 再静默 15s（合计 30s）仍无数据，判定彻底死亡，进入终态 kFailed；
                // 上层监听 kFailed 后重建整个 PeerConnection（需重新交换 SDP）。
                XRTC_LOGE("ice: disconnected timeout, transition to failed");
                TransitionTo(IceAgentState::kFailed);
            }
            break;
        }
        default:
            break;
    }
}

// ---- 候选 / 候选对 ------------------------------------------------------

void IceAgent::GatherHostCandidates() {
    auto local_ips = EnumerateLocalIPv4Addresses();
    auto v6_ips = EnumerateLocalIPv6Addresses();
    local_ips.insert(local_ips.end(), v6_ips.begin(), v6_ips.end());
    if (local_ips.empty()) {
        XRTC_LOGW("ice: no local IPv4/IPv6 addresses found");
        return;
    }

    OnLocalCandidateFn cb;
    {
        std::lock_guard<std::recursive_mutex> g(mu_);
        cb = on_local_cand_;
    }

    // v4/v6 各自维护共享端口：跨协议族的 socket 无法共用同一端口绑定。
    std::uint16_t shared_port_v4 = 0;
    std::uint16_t shared_port_v6 = 0;
    for (const auto& ip : local_ips) {
        std::uint16_t& shared_port = ip.IsIPv4() ? shared_port_v4 : shared_port_v6;
        auto host = std::make_unique<LocalHostSocket>();
        SocketAddress bind_addr = ip;
        bind_addr.port = shared_port;

        host->transport = std::make_unique<UdpTransport>();
        const bool reuse = (shared_port != 0);
        if (!host->transport->Bind(loop_.get(), bind_addr, reuse)) {
            XRTC_LOGW("ice: bind host socket failed for %s",
                      IpAddressToString(ip).c_str());
            continue;
        }
        if (shared_port == 0) {
            shared_port = host->transport->LocalAddress().port;
        }

        host->candidate.type = IceCandidateType::kHost;
        host->candidate.address = host->transport->LocalAddress();
        host->candidate.base_address = host->candidate.address;
        host->candidate.component = 1;
        host->candidate.generation = generation_.load();
        host->candidate.priority = IceComputePriority(
            IceCandidateType::kHost, kIceLocalPreference, host->candidate.component);
        host->candidate.foundation = IceComputeFoundation(
            IceCandidateType::kHost, host->candidate.address);

        UdpTransport* transport_ptr = host->transport.get();
        host->transport->SetOnPacket(
            [this, transport_ptr](const std::uint8_t* data, std::uint32_t len,
                                  const SocketAddress& from) {
                HandlePacket(transport_ptr, data, len, from);
            });

        const IceCandidateInfo cand = host->candidate;
        {
            std::lock_guard<std::recursive_mutex> g(mu_);
            local_sockets_.push_back(std::move(host));
            local_candidates_.push_back(cand);
        }
        XRTC_LOGI("ice: host candidate %s:%u on dedicated socket",
                  IpAddressToString(cand.address).c_str(), cand.address.port);
        if (cb) cb(cand);
    }
}

void IceAgent::GatherSrflxCandidates() {
    struct HostEntry {
        IceCandidateInfo candidate;
        UdpTransport* transport = nullptr;
    };
    std::vector<HostEntry> hosts;
    std::vector<SocketAddress> servers;
    {
        std::lock_guard<std::recursive_mutex> g(mu_);
        for (const auto& ls : local_sockets_) {
            if (ls->transport != nullptr) {
                hosts.push_back(HostEntry{ls->candidate, ls->transport.get()});
            }
        }
        servers = stun_servers_;
    }
    if (servers.empty() || hosts.empty()) return;

    for (const auto& host : hosts) {
        for (const auto& server : servers) {
            if (host.candidate.address.family != server.family) {
                continue;
            }
            {
                std::lock_guard<std::recursive_mutex> g(mu_);
                bool already_probed = false;
                for (const auto& existing : pairs_) {
                    if (existing->srflx_probe &&
                        existing->local_transport == host.transport &&
                        IceSocketAddressEquals(existing->remote.address, server)) {
                        already_probed = true;
                        break;
                    }
                }
                if (already_probed) continue;
            }
            auto msg = StunMessage::Create(StunMessageType::kBindingRequest, nullptr);
            auto wire = SerializeStunToVector(*msg, nullptr, 0, /*mi=*/false);
            if (wire.empty()) {
                continue;
            }
            auto probe = std::make_unique<IceCandidatePair>();
            probe->local = host.candidate;
            probe->local_transport = host.transport;
            probe->generation = host.candidate.generation;
            probe->remote.type = IceCandidateType::kSrflx;
            probe->remote.address = server;
            probe->remote.priority = IceComputePriority(IceCandidateType::kSrflx,
                                                        kIceLocalPreference, 1);
            probe->remote.component = 1;
            probe->priority = IceComputePairPriority(host.candidate.priority,
                                                     probe->remote.priority);
            probe->state = IceCandidatePairState::kInProgress;
            probe->last_tid = msg->TransactionId();
            probe->tid_valid = true;
            probe->srflx_probe = true;
            probe->srflx_probe_retries = 1;
            probe->last_request_at = Now();
            {
                std::lock_guard<std::recursive_mutex> g(mu_);
                pairs_.push_back(std::move(probe));
            }
            host.transport->SendTo(wire.data(),
                                   static_cast<std::uint32_t>(wire.size()),
                                   server);
        }
    }
}

void IceAgent::EnsurePair(const IceCandidateInfo& remote) {
    if (local_candidates_.empty()) {
        for (const auto& ls : local_sockets_) {
            local_candidates_.push_back(ls->candidate);
        }
    }
    const std::uint32_t current_gen = generation_.load();
    for (const auto& l : local_candidates_) {
        if (l.address.family != remote.address.family) {
            continue;
        }
        UdpTransport* transport = FindTransportForLocal(l.address);
        if (transport == nullptr && l.base_address.port != 0) {
            transport = FindTransportForLocal(l.base_address);
        }
        if (transport == nullptr) {
            continue;
        }
        bool exists = false;
        for (const auto& existing : pairs_) {
            if (!existing->srflx_probe &&
                existing->generation == current_gen &&
                existing->local_transport == transport &&
                IceSocketAddressEquals(existing->remote.address, remote.address)) {
                exists = true;
                break;
            }
        }
        if (exists) continue;
        auto p = std::make_unique<IceCandidatePair>();
        p->local  = l;
        p->remote = remote;
        p->generation = current_gen;
        p->priority = IceComputePairPriority(l.priority, remote.priority);
        p->state    = IceCandidatePairState::kWaiting;
        p->local_transport = transport;
        pairs_.push_back(std::move(p));
    }
    std::sort(pairs_.begin(), pairs_.end(),
              [](const std::unique_ptr<IceCandidatePair>& a,
                 const std::unique_ptr<IceCandidatePair>& b) {
                  return a->priority > b->priority;
              });
}

UdpTransport* IceAgent::FindTransportForLocal(const SocketAddress& local_addr) {
    for (const auto& ls : local_sockets_) {
        if (ls->transport == nullptr) continue;
        if (IceSocketAddressEquals(ls->transport->LocalAddress(), local_addr) ||
            IceSocketAddressEquals(ls->candidate.address, local_addr)) {
            return ls->transport.get();
        }
    }
    return nullptr;
}

void IceAgent::AttachLocalTransport(IceCandidatePair* pair) {
    if (pair == nullptr) return;
    pair->local_transport = FindTransportForLocal(pair->local.address);
    if (pair->local_transport == nullptr && pair->local.base_address.port != 0) {
        pair->local_transport = FindTransportForLocal(pair->local.base_address);
    }
}

IceCandidatePair* IceAgent::FindPairByLocalTransportAndRemote(
        UdpTransport* local_transport,
        const SocketAddress& remote) {
    if (local_transport == nullptr) return nullptr;
    for (auto& p : pairs_) {
        if (p->srflx_probe) continue;
        if (p->local_transport != local_transport) continue;
        if (!IceSocketAddressEquals(p->remote.address, remote)) continue;
        return p.get();
    }
    return nullptr;
}

IceCandidatePair* IceAgent::FindPairByRemote(const SocketAddress& remote) {
    IceCandidatePair* fallback = nullptr;
    IceCandidatePair* succeeded = nullptr;
    for (auto& p : pairs_) {
        if (p->srflx_probe) continue;
        if (!IceSocketAddressEquals(p->remote.address, remote)) continue;
        if (p->nominated) {
            return p.get();
        }
        if (succeeded == nullptr &&
            p->state == IceCandidatePairState::kSucceeded) {
            succeeded = p.get();
        }
        if (fallback == nullptr) {
            fallback = p.get();
        }
    }
    return succeeded != nullptr ? succeeded : fallback;
}

IceCandidatePair* IceAgent::FindPairByTransactionId(
        const std::uint8_t tid[12]) {
    for (auto& p : pairs_) {
        if (p->tid_valid &&
            std::memcmp(p->last_tid.data(), tid, 12) == 0) {
            return p.get();
        }
    }
    return nullptr;
}

IceCandidatePair* IceAgent::SelectHighestPrioritySucceeded() {
    IceCandidatePair* best = nullptr;
    for (auto& p : pairs_) {
        if (p->srflx_probe) continue;
        if (p->state != IceCandidatePairState::kSucceeded) continue;
        if (best == nullptr || p->priority > best->priority) {
            best = p.get();
        }
    }
    return best;
}

void IceAgent::NominateBestPair() {
    IceCandidatePair* best = nullptr;
    if (application_data_confirmed_ && nominated_pair_ != nullptr &&
        !nominated_pair_->srflx_probe &&
        nominated_pair_->state == IceCandidatePairState::kSucceeded) {
        best = nominated_pair_;
    } else {
        best = SelectHighestPrioritySucceeded();
    }
    if (best == nullptr || best->local_transport == nullptr) return;
    nominated_pair_ = best;
    for (auto& p : pairs_) {
        if (p.get() != best &&
            p->state != IceCandidatePairState::kFailed) {
            p->nominated = false;
            p->state = IceCandidatePairState::kFrozen;
        }
    }
    XRTC_LOGI("ice: nominated pair local=%s:%u remote=%s:%u priority=%llu%s",
              IpAddressToString(best->local.address).c_str(), best->local.address.port,
              IpAddressToString(best->remote.address).c_str(), best->remote.address.port,
              static_cast<unsigned long long>(best->priority),
              application_data_confirmed_ ? " (application-data)" : "");
    SendBindingRequest(best, /*with_use_candidate=*/true);
}

void IceAgent::OnRemoteDataOnSendingPair(UdpTransport* recv_transport,
                                        const SocketAddress& from) {
    if (recv_transport == nullptr) return;

    IceCandidatePair* p = FindPairByLocalTransportAndRemote(recv_transport, from);
    // DTLS/SRTP 不是 ICE connectivity check，不能据此创建、切换或宣布
    // candidate pair 成功。否则一次偶然到达的 DTLS 包会掩盖 STUN/consent
    // 失败，表现为浏览器短暂 connected 后固定超时断开。
    if (p == nullptr || p->srflx_probe ||
        p->state != IceCandidatePairState::kSucceeded) {
        return;
    }

    const bool same_pair =
        nominated_pair_ != nullptr &&
        nominated_pair_->local_transport == recv_transport &&
        IceSocketAddressEquals(nominated_pair_->remote.address, from);
    if (!same_pair) return;

    p->last_succeeded_at = Now();
    application_data_confirmed_ = true;
    StartKeepAlive();
}

void IceAgent::StartKeepAlive() {
    if (keep_alive_started_ || nominated_pair_ == nullptr) {
        return;
    }
    if (loop_ == nullptr || !loop_->IsInitialized()) {
        return;
    }
    keep_alive_started_ = true;
    keep_alive_timer_.Start(loop_.get(), kIceKeepAliveInterval,
                            [this]() { OnKeepAliveTimer(); }, /*periodic=*/true);
}

// ---- 入站包 -------------------------------------------------------------

void IceAgent::HandlePacket(UdpTransport* recv_transport,
                            const std::uint8_t* data,
                            std::uint32_t len,
                            const SocketAddress& from) {
    if (recv_transport == nullptr || data == nullptr || len == 0) return;
    last_data_at_ = Now();

    if (IsStunPacket(data, len)) {
        HandleStunPacket(recv_transport, data, len, from);
        return;
    }

    // RFC 5764 边界分流：DTLS 内部消化（握手 + SCTP 应用数据）；
    // RTP/RTCP 在边界解密后，明文经 on_data_ 上抛。
    const std::uint8_t b0 = data[0];
    if (IsDtlsPacket(b0)) {
        HandleDtlsPacket(recv_transport, data, len, from);
        return;
    }
    if (IsRtpOrRtcpPacket(b0)) {
        HandleMediaPacket(recv_transport, data, len, from);
        return;
    }
}

void IceAgent::HandleDtlsPacket(UdpTransport* recv_transport,
                                const std::uint8_t* data,
                                std::uint32_t len,
                                const SocketAddress& from) {
    {
        std::lock_guard<std::recursive_mutex> g(mu_);
        OnRemoteDataOnSendingPair(recv_transport, from);
        if (!dtls_ready_) {
            // DTLS 尚未启动（远端指纹未到/ICE 未连通）：缓存乱序早到的包。
            if (pending_dtls_packets_.size() < kMaxPendingDtlsPackets) {
                pending_dtls_packets_.push_back(PendingDtlsPacket{
                    std::vector<std::uint8_t>(data, data + len)});
            }
            return;
        }
    }
    std::vector<std::uint8_t> buf(data, data + len);
    std::int32_t n = static_cast<std::int32_t>(len);
    if (dtls_ != nullptr && dtls_->ProcessPacket(buf.data(), &n) && n > 0) {
        OnSctpDataFn cb;
        {
            std::lock_guard<std::recursive_mutex> g(mu_);
            cb = on_sctp_data_;
        }
        if (cb) cb(buf.data(), static_cast<std::uint32_t>(n));
    }
}

void IceAgent::HandleMediaPacket(UdpTransport* recv_transport,
                                 const std::uint8_t* data,
                                 std::uint32_t len,
                                 const SocketAddress& from) {
    SrtpSession* srtp = nullptr;
    OnDataReceivedFn cb;
    {
        std::lock_guard<std::recursive_mutex> g(mu_);
        OnRemoteDataOnSendingPair(recv_transport, from);
        srtp = srtp_.get();
        cb = on_data_;
    }
    if (srtp == nullptr || cb == nullptr) {
        // DTLS 连通前的明文媒体 / SRTP 未就绪窗口：丢弃并限频告警。
        static std::atomic<std::uint32_t> drop_logs{0};
        if (drop_logs.fetch_add(1) < 4) {
            XRTC_LOGW("ice: drop media packet before SRTP ready (%u bytes)", len);
        }
        return;
    }
    // 边界解密：每个包只能交给 libsrtp 解密一次（其内部维护 replay
    // window），因此先按第二字节 PT 区分 SRTCP/SRTP，再解密一次。
    std::vector<std::uint8_t> plain(data, data + len);
    std::int32_t out_len = static_cast<std::int32_t>(len);
    const bool ok = (len >= 2 && IsRtcpPayloadType(data[1]))
        ? srtp->DecryptSrtcpPacket(plain.data(), &out_len)
        : srtp->DecryptSrtpPacket(plain.data(), &out_len);
    if (!ok || out_len <= 0) return;
    cb(plain.data(), static_cast<std::uint32_t>(out_len), from);
}

bool IceAgent::IsStunPacket(const std::uint8_t* data,
                            std::uint32_t len) const {
    if (data == nullptr || len < 8) return false;
    const std::uint32_t magic = ReadU32Be(data + 4);
    return magic == kStunMagicCookie;
}

void IceAgent::HandleStunPacket(UdpTransport* recv_transport,
                                const std::uint8_t* data,
                                std::uint32_t len,
                                const SocketAddress& from) {
    if (len < 2) return;
    const std::uint16_t msg_type = ReadU16Be(data);
    switch (static_cast<StunMessageType>(msg_type)) {
        case StunMessageType::kBindingRequest:
            OnStunBindingRequest(recv_transport, data, len, from);
            break;
        case StunMessageType::kBindingResponseSuccess:
            OnStunBindingSuccess(recv_transport, data, len, from);
            break;
        case StunMessageType::kBindingResponseError:
            OnStunBindingError(recv_transport, data, len, from);
            break;
        default:
            break;
    }
}

void IceAgent::OnStunBindingRequest(UdpTransport* recv_transport,
                                    const std::uint8_t* data,
                                    std::uint32_t len,
                                    const SocketAddress& from) {
    auto msg = DeserializeStunRequest(data, len);
    if (msg == nullptr) {
        XRTC_LOGW("ice: stun binding request deserialize/MI failed from %s:%u",
                  IpAddressToString(from).c_str(), from.port);
        return;
    }

    static std::atomic<std::uint32_t> stun_req_logs{0};
    if (stun_req_logs.fetch_add(1) < 16) {
        XRTC_LOGI("ice: stun binding request from %s:%u (consent/check)",
                  IpAddressToString(from).c_str(), from.port);
    }

    // 角色冲突裁决优先：冲突时回 487，不再继续处理。
    if (HandleRoleConflict(*msg, recv_transport, from)) {
        return;
    }

    std::uint32_t remote_priority = IceComputePriority(IceCandidateType::kPrflx,
                                                       kIceLocalPreference, 1);
    if (const auto* priority_attr = msg->GetAttribute(StunAttributeType::kPriority)) {
        if (std::holds_alternative<StunAttrPriority>(priority_attr->value)) {
            remote_priority = std::get<StunAttrPriority>(priority_attr->value).priority;
        }
    }
    LearnPeerReflexiveCandidate(recv_transport, from, remote_priority);

    const bool has_use_candidate =
        msg->GetAttribute(StunAttributeType::kUseCandidate) != nullptr;
    HandleUseCandidateNomination(recv_transport, from, has_use_candidate);

    SendStunBindingSuccess(recv_transport, *msg, from);
}

std::unique_ptr<StunMessage> IceAgent::DeserializeStunRequest(
        const std::uint8_t* data, std::uint32_t len) {
    std::string local_pwd;
    std::string remote_pwd;
    {
        std::lock_guard<std::recursive_mutex> g(mu_);
        local_pwd = local_pwd_;
        remote_pwd = remote_pwd_;
    }
    auto try_deserialize = [&](const std::string& pwd) -> std::unique_ptr<StunMessage> {
        if (pwd.empty()) {
            return StunMessage::Deserialize(data, len, nullptr, 0);
        }
        std::vector<std::uint8_t> pwd_bytes(pwd.begin(), pwd.end());
        return StunMessage::Deserialize(
            data, len, pwd_bytes.data(),
            static_cast<std::uint32_t>(pwd_bytes.size()));
    };

    // 单代际连接：直接用本地 pwd 做 MESSAGE-INTEGRITY 校验；失败时再尝试
    // 远端 pwd（兼容对端以自身凭据构造请求的场景）。
    auto msg = try_deserialize(local_pwd);
    if (msg == nullptr && !remote_pwd.empty()) {
        msg = try_deserialize(remote_pwd);
    }
    return msg;
}

bool IceAgent::HandleRoleConflict(const StunMessage& msg,
                                  UdpTransport* recv_transport,
                                  const SocketAddress& from) {
    // RFC 8445 §7.3.1.1 role-conflict：请求携带与本端相同的角色属性时按
    // tie-breaker 裁决——较大者保留角色并回 487，较小者切换角色后按新角色
    // 继续处理该请求。
    std::uint64_t peer_tie_breaker = 0;
    bool peer_controlling = false;
    bool peer_controlled = false;
    if (const auto* a = msg.GetAttribute(StunAttributeType::kIceControlling)) {
        if (std::holds_alternative<StunAttrIceControl>(a->value)) {
            peer_controlling = true;
            peer_tie_breaker = std::get<StunAttrIceControl>(a->value).tie_breaker;
        }
    }
    if (const auto* a = msg.GetAttribute(StunAttributeType::kIceControlled)) {
        if (std::holds_alternative<StunAttrIceControl>(a->value)) {
            peer_controlled = true;
            peer_tie_breaker = std::get<StunAttrIceControl>(a->value).tie_breaker;
        }
    }

    bool send_role_conflict = false;
    bool current_controlling = true;
    {
        std::lock_guard<std::recursive_mutex> g(mu_);
        if (is_controlling_ && peer_controlling) {
            if (tie_breaker_ >= peer_tie_breaker) {
                send_role_conflict = true;  // 保留 controlling，回 487
            } else {
                SwitchRole(/*controlling=*/false);
            }
        } else if (!is_controlling_ && peer_controlled) {
            if (tie_breaker_ >= peer_tie_breaker) {
                SwitchRole(/*controlling=*/true);
            } else {
                send_role_conflict = true;  // 保留 controlled，回 487
            }
        }
        current_controlling = is_controlling_;
    }
    if (!send_role_conflict) {
        return false;
    }

    auto err = StunMessage::Create(StunMessageType::kBindingResponseError,
                                   msg.TransactionId().data());
    err->AddErrorCode(kStunErrorRoleConflict, "Role Conflict");
    // 响应 MI 必须用请求所匹配代际的本地 pwd，对端才能校验通过。
    std::vector<std::uint8_t> pwd_bytes(
        local_pwd_.begin(), local_pwd_.end());
    auto wire = SerializeStunToVector(
            *err,
            pwd_bytes.empty() ? nullptr : pwd_bytes.data(),
            static_cast<std::uint32_t>(pwd_bytes.size()),
            /*mi=*/!pwd_bytes.empty());
    if (!wire.empty()) {
        recv_transport->SendTo(wire.data(),
                               static_cast<std::uint32_t>(wire.size()), from);
    }
    XRTC_LOGW("ice: 487 role conflict to %s:%u (keep %s, tie-breaker %llu)",
              IpAddressToString(from).c_str(), from.port,
              current_controlling ? "controlling" : "controlled",
              static_cast<unsigned long long>(tie_breaker_));
    return true;
}

void IceAgent::LearnPeerReflexiveCandidate(UdpTransport* recv_transport,
                                           const SocketAddress& from,
                                           std::uint32_t remote_priority) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    // 仅当请求来自当前本地 socket 时才学习 prflx 候选并建立 pair；
    // 否则只回 STUN 响应（对端可据此确认可达性）。
    const bool transport_is_current =
        FindTransportForLocal(recv_transport->LocalAddress()) != nullptr;
    if (transport_is_current &&
        FindPairByLocalTransportAndRemote(recv_transport, from) == nullptr) {
        IceCandidateInfo prflx;
        prflx.type = IceCandidateType::kPrflx;
        prflx.address = from;
        prflx.component = 1;
        prflx.generation = generation_.load();
        prflx.priority = remote_priority;
        prflx.foundation = IceComputeFoundation(IceCandidateType::kPrflx, from);
        remote_candidates_.push_back(prflx);
        EnsurePair(prflx);
    }
}

void IceAgent::HandleUseCandidateNomination(UdpTransport* recv_transport,
                                            const SocketAddress& from,
                                            bool has_use_candidate) {
    // USE-CANDIDATE 仅 controlled 方才接受；角色冲突裁决后重读角色。
    std::lock_guard<std::recursive_mutex> g(mu_);
    if (!is_controlling_ && has_use_candidate) {
        auto* p = FindPairByLocalTransportAndRemote(recv_transport, from);
        if (p != nullptr) {
            p->state = IceCandidatePairState::kSucceeded;
            p->nominated = true;
            p->last_succeeded_at = Now();
            nominated_pair_ = p;
        }
    }
}

void IceAgent::SendStunBindingSuccess(UdpTransport* recv_transport,
                                      const StunMessage& req,
                                      const SocketAddress& from) {
    auto resp = StunMessage::Create(StunMessageType::kBindingResponseSuccess,
                                    req.TransactionId().data());
    StunIpAddress xor_addr;
    xor_addr.family = (from.family == IpFamily::kIPv4) ? StunIpFamily::kIPv4
                                                       : StunIpFamily::kIPv6;
    xor_addr.port = from.port;
    xor_addr.address = from.addr;
    resp->AddAddress(StunAttributeType::kXorMappedAddress, xor_addr);

    std::vector<std::uint8_t> resp_pwd_bytes(
        local_pwd_.begin(), local_pwd_.end());
    auto wire = SerializeStunToVector(
            *resp,
            resp_pwd_bytes.empty() ? nullptr : resp_pwd_bytes.data(),
            static_cast<std::uint32_t>(resp_pwd_bytes.size()),
            /*mi=*/!resp_pwd_bytes.empty());
    if (wire.empty()) {
        XRTC_LOGW("ice: stun binding response serialize failed");
        return;
    }
    if (!recv_transport->SendTo(wire.data(),
                                static_cast<std::uint32_t>(wire.size()), from)) {
        XRTC_LOGW("ice: stun binding response send failed to %s:%u",
                  IpAddressToString(from).c_str(), from.port);
        return;
    }

    {
        std::lock_guard<std::recursive_mutex> g(mu_);
        auto* p = FindPairByLocalTransportAndRemote(recv_transport, from);
        if (p != nullptr &&
            std::find(triggered_checks_.begin(), triggered_checks_.end(), p) ==
                triggered_checks_.end()) {
            triggered_checks_.push_back(p);
        }
    }
}

void IceAgent::OnStunBindingSuccess(UdpTransport* recv_transport,
                                    const std::uint8_t* data,
                                    std::uint32_t len,
                                    const SocketAddress& from) {
    // srflx 探测响应对端是 STUN 服务器（无 MESSAGE-INTEGRITY），先尝试该路径。
    if (HandleSrflxProbeResponse(data, len)) {
        return;
    }
    auto msg = DeserializeStunResponse(data, len);
    if (msg == nullptr) {
        XRTC_LOGW("ice: stun success deserialize/MI failed");
        return;
    }

    std::lock_guard<std::recursive_mutex> g(mu_);
    IceCandidatePair* p = FindPairByTransactionId(msg->TransactionId().data());
    const bool transaction_matches = p != nullptr;
    if (p == nullptr) {
        p = FindPairByLocalTransportAndRemote(recv_transport, from);
        if (p == nullptr) {
            return;
        }
    }
    LearnLocalPrflxFromMappedAddress(p, recv_transport, *msg);
    const bool nomination_succeeded =
        transaction_matches && is_controlling_ &&
        p->last_request_use_candidate;
    p->state = IceCandidatePairState::kSucceeded;
    if (nomination_succeeded) {
        p->nominated = true;
        nominated_pair_ = p;
    }
    p->last_succeeded_at = Now();
    if (transaction_matches) {
        p->tid_valid = false;
        p->last_request_use_candidate = false;
    }
}

std::unique_ptr<StunMessage> IceAgent::DeserializeStunResponse(
        const std::uint8_t* data, std::uint32_t len) {
    // 响应用远端 pwd 校验 MESSAGE-INTEGRITY。
    std::string remote_pwd;
    {
        std::lock_guard<std::recursive_mutex> g(mu_);
        remote_pwd = remote_pwd_;
    }
    std::vector<std::uint8_t> pwd_bytes(remote_pwd.begin(), remote_pwd.end());
    return StunMessage::Deserialize(
        data, len,
        pwd_bytes.empty() ? nullptr : pwd_bytes.data(),
        static_cast<std::uint32_t>(pwd_bytes.size()));
}

bool IceAgent::HandleSrflxProbeResponse(const std::uint8_t* data,
                                        std::uint32_t len) {
    auto msg = StunMessage::Deserialize(data, len, nullptr, 0);
    if (msg == nullptr) return false;

    OnLocalCandidateFn cb;
    IceCandidateInfo srflx_to_notify;
    bool should_notify = false;
    {
        std::lock_guard<std::recursive_mutex> g(mu_);
        IceCandidatePair* p = FindPairByTransactionId(msg->TransactionId().data());
        if (p == nullptr || !p->srflx_probe) {
            return false;
        }
        const auto* attr = msg->GetAttribute(StunAttributeType::kXorMappedAddress);
        if (attr == nullptr) {
            attr = msg->GetAttribute(StunAttributeType::kMappedAddress);
        }
        if (attr != nullptr && std::holds_alternative<StunAttrAddress>(attr->value)) {
            const auto& stun_addr = std::get<StunAttrAddress>(attr->value).addr;
            IceCandidateInfo srflx = p->local;
            srflx.type = IceCandidateType::kSrflx;
            srflx.base_address = p->local.base_address.port != 0
                ? p->local.base_address
                : p->local.address;
            srflx.priority = IceComputePriority(IceCandidateType::kSrflx,
                                                kIceLocalPreference, srflx.component);
            srflx.foundation = IceComputeFoundation(IceCandidateType::kSrflx,
                                                    srflx.base_address);
            srflx.address.family = (stun_addr.family == StunIpFamily::kIPv4)
                                       ? IpFamily::kIPv4
                                       : IpFamily::kIPv6;
            srflx.address.port = stun_addr.port;
            srflx.address.addr = stun_addr.address;
            bool duplicate = false;
            for (const auto& existing : local_candidates_) {
                if (IceSocketAddressEquals(existing.address, srflx.address)) {
                    duplicate = true;
                    break;
                }
            }
            p->state = IceCandidatePairState::kSucceeded;
            p->tid_valid = false;
            if (!duplicate) {
                local_candidates_.push_back(srflx);
                for (const auto& remote : remote_candidates_) {
                    EnsurePair(remote);
                }
                cb = on_local_cand_;
                srflx_to_notify = srflx;
                should_notify = static_cast<bool>(cb);
            }
        }
    }
    if (should_notify) {
        cb(srflx_to_notify);
    }
    return true;
}

void IceAgent::LearnLocalPrflxFromMappedAddress(IceCandidatePair* p,
                                                UdpTransport* recv_transport,
                                                const StunMessage& msg) {
    // 调用方须持 mu_。
    const auto* attr = msg.GetAttribute(StunAttributeType::kXorMappedAddress);
    if (attr == nullptr ||
        !std::holds_alternative<StunAttrAddress>(attr->value)) {
        return;
    }
    const auto& stun_addr = std::get<StunAttrAddress>(attr->value).addr;
    SocketAddress mapped;
    mapped.family = (stun_addr.family == StunIpFamily::kIPv4) ? IpFamily::kIPv4 : IpFamily::kIPv6;
    mapped.port = stun_addr.port;
    mapped.addr = stun_addr.address;
    if (IceSocketAddressEquals(mapped, p->local.address)) {
        return;
    }
    IceCandidateInfo prflx = p->local;
    prflx.type = IceCandidateType::kPrflx;
    prflx.base_address = recv_transport != nullptr
        ? recv_transport->LocalAddress()
        : (p->local.base_address.port != 0 ? p->local.base_address : p->local.address);
    prflx.address = mapped;
    prflx.priority = IceComputePriority(IceCandidateType::kPrflx,
                                        kIceLocalPreference, prflx.component);
    prflx.foundation = IceComputeFoundation(IceCandidateType::kPrflx,
                                            prflx.base_address);
    p->local = prflx;
    p->local_transport = recv_transport;
    bool duplicate = false;
    for (const auto& existing : local_candidates_) {
        if (IceSocketAddressEquals(existing.address, prflx.address)) {
            duplicate = true;
            break;
        }
    }
    if (!duplicate) {
        local_candidates_.push_back(prflx);
    }
}

void IceAgent::OnStunBindingError(UdpTransport* /*recv_transport*/,
                                  const std::uint8_t* data,
                                  std::uint32_t len,
                                  const SocketAddress& from) {
    // 错误响应同样带 MESSAGE-INTEGRITY（用远端密码校验）。
    auto msg = DeserializeStunResponse(data, len);
    if (msg == nullptr) return;
    const auto* attr = msg->GetAttribute(StunAttributeType::kErrorCode);
    if (attr == nullptr ||
        !std::holds_alternative<StunAttrErrorCode>(attr->value)) {
        return;
    }
    const auto& ec = std::get<StunAttrErrorCode>(attr->value);

    std::lock_guard<std::recursive_mutex> g(mu_);
    auto* p = FindPairByTransactionId(msg->TransactionId().data());
    if (p == nullptr || p->srflx_probe) {
        return;
    }
    if (ec.code != kStunErrorRoleConflict) {
        XRTC_LOGW("ice: stun error %u (%s) from %s:%u",
                  ec.code, ec.phrase.c_str(),
                  IpAddressToString(from).c_str(), from.port);
        p->tid_valid = false;
        p->state = IceCandidatePairState::kFailed;
        return;
    }
    // RFC 8445 §7.2.5.1：487 要求切到与所发请求相反的角色（以发送时记录的
    // 角色为准——角色可能在请求发出后已因对端请求切换过，不能读现值）。
    XRTC_LOGW("ice: 487 role conflict from %s:%u; sent as %s",
              IpAddressToString(from).c_str(), from.port,
              p->last_request_controlling ? "controlling" : "controlled");
    p->tid_valid = false;
    p->last_request_use_candidate = false;
    SwitchRole(!p->last_request_controlling);
    // 上行已将该 pair 的事务作废；此处恒需以新角色属性重发检查。
    // （SwitchRole 触发的提名只可能命中 kSucceeded 且未提名的 pair，而该
    // pair 携未完成事务时必为 kInProgress 或已被提名，不可能被重新选中。）
    SendBindingRequest(p, /*with_use_candidate=*/false);
    p->state = IceCandidatePairState::kInProgress;
}

void IceAgent::SwitchRole(bool controlling) {
    // 调用方须持 mu_。
    if (is_controlling_ == controlling) return;
    is_controlling_ = controlling;
    XRTC_LOGW("ice: role conflict resolved; switch to %s (tie-breaker %llu)",
              controlling ? "controlling" : "controlled",
              static_cast<unsigned long long>(tie_breaker_));
    // 切为 controlling 且已连通：按新角色发起提名（controlled 侧等待
    // USE-CANDIDATE，无需动作）。
    if (controlling && nominated_pair_ == nullptr) {
        const auto st = state_.load();
        if (st == IceAgentState::kConnected || st == IceAgentState::kNominating) {
            NominateBestPair();
        }
    }
}

// ---- 周期回调 -----------------------------------------------------------

void IceAgent::OnCheckTimer() {
    StepStateMachine();
    const auto cur_state = state_.load();
    // Ready / Disconnected 阶段仅由 OnKeepAliveTimer 在提名 pair 上维持保活，
    // 不再对其他候选对持续发起 50ms 探测；Failed / Closed 终态直接返回。
    if (cur_state == IceAgentState::kReady ||
        cur_state == IceAgentState::kDisconnected ||
        cur_state == IceAgentState::kFailed ||
        cur_state == IceAgentState::kClosed) {
        return;
    }
    std::lock_guard<std::recursive_mutex> g(mu_);
    if (!triggered_checks_.empty()) {
        auto* p = triggered_checks_.front();
        triggered_checks_.pop_front();
        if (p != nullptr && !p->srflx_probe &&
            p->state != IceCandidatePairState::kFailed &&
            p->state != IceCandidatePairState::kFrozen &&
            !(p->tid_valid && p->last_request_use_candidate)) {
            SendBindingRequest(p, /*with_use_candidate=*/false);
            p->state = IceCandidatePairState::kInProgress;
        }
        return;
    }
    const auto now = Now();
    constexpr std::uint8_t kMaxSrflxProbeRetries = 4;
    constexpr std::chrono::milliseconds kSrflxProbeInterval{250};
    for (auto& p : pairs_) {
        if (p->srflx_probe) {
            // STUN 服务器探测不能发带远端密码 MI 的 ICE 检查包；按 250ms 间隔最多重试 4 次。
            if (p->state == IceCandidatePairState::kInProgress &&
                now - p->last_request_at >= kSrflxProbeInterval) {
                if (p->srflx_probe_retries >= kMaxSrflxProbeRetries ||
                    p->local_transport == nullptr) {
                    p->state = IceCandidatePairState::kFailed;
                    p->tid_valid = false;
                } else {
                    auto msg = StunMessage::Create(StunMessageType::kBindingRequest,
                                                   p->last_tid.data());
                    auto wire = SerializeStunToVector(*msg, nullptr, 0, /*mi=*/false);
                    if (!wire.empty()) {
                        p->local_transport->SendTo(
                            wire.data(), static_cast<std::uint32_t>(wire.size()),
                            p->remote.address);
                    }
                    ++p->srflx_probe_retries;
                    p->last_request_at = now;
                }
            }
            continue;
        }
        if (p->state == IceCandidatePairState::kWaiting ||
            p->state == IceCandidatePairState::kInProgress) {
            SendBindingRequest(p.get(), /*with_use_candidate=*/false);
            p->state = IceCandidatePairState::kInProgress;
        }
    }
}

void IceAgent::OnKeepAliveTimer() {
    std::lock_guard<std::recursive_mutex> g(mu_);
    if (nominated_pair_ == nullptr) return;
    SendBindingIndication(nominated_pair_);
    SendBindingRequest(nominated_pair_, /*with_use_candidate=*/is_controlling_);
}

// ---- STUN 发送 ----------------------------------------------------------

bool IceAgent::SendBindingIndication(IceCandidatePair* pair) {
    if (pair == nullptr || pair->local_transport == nullptr) return false;
    auto msg = StunMessage::Create(StunMessageType::kBindingIndication, nullptr);
    auto wire = SerializeStunToVector(*msg, nullptr, 0, /*mi=*/false);
    if (wire.empty()) return false;
    return pair->local_transport->SendTo(
            wire.data(), static_cast<std::uint32_t>(wire.size()),
            pair->remote.address);
}

bool IceAgent::SendBindingRequest(IceCandidatePair* pair,
                                  bool with_use_candidate) {
    if (pair == nullptr || pair->local_transport == nullptr) return false;
    if (remote_pwd_.empty()) return false;

    auto msg = StunMessage::Create(StunMessageType::kBindingRequest, nullptr);
    pair->last_tid = msg->TransactionId();
    pair->tid_valid = true;
    pair->last_request_use_candidate = with_use_candidate && is_controlling_;
    pair->last_request_controlling = is_controlling_;
    pair->last_request_at = Now();

    msg->AddUsername(IceComputeCombinedUserName(remote_ufrag_, local_ufrag_));
    msg->AddPriority(pair->local.priority);
    msg->AddIceControl(is_controlling_ ? StunAttributeType::kIceControlling
                                       : StunAttributeType::kIceControlled,
                       tie_breaker_);
    if (with_use_candidate && is_controlling_) {
        msg->AddFlag(StunAttributeType::kUseCandidate);
    }

    std::vector<std::uint8_t> pwd_bytes(remote_pwd_.begin(), remote_pwd_.end());
    auto wire = SerializeStunToVector(
            *msg, pwd_bytes.data(),
            static_cast<std::uint32_t>(pwd_bytes.size()), /*mi=*/true);
    if (wire.empty()) return false;
    return pair->local_transport->SendTo(
            wire.data(), static_cast<std::uint32_t>(wire.size()),
            pair->remote.address);
}

}  // namespace xrtc
