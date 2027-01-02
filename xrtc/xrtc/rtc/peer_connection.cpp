// PeerConnectionImpl 实现：串起 IceAgent（含 DTLS/SRTP 边界）/ RtpSender /
// RtpReceiver / RtcpHandler / SDP / DataChannelManager。
//
// 媒体模型：WebRTC Unified Plan。
//   - transceivers_（顺序 = m-line 顺序）；offerer 由
//     AddTrack/AddTransceiver 创建，answerer 由 SetRemoteDescription(offer)
//     按远端 m-line 自动创建（direction 为 offer 方向反转，mid 回显）。
//   - RtpSender 引擎在 transceiver 有发送方向时创建（ssrc 即刻分配写入 SDP），
//     绑定 local track；RtpReceiver 引擎在 DTLS 连通后创建，喂给协商时已
//     创建的 remote track。
//   - ontrack 在 SetRemoteDescription 处理期间经用户任务队列逐轨触发。
//   - 支持远端 Offer 追加 m-line 的接收侧重协商；不支持 transceiver.stop()、
//     rollback 和 ICE restart。
//
// 传输约束：仅 UDP + mbedTLS；DTLS 握手在 IceAgent 进入 Connected/Ready 后触发。

#include "rtc/peer_connection.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "net/logger.h"
#include "net/network.h"
#include "net/random_utils.h"
#include "net/task_queue.h"
#include "net/time_utils.h"
#include "net/timer_queue.h"
#include "rtc/cc/gcc_controller.h"
#include "rtc/crypto/dtls_types.h"
#include "rtc/data/data_channel_manager.h"
#include "rtc/ice/ice_agent.h"
#include "rtc/ice/ice_utils.h"
#include "rtc/media_track.h"
#include "rtc/rtcp/rtcp_agent.h"
#include "rtc/rtp/rtp_packet.h"
#include "rtc/rtp/rtp_receiver.h"
#include "rtc/rtp/rtp_sender.h"
#include "rtc/rtc_stats_collector.h"
#include "rtc/sdp/description.h"
#include "rtc/sdp/negotiation.h"
#include "rtc/sdp/sdp_convert.h"
#include "rtc/xrtc_api.h"

namespace xrtc {

PeerConnectionImpl::PeerConnectionImpl()
    : rtc_queue_(std::make_unique<TimerQueue>()),
    user_queue_(std::make_unique<TaskQueue>()) {}

PeerConnectionImpl::~PeerConnectionImpl() {
    PeerConnectionImpl::Close();
}

bool PeerConnectionImpl::Init(const RtcConfiguration& cfg) {
    // 初始化 ICE 通道（DTLS + SRTP）：仅 UDP + mbedTLS。
    if (!InitIceAgent(cfg)) {
        return false;
    }

    // DataChannel 编排（SCTP 懒启动 / DCEP / 消息分发 / 统计）全部下沉到
    // data 模块的 DataChannelManager；注入两个外部队列：rtc_queue_ 跑 SCTP
    // 处理，user_queue_ 串行投递用户回调（DataChannel 均不拥有）。
    data_channels_ = std::make_unique<DataChannelManager>(
        rtc_queue_.get(), user_queue_.get());

    // RTCP 编排：agent 创建、发送通道与全部入站回调（关键帧请求等）装配
    // 下沉到 InitRtcp。
    if (!InitRtcp()) {
        return false;
    }

    // GCC 拥塞控制：会话级 TWCC 序列空间、控制器、全部回调装配（探测、
    // 目标码率、TWCC/RR 注入）以及接收端 TWCC 反馈生成器下沉到 InitGcc。
    if (!InitGcc(cfg)) {
        return false;
    }

    // 启动 ICE IO 线程并开始候选收集；仅收集，不启动 DTLS。
    if (!ice_agent_->Start()) {
        XRTC_LOGE("pc: ice start failed");
        return false;
    }

    // 连接状态：初始化后进入 Connecting 状态，等待 ICE 连通。
    SetConnectionState(PeerConnectionState::kConnecting);

    return true;
}

bool PeerConnectionImpl::InitRtcp() {
    // RTCP 编排（RtcpHandler 回调接线、周期报告、NACK 扫描）全部在
    // rtcp 模块的 RtcpAgent 内部完成；PC 只注入发送通道与上抛回调。
    rtcp_agent_ = std::make_unique<RtcpAgent>();
    if (rtcp_agent_ == nullptr) {
        return false;
    }

    rtcp_agent_->SetPacketSendCallback(
        [this](const std::uint8_t* d, std::uint32_t n) -> bool {
            return ice_agent_ != nullptr && ice_agent_->SendData(d, n);
        });

    // PLI/FIR 关键帧请求：RTCP 层已按 SSRC 计数，这里解析出媒体种类后经
    // 用户任务队列上抛，应用在回调中让编码器下一帧强制 IDR。
    rtcp_agent_->SetOnKeyFrameRequested(
        [this](std::uint32_t media_ssrc) {
            MediaTrackKind kind = MediaTrackKind::kVideo;
            bool matched = false;
            {
                std::lock_guard<std::mutex> lk(state_mu_);
                for (const auto& sender : senders_) {
                    if (sender != nullptr && sender->Ssrc() == media_ssrc) {
                        kind = sender->Kind();
                        matched = true;
                        break;
                    }
                }
            }
            if (!matched) {
                XRTC_LOGW("pc: key frame request for unknown media_ssrc=%u",
                          media_ssrc);
                return;
            }
            OnKeyFrameRequestedCallback cb;
            {
                std::lock_guard<std::mutex> lk(state_mu_);
                cb = on_key_frame_;
            }
            if (cb) {
                PostUserTask([cb, kind, media_ssrc]() { cb(kind, media_ssrc); });
            }
        });
    return true;
}

bool PeerConnectionImpl::InitGcc(const RtcConfiguration& cfg) {
    // GCC 拥塞控制（GoogCC 发送端估计）：原始 TWCC feedback 与远端 RR 统计
    // 经 RtcpAgent 中转注入；目标码率经用户任务队列上抛；探测/padding 委托给
    // 一路媒体 sender（优先视频）复用其 SSRC/PT/序号空间直发，避免 SRTP
    // replay 冲突；发送记录经 sender 的 on_twcc_packet_sent 回流 GCC 闭环。
    twcc_sequence_allocator_ = std::make_shared<TwccSequenceAllocator>();
    GccEngine::Config gcc_cfg;  // 0 = 库默认 30k/300k/10M
    if (cfg.send_bitrate_min_bps > 0) gcc_cfg.min_bitrate_bps = cfg.send_bitrate_min_bps;
    if (cfg.send_bitrate_start_bps > 0) gcc_cfg.initial_bitrate_bps = cfg.send_bitrate_start_bps;
    if (cfg.send_bitrate_max_bps > 0) gcc_cfg.max_bitrate_bps = cfg.send_bitrate_max_bps;
    gcc_controller_ = std::make_unique<GccController>(gcc_cfg);
    if (gcc_controller_ == nullptr) {
        return false;
    }

    gcc_controller_->SetProbeSendCallback(
        [this](std::uint32_t total_bytes) {
            // 优先复用一路视频 sender 的 SSRC/PT/序号空间直发，没有合格
            // 视频时退回音频，避免单独开探测 SSRC 引发 SRTP replay 冲突；
            // 发送记录经该 sender 的 on_twcc_packet_sent 回流 GCC 闭环。
            std::lock_guard<std::mutex> lk(state_mu_);
            RtpSender* audio_fallback = nullptr;
            for (const auto& sender : senders_) {
                if (sender == nullptr || sender->TwccExtId() == 0 ||
                    sender->IsPaused()) continue;
                if (sender->Kind() == MediaTrackKind::kVideo) {
                    return sender->SendProbePadding(total_bytes);
                }
                if (audio_fallback == nullptr) audio_fallback = sender.get();
            }
            return audio_fallback != nullptr &&
                audio_fallback->SendProbePadding(total_bytes);
        });
        
    gcc_controller_->SetOnTargetBitrate(
        [this](std::uint32_t bps) {
            // GCC 总目标 → 分配器（轨间分配 + 视频轨媒体/NACK 拆分 + 滞回，
            // 全部内聚在 BitrateAllocator）→ 逐轨回调上抛；编码器码率之和
            // 回写 GCC desired（ALR/探测调度）。本回调在 Process
            // （TimerQueue）线程触发。
            bitrate_allocator_.OnTargetBitrate(bps);
            if (gcc_controller_ != nullptr) {
                gcc_controller_->SetDesiredBitrate(bitrate_allocator_.DesiredBitrateBps());
            }
            OnTargetBitrateChangeCallback cb;
            {
                std::lock_guard<std::mutex> lk(state_mu_);
                cb = on_target_bitrate_;
            }
            if (cb) {
                PostUserTask([cb = std::move(cb), bps]() { cb(bps); });
            }
        });

    rtcp_agent_->SetOnTwccFeedbackRaw(
        [this](const std::uint8_t* d, std::uint32_t n) {
            if (gcc_controller_ != nullptr) gcc_controller_->OnTwccFeedbackRaw(d, n);
        });
    rtcp_agent_->SetOnReceiverReport(
        [this](const RtcpReceiverReportStats& stats) {
            if (gcc_controller_ != nullptr) gcc_controller_->OnReceiverReport(stats);
            // 丢包/RTT 同时喂给分配器：GCC 估算不变、仅丢包率变化时也触发
            // 轨内重拆（对齐 WebRTC 保护开销随 RR 重算的行为）。
            bitrate_allocator_.OnReceiverReport(
                stats.source_ssrc, stats.fraction_lost / 256.0, stats.rtt_ms);
            if (gcc_controller_ != nullptr) {
                gcc_controller_->SetDesiredBitrate(bitrate_allocator_.DesiredBitrateBps());
            }
        });

    // 接收端 TWCC 反馈：入站到达时刻经各 RtpReceiver 注入，周期生成的
    // feedback 经 ICE 直发给对端 GCC。
    twcc_feedback_generator_.SetSenderSsrc(rtcp_agent_->Handler()->LocalSsrc());
    twcc_feedback_generator_.SetPacketSendCallback(
        [this](const std::uint8_t* d, std::uint32_t n) -> bool {
            return ice_agent_ != nullptr && ice_agent_->SendData(d, n);
        });

    return true;
}

bool PeerConnectionImpl::InitIceAgent(const RtcConfiguration& cfg) {
    // rtc_queue_ 是 PC 级的单条共享定时器线程（每个 TimerQueue 实例自带一条
    // 后台线程 + 唤醒 fd），由 PC 持有并注入给 ICE/DTLS、DataChannel、RTCP
    // 轮询与 GCC 共用；ICE 不自建队列，避免每个子模块各起一条线程导致线程
    // 膨胀，也便于 Close 时在所有模块注销定时器后统一 Shutdown 一次。
    ice_agent_ = std::make_unique<IceAgent>();
    if (!ice_agent_->Init(rtc_queue_.get())) {
        XRTC_LOGE("pc: ice init failed");
        return false;
    }
    // STUN 服务器（URL 解析 + 异步 DNS + srflx 补收集）由 ICE 模块
    // 自包含处理，PC 只转发配置。
    for (const auto& server : cfg.ice_servers) {
        ice_agent_->AddStunServer(server.url);
    }
    ice_agent_->SetOnLocalCandidate(
        [this](const IceCandidateInfo& c) { OnLocalCandidate(c); });
    ice_agent_->SetOnDataReceived(
        [this](const std::uint8_t* d, std::uint32_t n,
            const SocketAddress& from) {
        OnIcePacket(d, n, from);
    });
    ice_agent_->SetOnStateChange(
        [this](IceAgentState s) { OnIceStateChange(s); });
    // DTLS/SRTP 由 ICE 模块自包含：DTLS 状态（kConnected 时 SRTP 已就绪）
    // 与 SCTP 明文（DTLS 应用数据）经回调上抛。
    ice_agent_->SetOnDtlsStateChange(
        [this](DtlsTransportState s) { OnDtlsStateChange(s); });
    ice_agent_->SetOnSctpData(
        [this](const std::uint8_t* d, std::uint32_t n) {
        // data_channels_ 在 Init 的后续步骤创建；SCTP 数据到达时它必然已存在，
        // 这里保留空指针判断以防御异常时序。
        if (data_channels_ != nullptr) {
            data_channels_->OnSctpPacket(d, n);
        }
    });
    return true;
}

void PeerConnectionImpl::Close() {
    if (closed_.exchange(true)) {
        return;
    }
    if (rtc_queue_ != nullptr && rtc_tick_timer_ != 0) {
        rtc_queue_->Cancel(rtc_tick_timer_);
        rtc_tick_timer_ = 0;
    }
    // GCC 的 Process 已随轮询定时器停止（Listener 回调只在该线程触发），
    // 此后仅通知传输断开，不再有任何算法侧回调发出。
    if (gcc_controller_ != nullptr) {
        gcc_controller_->OnTransportDisconnected();
    }
    // 解绑本地轨的发送引擎与 transceiver 码率回调：此后外部持有的
    // track/transceiver 不再回指 PC 内部对象，WriteFrame/SetBitrateConfig 安全无悬空。
    {
        std::vector<std::shared_ptr<RtpTransceiverImpl>> txs;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            txs = transceivers_;
        }
        for (const auto& tx : txs) {
            tx->SetBitrateConfigChangedHandler(nullptr);
            tx->SetSenders({});
            if (auto track = tx->LocalTrackImpl()) {
                track->BindSenders({});
            }
        }
    }
    // DataChannel 关闭（SCTP 断开 + 通道 MarkClosed 通知）由 data 模块自理。
    if (data_channels_ != nullptr) {
        data_channels_->Close();
    }
    // 先停 ICE IO 线程：join 返回后不会再有入站 RTCP/NACK 回调触发重传。
    // 重传为同步发送（无队列/定时器），无后台状态需要清理。
    if (ice_agent_ != nullptr) {
        ice_agent_->Close();
    }
    if (rtc_queue_ != nullptr) {
        rtc_queue_->Shutdown();
    }

    SetConnectionState(PeerConnectionState::kClosed);

    if (user_queue_ != nullptr) {
        user_queue_->Stop();
    }
}

namespace {

// 从 transceiver 的发送引擎组装 simulcast 层列表（rid 缺省按下标生成）；
// 单流（<2 个发送引擎）时返回空表。调用方须持有 state_mu_。
std::vector<SdpSimulcastLayer> MakeSimulcastLayers(
        const std::shared_ptr<RtpTransceiverImpl>& tx) {
    std::vector<SdpSimulcastLayer> layers;
    const auto& senders = tx->Senders();
    if (tx->Kind() != MediaTrackKind::kVideo || senders.size() < 2) {
        return layers;
    }
    const auto& send_layers = tx->SendLayers();
    layers.reserve(senders.size());
    for (std::size_t i = 0; i < senders.size(); ++i) {
        SdpSimulcastLayer l;
        l.rid = (i < send_layers.size() && !send_layers[i].rid.empty())
            ? send_layers[i].rid
            : std::to_string(i);
        l.ssrc = senders[i]->Ssrc();
        l.rtx_ssrc = senders[i]->RtxSsrc();
        layers.push_back(std::move(l));
    }
    return layers;
}

}  // namespace

bool PeerConnectionImpl::CreateOffer(std::string* out_sdp) {
    if (out_sdp == nullptr || ice_agent_ == nullptr || closed_.load()) return false;
    
    // 生成 offer 时，ICE 代理必须进入控制状态，才能发送数据。
    ice_agent_->SetControlling(true);

    // 收集 ICE 凭据 + 本地候选 + transceiver 信息。
    SdpBuildOptions opt;
    opt.ice_ufrag = ice_agent_->LocalUfrag();
    opt.ice_pwd   = ice_agent_->LocalPwd();
    opt.fingerprint_value = ice_agent_ ? ice_agent_->LocalDtlsFingerprint() : std::string();
    opt.cname = "xrtc";

    {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (std::size_t i = 0; i < transceivers_.size(); ++i) {
            const auto& tx = transceivers_[i];
            CreateRtpSender(tx);
            // mid 在首次生成 offer 时按 m-line 序号分配。
            if (tx->Mid().empty()) {
                tx->SetMid(std::to_string(i));
            }

            // msid 身份：stream_id 为 AddTrack 传入值，track_id 为本地轨 Id()。
            SdpMediaLineOptions line;
            line.kind = ToSdpMediaKind(tx->Kind());
            line.direction = ToSdpDirection(tx->Direction());
            line.mid = tx->Mid();
            RtpSender* sender = tx->Sender();
            line.ssrc = sender != nullptr ? sender->Ssrc() : 0;
            line.rtx_ssrc = sender != nullptr ? sender->RtxSsrc() : 0;
            // simulcast：多发送引擎时填充层列表（生成端据此输出
            // rid/simulcast/ssrc-group:SIM，ssrc/rtx_ssrc 仅用于 m= PT 列表）。
            line.simulcast_layers = MakeSimulcastLayers(tx);
            line.stream_id = tx->StreamId();
            line.track_id = tx->LocalTrack() != nullptr
                ? tx->LocalTrack()->Id()
                : std::string();
            opt.media_lines.push_back(std::move(line));
        }

        opt.include_data_channel =
            data_channels_ != nullptr && data_channels_->WantDataChannel();
        opt.local_candidates = local_ice_candidates_;
    }

    std::string sdp_text;
    if (!BuildOfferSdp(opt, &sdp_text)) {
        return false;
    }
    *out_sdp = std::move(sdp_text);
    return true;
}

namespace {

// 由 transceiver 组装 answer 媒体行的本地侧输入：无本地轨时不具备发送能力，
// 意愿方向降级(sendonly→inactive, sendrecv→recvonly)，避免 answer 承诺发送；
// tx 为空表示本端不认领这一路，返回全默认值(方向 inactive、SSRC 为 0、
// msid 留空)。方向求交与"不发送则 SSRC 置 0"由 sdp 模块的
// MakeAnswerMediaLine 完成。
SdpAnswerLineInput MakeAnswerLineInput(
    const std::shared_ptr<RtpTransceiverImpl>& tx) {
    SdpAnswerLineInput in;
    if (tx == nullptr) {
        return in;
    }
    SdpDirection dir = ToSdpDirection(tx->Direction());
    // 无本地轨时不具备发送能力，意愿方向降级(sendonly→inactive, sendrecv→recvonly)。
    if (tx->LocalTrack() == nullptr) {
        if (dir == SdpDirection::kSendOnly) {
            dir = SdpDirection::kInactive;
        } else if (dir == SdpDirection::kSendRecv) {
            dir = SdpDirection::kRecvOnly;
        }
    }
    in.local_direction = dir;
    // msid 身份：stream_id 为 AddTrack 传入值，track_id 为本地轨 Id()；
    // 无本地轨时留空，SDP 层退回 cname/"trackN"。
    in.stream_id = tx->StreamId();
    if (tx->LocalTrack() != nullptr) {
        in.track_id = tx->LocalTrack()->Id();
    }
    RtpSender* sender = tx->Sender();
    if (sender != nullptr) {
        in.ssrc = sender->Ssrc();
        in.rtx_ssrc = sender->RtxSsrc();
    }
    return in;
}

}  // namespace

// CreateAnswer：依据此前 SetRemoteDescription 保存的远端 offer
// (remote_media_ / remote_sdp_info_) 生成本地 answer SDP。
bool PeerConnectionImpl::CreateAnswer(std::string* out_sdp) {
    // 前置条件：输出指针非空、ICE agent 已创建且连接未关闭。
    if (out_sdp == nullptr || ice_agent_ == nullptr || closed_.load()) return false;

    // 组装 BuildAnswerSdp 的输入参数。
    SdpBuildOptions opt;
    opt.ice_ufrag = ice_agent_->LocalUfrag();        // 本地 ICE 用户名片段
    opt.ice_pwd = ice_agent_->LocalPwd();            // 本地 ICE 密码
    opt.fingerprint_value = ice_agent_ ? ice_agent_->LocalDtlsFingerprint() : std::string();
    opt.cname = "xrtc";                         // RTCP CNAME 标识

    // answer 的 m-line 与 offer 一一对应：按 mid 把 transceiver 对到远端
    // m-line，逐条预计算 answer 行参数，生成成功后回写 CurrentDirection。
    std::vector<std::pair<std::shared_ptr<RtpTransceiverImpl>, RtpTransceiverDirection>>
        answered;
    SdpRemoteDescriptionInfo remote_info_snapshot;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        // 必须已 SetRemoteDescription(offer)：answer 逐条回应远端 m-line，
        // 没有远端媒体信息无从生成。
        if (remote_media_.empty()) {
            XRTC_LOGE("pc: cannot create answer before remote offer");
            return false;
        }
        remote_info_snapshot = remote_sdp_info_;
        // 本地已收集的 ICE candidates，随 answer 一起告知对端。
        opt.local_candidates = local_ice_candidates_;
        // 按远端 offer 的 m-line 顺序逐条生成 answer 的对应行。
        for (std::size_t i = 0; i < remote_media_.size(); ++i) {
            const auto& m = remote_media_[i];
            SdpMediaLineOptions line;
            if (m.is_application) {
                // 数据通道行只需回显 mid 占位对齐；BuildAnswerSdp 对该行
                // 走独立分支，其余字段不读。
                line.mid = m.mid;
                opt.media_lines.push_back(std::move(line));
                continue;
            }
            // 按 mid 找到 SetRemoteDescription 阶段为该 m-line 创建的
            // 本地 transceiver；找不到说明本端不认领这一路。
            auto tx = FindTransceiverByMid(m.mid);
            if (tx != nullptr) {
                CreateRtpSender(tx);
                ApplyNegotiatedSenderParams(tx, m);
            }
            const SdpDirection answer_dir =
                MakeAnswerMediaLine(m, MakeAnswerLineInput(tx), &line);
            // simulcast：多发送引擎时填充层列表（仅在协商方向含发送时输出）。
            if (tx != nullptr) {
                line.simulcast_layers = MakeSimulcastLayers(tx);
            }
            opt.media_lines.push_back(std::move(line));
            // 有对应 transceiver 的行记录进 answered，等 SDP 生成成功后
            // 统一回写 CurrentDirection(生成失败则不改变协商状态)。
            if (tx != nullptr) {
                answered.emplace_back(tx, ToTransceiverDirection(answer_dir));
            }
        }
        opt.include_data_channel =
            data_channels_ != nullptr && data_channels_->WantDataChannel();
    }

    // 生成 answer SDP 文本(以锁内拷贝的远端 offer 快照为基准)。
    std::string sdp_text;
    if (!BuildAnswerSdp(opt, remote_info_snapshot, &sdp_text)) {
        return false;
    }
    // 生成成功：把协商出的方向回写为各 transceiver 的当前生效方向。
    for (const auto& [tx, dir] : answered) {
        tx->SetCurrentDirection(dir);
    }
    *out_sdp = std::move(sdp_text);
    return true;
}

// SetLocalDescription：登记本地 SDP（offer/answer 文本），并据此确定本端
// ICE 角色（controlling / controlled）。
//   ICE 连通性检查中必须有且仅有一端是 controlling(主控方)，由它发 USE-CANDIDATE
//   提名（nominate）最终选用的候选对；controlled(被控方) 端只做检查、不提名。
//   角色协商规则：默认 offerer=controlling、answerer=controlled；但若远端
//   是 ICE-lite（被动实现，永远 controlled 且永不发 USE-CANDIDATE），则本端
//   无论发 offer 还是 answer 都必须是 controlling，否则两端都不提名，提名
//   超时（约 12s）后连接会被拆掉。具体判定表达式见函数体。
bool PeerConnectionImpl::SetLocalDescription(SdpType type, const std::string& sdp) {
    if (sdp.empty() || closed_.load()) return false;
    const bool is_offerer = type == SdpType::kOffer;
    bool remote_ice_lite = false;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        remote_ice_lite = remote_ice_lite_;
        has_local_description_ = true;
        local_description_type_ = type;
        local_description_sdp_ = sdp;
    }
    // 远端 ICE-lite 永远是 controlled，且不会发 USE-CANDIDATE。answer 不能
    // 把本端打回 controlled，否则提名超时（约 12s）会拆掉连接。
    if (ice_agent_ != nullptr) {
        ice_agent_->SetControlling(remote_ice_lite || is_offerer);
    }
    return true;
}

bool PeerConnectionImpl::IsIceControlling() const {
    return ice_agent_ != nullptr && ice_agent_->IsControlling();
}

bool PeerConnectionImpl::SetRemoteDescription(SdpType remote_type,
    const std::string& sdp) {
    if (sdp.empty() || closed_.load()) return false;
    SdpDescription parsed;
    if (!parsed.Deserialize(sdp)) {
        XRTC_LOGE("pc: remote sdp parse failed");
        return false;
    }
    SdpRemoteDescriptionInfo info;
    if (!ExtractRemoteSdpInfo(parsed, &info)) {
        XRTC_LOGE("pc: remote sdp extract failed");
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        remote_ice_lite_ = info.ice_lite;
    }
    if (ice_agent_ != nullptr) {
        if (info.ice_lite) {
            XRTC_LOGI("pc: remote is ice-lite; local ICE role stays controlling");
            ice_agent_->SetControlling(true);
        } else if (remote_type == SdpType::kOffer) {
            ice_agent_->SetControlling(false);
        }
    }
    std::vector<std::shared_ptr<RtpTransceiver>> track_events;
    std::vector<std::string> stopped_mids;
    std::function<void(std::shared_ptr<RtpTransceiver>)> on_track_cb;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        remote_setup_ = info.setup;
        remote_sdp_info_ = info;
        remote_media_ = info.media;

        // 按远端 m-line 配对/创建 transceiver；重协商保留同 mid 的既有对象。
        std::size_t media_ordinal = 0;  // 媒体 m-line 序号（不含 application 段）
        for (std::size_t i = 0; i < info.media.size(); ++i) {
            const auto& m = info.media[i];
            if (m.is_application) {
                if (!m.rejected && data_channels_ != nullptr) {
                    data_channels_->SetWantDataChannel();
                }
                continue;
            }
            if (m.rejected) {
                // 远端已拒绝（端口 0）或无本端支持 codec 的媒体行：answer
                // 场景下将已配对的 transceiver 置为 inactive；offer 场景不创建
                // transceiver 与 remote track；answer 以端口 0 回绝。
                if (remote_type == SdpType::kAnswer) {
                    auto tx = FindTransceiverByMid(m.mid);
                    if (tx == nullptr) {
                        tx = FindTransceiverByIndex(media_ordinal);
                    }
                    if (tx != nullptr) {
                        tx->SetCurrentDirection(RtpTransceiverDirection::kInactive);
                    }
                }
                ++media_ordinal;
                continue;
            }
            std::shared_ptr<RtpTransceiverImpl> tx;
            if (remote_type == SdpType::kOffer) {
                tx = AdoptOrCreateTransceiver(m, media_ordinal);
            } else {
                // answer：transceiver 已由本端 AddTrack/AddTransceiver 创建。
                tx = FindTransceiverByMid(m.mid);
                if (tx == nullptr) {
                    // 远端未回显 mid 时退回按媒体序号对齐。
                    tx = FindTransceiverByIndex(media_ordinal);
                }
                if (tx != nullptr && tx->Mid().empty() && !m.mid.empty()) {
                    tx->SetMid(m.mid);
                }
                if (tx != nullptr) {
                    // answer 方向是对端视角，翻转后即本端协商结果。
                    tx->SetCurrentDirection(ToTransceiverDirection(
                        ReverseSdpDirection(m.direction)));
                }
            }
            ++media_ordinal;
            if (tx == nullptr) continue;
            ApplyNegotiatedSenderParams(tx, m);
            if (!RemoteMediaSends(m.direction) && tx->RemoteTrack() != nullptr) {
                tx->RemoteTrack()->SetOnFrame({});
                tx->SetRemoteTrack(nullptr);
                stopped_mids.push_back(tx->Mid());
            }
            // 远端会发送 → 协商时即创建 remote track（对应 WebRTC ontrack
            // 时 track 已就绪）；RtpReceiver 引擎待 DTLS 连通后接上。
            if (RemoteMediaSends(m.direction) && tx->RemoteTrack() == nullptr) {
                // 远端轨身份取对端 SDP 的 msid（RFC 8830）；track_id 缺失时
                // 退回 mid/媒体序号兜底。
                const std::string track_id =
                    !m.track_id.empty() ? m.track_id
                    : !m.mid.empty()    ? m.mid
                    : std::to_string(i);
                auto track = MediaTrackImpl::CreateRemote(
                    FromSdpMediaKind(m.kind), track_id);
                track->SetStreamId(m.stream_id);
                tx->SetRemoteTrack(track);
                track_events.push_back(tx);
            }
        }
        on_track_cb = on_track_;
    }

    for (const auto& mid : stopped_mids) {
        StopReceiverForMid(mid);
    }

    // WebRTC ontrack：协商时（SetRemoteDescription 处理期间）逐轨触发，
    // 经用户任务队列投递，回调内 RemoteTrack() 已就绪可立即 SetOnFrame。
    if (on_track_cb) {
        for (const auto& tx : track_events) {
            PostUserTask([on_track_cb, tx]() { on_track_cb(tx); });
        }
    }

    // 本地 DTLS 角色由远端 SDP 的 a=setup: 字段（RFC 4145/8842）决定：
    //   ParseSetup 解析 a=setup → info.setup → remote_setup_；
    //   LocalIsDtlsClient() = (remote_setup_ != kActive)，即远端声明 active
    //   时本端被动当 server，其余（passive/actpass）本端主动当 client。
    // 必须在 SCTP 启动前把角色告知 DataChannelManager，使其按 RFC 8832
    // 重排自动分配的 stream id 奇偶性（client 偶 / server 奇），避免两端
    // 自动 id 撞车；SCTP 一旦启动奇偶即固定，不再重排。
    if (data_channels_ != nullptr) {
        data_channels_->SetLocalIsDtlsClient(LocalIsDtlsClient());
    }

    if (ice_agent_ != nullptr) {
        // 远端 ICE 凭证（RFC 8445）下发：ufrag 写入 STUN USERNAME（本端:远端）
        // 标识会话，pwd 用作 MESSAGE-INTEGRITY 的 HMAC-SHA1 密钥校验对端检查包，
        // stun包身份校验: 这个包真的是对端发的, 是否属于这个会话。
        ice_agent_->SetRemoteIceCredentials(info.ice_ufrag, info.ice_pwd);
        for (const auto& cand : info.candidates) {
            ice_agent_->AddRemoteCandidate(cand);
        }
        // 远端 DTLS 参数（指纹 + 角色）下发 ICE；连通后由 ICE 内部启动握手
        // 并完成指纹校验与 SRTP 密钥导出。
        ice_agent_->SetRemoteDtlsParameters(info.fingerprint_value,
            info.setup == SdpDtlsSetupRole::kActive);
    }

    // 已建连后的重协商可能追加 RemoteTrack，仅为新 mid 增量创建 receiver。
    if (state_.load() == PeerConnectionState::kConnected) {
        CreateRtpReceivers();
    }
    return true;
}

// WebRTC 风格字符串接口：直接接受信令透传的候选文本，解析复用 SDP 模块的
// ParseCandidateLine。容忍 "a=candidate:..." / "candidate:..." / 裸值三种形态。
bool PeerConnectionImpl::AddIceCandidate(const std::string& candidate_sdp) {
    if (ice_agent_ == nullptr) return false;
    std::string value = candidate_sdp;
    if (value.rfind("a=", 0) == 0) {
        value.erase(0, 2);
    }
    if (value.rfind("candidate:", 0) == 0) {
        value.erase(0, 10);
    }
    // 去掉行尾 \r\n 与空白（信令文本常带行结束符）。
    const auto last = value.find_last_not_of(" \t\r\n");
    if (last == std::string::npos) return false;
    value.erase(last + 1);
    IceCandidateInfo info;
    if (!ParseCandidateLine(value, &info)) return false;
    return ice_agent_->AddRemoteCandidate(info);
}

bool PeerConnectionImpl::GetLocalDescription(SdpType* type, std::string* sdp) const {
    std::lock_guard<std::mutex> lk(state_mu_);
    if (!has_local_description_) return false;
    if (type != nullptr) *type = local_description_type_;
    if (sdp != nullptr) *sdp = local_description_sdp_;
    return true;
}

std::shared_ptr<MediaTrack> PeerConnectionImpl::CreateLocalTrack(MediaTrackKind kind,
    const std::string& track_id) {
    return MediaTrackImpl::CreateLocal(kind, track_id);
}

std::shared_ptr<RtpTransceiver> PeerConnectionImpl::AddTrack(
    std::shared_ptr<MediaTrack> local_track,
    const std::string& stream_id) {
    if (closed_.load()) return nullptr;
    const auto track_impl = ToMediaTrackImpl(local_track);
    if (track_impl == nullptr || track_impl->IsRemote()) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lk(state_mu_);
    // WebRTC addTrack：优先复用同 kind、无 local track 且未发送的 transceiver
    // （仅 recvonly/inactive 可升级出发送方向），避免 m-line 数量无谓增长。
    std::shared_ptr<RtpTransceiverImpl> tx;
    for (const auto& t : transceivers_) {
        if (t->Kind() != track_impl->Kind() || t->LocalTrack() != nullptr) {
            continue;
        }
        const auto dir = t->Direction();
        if (dir == RtpTransceiverDirection::kRecvOnly ||
            dir == RtpTransceiverDirection::kInactive) {
            // 方向升级：recvonly 变双向，inactive 仅补发送。
            t->SetDirection(dir == RtpTransceiverDirection::kRecvOnly
                ? RtpTransceiverDirection::kSendRecv
                : RtpTransceiverDirection::kSendOnly);
            tx = t;
            break;
        }
    }
    if (tx == nullptr) {
        // 没有可复用的 transceiver：新建 sendrecv 并加入 m-line 序列。
        tx = RtpTransceiverImpl::Create(track_impl->Kind(),
            RtpTransceiverDirection::kSendRecv);
        transceivers_.push_back(tx);
    }
    tx->AssignLocalTrack(track_impl);
    // 记录 msid 身份（transceiver 供 SDP 生成，track 供 StreamId() 查询）。
    tx->SetStreamId(stream_id);
    track_impl->SetStreamId(stream_id);
    // 两条路径统一在此创建 sender：ssrc 须在 offer/answer 生成前就绪。
    CreateRtpSender(tx);
    return tx;
}

bool PeerConnectionImpl::ReplaceTrack(
        const std::string& mid,
        std::shared_ptr<MediaTrack> local_track) {
    if (closed_.load()) return false;
    auto track_impl = ToMediaTrackImpl(local_track);
    if (track_impl == nullptr || track_impl->IsRemote()) return false;
    std::lock_guard<std::mutex> lk(state_mu_);
    auto tx = FindTransceiverByMid(mid);
    if (tx == nullptr || tx->Kind() != track_impl->Kind()) return false;
    if (auto previous = tx->LocalTrackImpl()) {
        previous->BindSenders({});
    }
    tx->AssignLocalTrack(track_impl);
    track_impl->SetStreamId(tx->StreamId());
    track_impl->BindSenders(tx->Senders());
    return true;
}

bool PeerConnectionImpl::RemoveTrack(const std::string& mid) {
    if (closed_.load()) return false;
    std::lock_guard<std::mutex> lk(state_mu_);
    auto tx = FindTransceiverByMid(mid);
    if (tx == nullptr || tx->LocalTrackImpl() == nullptr) return false;
    const auto bound = tx->Senders();
    tx->SetBitrateConfigChangedHandler(nullptr);
    tx->LocalTrackImpl()->BindSenders({});
    for (auto* sender : bound) {
        const auto key = reinterpret_cast<BitrateAllocator::Key>(sender);
        bitrate_allocator_.RemoveObserver(key);
        simulcast_allocators_.erase(key);
        if (rtcp_agent_ != nullptr) {
            rtcp_agent_->RemoveSender(sender);
        }
        senders_.erase(
            std::remove_if(senders_.begin(), senders_.end(),
                [sender](const auto& item) { return item.get() == sender; }),
            senders_.end());
    }
    tx->SetSenders({});
    tx->SetDirection(RtpTransceiverDirection::kInactive);
    tx->SetCurrentDirection(RtpTransceiverDirection::kInactive);
    tx->AssignLocalTrack(nullptr);
    return true;
}

std::shared_ptr<RtpTransceiver> PeerConnectionImpl::AddTransceiver(
    MediaTrackKind kind, const RtpTransceiverInit& init) {
    if (closed_.load()) return nullptr;
    auto tx = RtpTransceiverImpl::Create(kind, init.direction);
    // simulcast 发送层配置仅对视频生效；音频/接收方向在 CreateRtpSender 忽略。
    if (kind == MediaTrackKind::kVideo) {
        tx->SetSendLayers(init.send_layers);
    }
    std::lock_guard<std::mutex> lk(state_mu_);
    transceivers_.push_back(tx);
    // kind-only 形式无本地轨；但有发送方向时仍即刻创建引擎分配 ssrc，
    // 保证 ssrc 在 offer/answer 生成前就绪（本地轨随后经 AddTrack 挂接）。
    CreateRtpSender(tx);
    return tx;
}

std::vector<std::shared_ptr<RtpTransceiver>> PeerConnectionImpl::GetTransceivers() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return std::vector<std::shared_ptr<RtpTransceiver>>(
        transceivers_.begin(), transceivers_.end());
}

void PeerConnectionImpl::CreateRtpSender(const std::shared_ptr<RtpTransceiverImpl>& tx) {
    if (tx == nullptr || tx->Sender() != nullptr) {
        return;
    }
    if (!SdpDirectionSends(ToSdpDirection(tx->Direction()))) {
        return;
    }
    const MediaTrackKind kind = tx->Kind();
    // simulcast：视频且配置了 ≥2 个发送层时按层创建多条发送流。
    std::size_t layer_count = 1;
    if (kind == MediaTrackKind::kVideo && tx->SendLayers().size() >= 2) {
        layer_count = tx->SendLayers().size();
    }

    std::vector<RtpSender*> bound;
    bound.reserve(layer_count);
    for (std::size_t layer = 0; layer < layer_count; ++layer) {
        auto sender = std::make_shared<RtpSender>(kind);
        const std::uint32_t ssrc = RandomU32();
        // PT 与扩展 id 常量见 rtc/sdp/negotiation.h（kRtpPt* / kExtId*）。
        const std::uint8_t  pt = (kind == MediaTrackKind::kVideo) ? kRtpPtH264 : kRtpPtOpus;
        sender->Configure(ssrc, pt, 0);
        // 音频 NACK 走原始包重传，不配置 RTX；视频才需要独立 RTX 流。
        if (kind == MediaTrackKind::kVideo) {
            sender->ConfigureRtx(RandomU32(), kRtpPtH264Rtx);
        }
        sender->ConfigureHeaderExtensions(kExtIdAbsSendTime, kExtIdTwcc,
            kind == MediaTrackKind::kVideo ? kExtIdAbsCaptureTime : kExtIdNone);
        // RtpSender 不依赖 ICE：PC 在这里注入明文 RTP 出口。
        // ICE 仍是唯一持有 SRTP/UDP 细节的模块。
        sender->SetSendPacketCallback(
            [this](const std::uint8_t* data, std::uint32_t len) {
                return ice_agent_ != nullptr && ice_agent_->SendData(data, len);
            });
        sender->SetOnTwccPacketSent(
            [this](std::uint16_t sequence, std::uint32_t bytes) {
            if (gcc_controller_ != nullptr) gcc_controller_->OnPacketSent(sequence, bytes);
        });
        // 所有发送流共享会话级 transport-wide 序号空间（GCC 硬性要求）。
        sender->SetTwccSequenceAllocator(twcc_sequence_allocator_);

        auto* sender_raw = sender.get();
        senders_.push_back(std::move(sender));
        bound.push_back(sender_raw);
        if (rtcp_agent_ != nullptr) {
            rtcp_agent_->AddSender(sender);
        }
    }

    tx->SetSenders(bound);
    if (const SdpRemoteMediaInfo* m = FindRemoteMediaByMid(tx->Mid())) {
        ApplyNegotiatedSenderParams(tx, *m);
    }
    RegisterBitrateObserver(tx, bound);
    if (auto track = tx->LocalTrackImpl()) {
        track->BindSenders(bound);
    }
}

void PeerConnectionImpl::ApplyNegotiatedSenderParams(
        const std::shared_ptr<RtpTransceiverImpl>& tx,
        const SdpRemoteMediaInfo& m) {
    if (tx == nullptr || m.rejected || m.is_application) return;
    const auto& senders = tx->Senders();
    if (senders.empty()) return;
    const MediaTrackKind kind = tx->Kind();
    const std::uint8_t pt = m.payload_type != 0
        ? m.payload_type
        : (kind == MediaTrackKind::kVideo ? kRtpPtH264 : kRtpPtOpus);
    const bool rtx_ok = (kind == MediaTrackKind::kVideo) &&
        m.rtx_payload_type != 0 &&
        (m.rtx_apt_payload_type == 0 || m.rtx_apt_payload_type == pt);
    for (auto* sender : senders) {
        if (sender == nullptr) continue;
        sender->Configure(sender->Ssrc(), pt, 0);
        if (kind == MediaTrackKind::kVideo) {
            if (rtx_ok) {
                const std::uint32_t rtx_ssrc =
                    sender->RtxSsrc() != 0 ? sender->RtxSsrc() : RandomU32();
                sender->ConfigureRtx(rtx_ssrc, m.rtx_payload_type);
            } else {
                sender->ConfigureRtx(0, 0);
            }
        }
        sender->ConfigureHeaderExtensions(
            m.abs_send_time_ext_id,
            m.twcc_ext_id,
            kind == MediaTrackKind::kVideo ? m.abs_capture_time_ext_id : kExtIdNone);
    }
}

// 把一路发送轨注册进 BitrateAllocator：配置取 transceiver 的
// RtpBitrateConfig（0 字段按 kind 用库默认：音频固定 64k，视频 30k 起步
// 不限）。分配器输出 {媒体码率, NACK 带宽}：媒体经用户任务队列投递到
// transceiver 的编码器码率回调，NACK 带宽直接下调 sender 的重传令牌桶。
// simulcast 视频轨（≥2 个发送层）转 RegisterSimulcastBitrateObserver 做
// 层间分配。
void PeerConnectionImpl::RegisterBitrateObserver(
        const std::shared_ptr<RtpTransceiverImpl>& tx,
        const std::vector<RtpSender*>& senders) {
    RtpSender* sender = senders.front();
    const bool is_audio = tx->Kind() == MediaTrackKind::kAudio;
    const auto resolve_config = [is_audio](const RtpBitrateConfig& cfg,
                                           std::uint32_t* min_bps,
                                           std::uint32_t* max_bps,
                                           double* prio) {
        *min_bps = cfg.min_bitrate_bps != 0
            ? cfg.min_bitrate_bps : (is_audio ? 64'000u : 30'000u);
        // 音频默认固定码率：未显式给 max 时与 min 对齐。
        *max_bps = cfg.max_bitrate_bps != 0
            ? cfg.max_bitrate_bps : (is_audio ? *min_bps : 0u);
        *prio = cfg.bitrate_priority > 0 ? cfg.bitrate_priority : 1.0;
    };
    {
        std::uint32_t min_bps, max_bps;
        double prio;
        resolve_config(tx->BitrateConfig(), &min_bps, &max_bps, &prio);
        if (!is_audio && senders.size() >= 2) {
            RegisterSimulcastBitrateObserver(tx, senders, min_bps, max_bps,
                                             prio);
            return;
        }
    }
    const auto apply_config = [this, key = reinterpret_cast<BitrateAllocator::Key>(sender),
                               resolve_config](const RtpBitrateConfig& cfg) {
        std::uint32_t min_bps, max_bps;
        double prio;
        resolve_config(cfg, &min_bps, &max_bps, &prio);
        bitrate_allocator_.UpdateConfig(key, min_bps, max_bps, prio);
    };
    {
        std::uint32_t min_bps, max_bps;
        double prio;
        resolve_config(tx->BitrateConfig(), &min_bps, &max_bps, &prio);
        std::weak_ptr<RtpTransceiverImpl> weak_tx = tx;
        bitrate_allocator_.AddObserver(
            reinterpret_cast<BitrateAllocator::Key>(sender), min_bps, max_bps,
            prio, sender->Ssrc(), is_audio,
            [this, weak_tx, sender](const TrackAllocation& ta) {
                auto locked = weak_tx.lock();
                if (!locked) return;
                if (ta.nack_bps != 0) {
                    sender->SetNackBitrate(ta.nack_bps);
                }
                if (ta.media_bps != 0) {
                    PostUserTask([tx = std::move(locked),
                                  media = ta.media_bps]() {
                        tx->NotifyEncoderBitrate(media);
                    });
                }
            });
    }
    // 运行中 SetBitrateConfig → 立即用新配置重分配（强制重推，跳过滞回）。
    tx->SetBitrateConfigChangedHandler(
        [apply_config = std::move(apply_config), weak_tx = std::weak_ptr<RtpTransceiverImpl>(tx)] {
            auto tx = weak_tx.lock();
            if (tx) apply_config(tx->BitrateConfig());
        });
}

namespace {

// simulcast 层 target 缺省值：显式配置优先；未配置时取 (min+max)/2，
// max 未设（0 = 不限）时退化为 min。
std::uint32_t DefaultLayerTargetBps(const SimulcastLayerParameters& enc) {
    if (enc.target_bitrate_bps != 0) {
        return enc.target_bitrate_bps;
    }
    if (enc.max_bitrate_bps == 0) {
        return enc.min_bitrate_bps;
    }
    return enc.min_bitrate_bps +
           (enc.max_bitrate_bps - enc.min_bitrate_bps) / 2;
}

}  // namespace

// simulcast 视频轨的层间分配（simulcast-design.md §3.3）：轨级
// {media, nack} 预算 → SimulcastRateAllocator（低层优先、min 砍层线持续
// 2s、target×1.2 持续 3s + 5s 冷却恢复、冷却期只许降）→ 逐层
// {active, bitrate, nack}。层状态同步部分（sender 暂停/NACK 桶）在分配
// 回调线程直接生效，应用回调经用户任务队列投递；desired 回写 GCC 用
// 存活层码率和（ActiveBitrateSumBps），避免砍层后 ALR/探测震荡。
void PeerConnectionImpl::RegisterSimulcastBitrateObserver(
        const std::shared_ptr<RtpTransceiverImpl>& tx,
        const std::vector<RtpSender*>& senders,
        std::uint32_t min_bps, std::uint32_t max_bps, double prio) {
    RtpSender* sender = senders.front();
    const auto key = reinterpret_cast<BitrateAllocator::Key>(sender);
    // 层配置来自 send_layers；target 缺省取 (min+max)/2（max=0 时取 min）。
    // 轨级 min 保留显式配置或库默认值，不能取各层 min 之和：轨间分配器在
    // 总预算低于 min 时仍保 min，会把低预算托在所有层砍层线之上，导致永不砍层。
    // max 缺省取各层 max 之和。
    const bool default_max = max_bps == 0u;
    std::uint64_t sum_target = 0, sum_max = 0;
    bool unlimited = false;
    std::vector<SimulcastLayerConfig> layer_cfgs;
    layer_cfgs.reserve(tx->SendLayers().size());
    for (const SimulcastLayerParameters& enc : tx->SendLayers()) {
        SimulcastLayerConfig c;
        c.min_bps = enc.min_bitrate_bps;
        c.max_bps = enc.max_bitrate_bps;
        c.target_bps = DefaultLayerTargetBps(enc);
        sum_target += c.target_bps;
        sum_max += c.max_bps;  // max=0（不限）的层不影响上限合计
        unlimited = unlimited || c.max_bps == 0;
        layer_cfgs.push_back(c);
    }
    if (default_max) max_bps = unlimited ? 0u : static_cast<std::uint32_t>(sum_max);

    auto alloc = std::make_unique<SimulcastRateAllocator>(
        std::move(layer_cfgs),
        [this, weak_tx = std::weak_ptr<RtpTransceiverImpl>(tx),
         senders](const std::vector<SimulcastLayerInternal>& updates) {
            // 同步部分：暂停被砍层的发送流（WriteFrame/HandleNack 静默）并
            // 下发各层 NACK 令牌桶（各层之和 ≤ 轨级 ComputeRecoveryBudget
            // 预算，由分配器比例拆分保证）。nack_bps 为库内部使用，不外抛。
            for (std::size_t i = 0; i < senders.size() && i < updates.size();
                 ++i) {
                senders[i]->SetPaused(!updates[i].active);
                if (updates[i].active) {
                    senders[i]->SetNackBitrate(updates[i].nack_bps);
                }
            }
            // 层状态上抛应用（仅 active / bitrate_bps，编码侧同步暂停/恢复
            // 该层编码）；NACK 桶已在上方直接配置到发送流，不随回调外露。
            std::vector<SimulcastLayerUpdate> pub;
            pub.reserve(updates.size());
            for (const auto& u : updates) {
                pub.push_back({u.active, u.bitrate_bps});
            }
            PostUserTask([weak_tx, pub = std::move(pub)] {
                auto tx = weak_tx.lock();
                if (tx) tx->NotifySimulcastLayers(pub);
            });
        });
    SimulcastRateAllocator* alloc_raw = alloc.get();
    simulcast_allocators_.emplace(key, std::move(alloc));
    bitrate_allocator_.AddObserver(
        key, min_bps, max_bps, prio, sender->Ssrc(), /*is_audio=*/false,
        [alloc_raw](const TrackAllocation& ta) {
            // media=0 也要喂：带宽坍塌时各层进入砍层计时，最终全砍保音频。
            alloc_raw->OnTrackBudget(NowUptimeMs(), ta.media_bps,
                                     ta.nack_bps);
        });
    // 实际生效码率与配置 target 分离：砍层只减少当前发送，不把 GCC 的
    // 探测上限压到层恢复门槛之下。
    bitrate_allocator_.SetEffectiveMediaProvider(
        key, [alloc_raw] { return alloc_raw->ActiveBitrateSumBps(); },
        static_cast<std::uint32_t>(sum_target));
    // 运行中 SetBitrateConfig → 立即用新配置重分配（强制重推，跳过滞回）。
    tx->SetBitrateConfigChangedHandler(
        [this, key, weak_tx = std::weak_ptr<RtpTransceiverImpl>(tx)] {
            auto tx = weak_tx.lock();
            if (!tx) return;
            std::uint32_t new_min, new_max;
            double new_prio;
            const RtpBitrateConfig cfg = tx->BitrateConfig();
            new_min = cfg.min_bitrate_bps != 0 ? cfg.min_bitrate_bps
                                               : 30'000u;
            new_max = cfg.max_bitrate_bps;
            new_prio = cfg.bitrate_priority > 0 ? cfg.bitrate_priority : 1.0;
            bitrate_allocator_.UpdateConfig(key, new_min, new_max, new_prio);
        });
}

std::shared_ptr<RtpTransceiverImpl> PeerConnectionImpl::FindTransceiverByMid(
    const std::string& mid) const {
    if (mid.empty()) return nullptr;
    for (const auto& tx : transceivers_) {
        if (tx->Mid() == mid) return tx;
    }
    return nullptr;
}

std::shared_ptr<RtpTransceiverImpl> PeerConnectionImpl::FindTransceiverByIndex(
    std::size_t media_ordinal) const {
    return media_ordinal < transceivers_.size()
        ? transceivers_[media_ordinal]
        : nullptr;
}

std::shared_ptr<RtpTransceiverImpl> PeerConnectionImpl::AdoptOrCreateTransceiver(
    const SdpRemoteMediaInfo& m, std::size_t media_ordinal) {
    if (auto tx = FindTransceiverByMid(m.mid)) {
        return tx;
    }
    for (const auto& tx : transceivers_) {
        if (tx->Mid().empty() && tx->Kind() == FromSdpMediaKind(m.kind)) {
            tx->SetMid(!m.mid.empty() ? m.mid
                : std::to_string(media_ordinal));
            return tx;
        }
    }
    auto tx = RtpTransceiverImpl::Create(
        FromSdpMediaKind(m.kind),
        ToTransceiverDirection(ReverseSdpDirection(m.direction)));
    tx->SetMid(!m.mid.empty() ? m.mid : std::to_string(media_ordinal));
    transceivers_.push_back(tx);
    return tx;
}

// 按 mid 找远端媒体参数；mid 为空或未命中时退回按媒体序号。须持有 state_mu_。
const SdpRemoteMediaInfo* PeerConnectionImpl::FindRemoteMediaByMid(
    const std::string& mid) const {
    if (!mid.empty()) {
        for (const auto& m : remote_media_) {
            if (!m.is_application && m.mid == mid) return &m;
        }
        // mid 是库内按序号分配的（"0","1",...），可作序号兜底。
        char* end = nullptr;
        const auto idx = std::strtoul(mid.c_str(), &end, 10);
        if (end != mid.c_str() && *end == '\0' && idx < remote_media_.size() &&
            !remote_media_[idx].is_application) {
            return &remote_media_[idx];
        }
    }
    return nullptr;
}

void PeerConnectionImpl::SetOnIceCandidateCallback(OnIceCandidateCallback cb) {
    std::lock_guard<std::mutex> lk(state_mu_);
    on_ice_candidate_ = std::move(cb);
}
void PeerConnectionImpl::SetOnConnectionStateChangeCallback(
    OnConnectionStateChangeCallback cb) {
    std::lock_guard<std::mutex> lk(state_mu_);
    on_state_ = std::move(cb);
}
void PeerConnectionImpl::SetOnTrackCallback(
    std::function<void(std::shared_ptr<RtpTransceiver>)> cb) {
    std::lock_guard<std::mutex> lk(state_mu_);
    on_track_ = std::move(cb);
}

void PeerConnectionImpl::SetOnTargetBitrateChangeCallback(OnTargetBitrateChangeCallback cb) {
    std::lock_guard<std::mutex> lk(state_mu_);
    on_target_bitrate_ = std::move(cb);
}

void PeerConnectionImpl::SetOnKeyFrameRequestedCallback(
    OnKeyFrameRequestedCallback cb) {
    std::lock_guard<std::mutex> lk(state_mu_);
    on_key_frame_ = std::move(cb);
}

void PeerConnectionImpl::SetDesiredSendBitrate(std::uint32_t bitrate_bps) {
    if (gcc_controller_ != nullptr) {
        gcc_controller_->SetDesiredBitrate(bitrate_bps);
    }
}

void PeerConnectionImpl::SetSendBitrateLimits(std::uint32_t min_bps,
                                              std::uint32_t max_bps) {
    if (gcc_controller_ != nullptr) {
        gcc_controller_->SetBitrateLimits(min_bps, max_bps);
    }
}

void PeerConnectionImpl::SetOnDataChannelCallback(
    std::function<void(std::shared_ptr<DataChannel>)> cb) {
    if (data_channels_ != nullptr) {
        data_channels_->SetOnDataChannel(std::move(cb));
    }
}

std::shared_ptr<DataChannel> PeerConnectionImpl::CreateDataChannel(const std::string& label,
    const DataChannelInit& init) {
    if (data_channels_ == nullptr) return nullptr;
    return data_channels_->CreateChannel(label, init);
}

void PeerConnectionImpl::PostUserTask(std::function<void()> fn) {
    if (!fn) return;
    if (user_queue_ != nullptr) {
        user_queue_->Post(std::move(fn));
    } else {
        fn();
    }
}

// Frame 的 payload 来自 JitterBuffer 的临时组帧缓冲。用户回调在独立
// TaskQueue 中执行，因此必须在 IO 线程上深拷贝后再投递。
void PeerConnectionImpl::PostFrame(std::shared_ptr<MediaTrackImpl> track, const Frame& frame) {
    if (track == nullptr || frame.data == nullptr || frame.size == 0) return;
    std::vector<std::uint8_t> bytes(frame.data, frame.data + frame.size);
    PostUserTask([track = std::move(track), frame,
        bytes = std::move(bytes)]() mutable {
        Frame delivered = frame;
        delivered.data = bytes.data();
        delivered.size = static_cast<std::uint32_t>(bytes.size());
        track->DeliverFrame(delivered);
    });
}

std::vector<RtcStats> PeerConnectionImpl::GetStats() const {
    // 统计聚合（只读遍历发送器/接收器/RTCP/数据通道）下沉到
    // rtc_stats_collector；这里只负责在状态锁保护下取一致快照。
    std::lock_guard<std::mutex> lk(state_mu_);
    return CollectRtcStats(senders_, receivers_, rtcp_agent_.get(),
                           data_channels_.get());
}

PeerConnectionState PeerConnectionImpl::GetConnectionState() const {
    return state_.load();
}

void PeerConnectionImpl::OnLocalCandidate(const IceCandidateInfo& c) {
    OnIceCandidateCallback cb;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        local_ice_candidates_.push_back(c);
        cb = on_ice_candidate_;
    }
    IceCandidate api_c;
    api_c.foundation = c.foundation;
    api_c.component  = c.component;
    api_c.protocol   = CandidateProtocol::kUdp;
    api_c.priority   = c.priority;
    api_c.address    = IpAddressToString(c.address);
    api_c.port       = c.address.port;
    api_c.type       = IceCandidateTypeName(c.type);
    api_c.sdp_mid    = "0";
    api_c.sdp_mline_index = 0;
    if (cb) {
        PostUserTask([cb = std::move(cb), api_c]() { cb(api_c); });
    }
}

void PeerConnectionImpl::OnIcePacket(const std::uint8_t* data, std::uint32_t len,
    const SocketAddress& /*from*/) {
    if (data == nullptr || len < 2) return;
    // ICE 边界已完成分流与解密：到达这里的只有明文 RTP/RTCP
    // （STUN 由 ICE 内部消化；DTLS 由 ICE 内部处理并转 SCTP 回调）。
    if (IsRtcpPayloadType(data[1])) {
        if (rtcp_agent_ != nullptr) {
            rtcp_agent_->Handler()->HandleDecrypted(data, len);
        }
        return;
    }
    if (HandleIncomingRtp(data, len)) {
        const auto packet_index =
            inbound_rtp_packets_seen_.fetch_add(1, std::memory_order_relaxed);
        if (packet_index == 0) {
            XRTC_LOGI("pc: received first media packet (%u bytes)", len);
        }
    }
}

void PeerConnectionImpl::OnIceStateChange(IceAgentState s) {
    // 运行在 ICE IO 线程。
    if (s == IceAgentState::kFailed) {
        // 终态：连接彻底死亡，应用监听后重建整个 PeerConnection（需重新交换 SDP）。
        SetConnectionState(PeerConnectionState::kFailed);
    } else if (s == IceAgentState::kDisconnected) {
        // 静默 15s 降级：仍继续发送 STUN 心跳，对端恢复可自愈。
        SetConnectionState(PeerConnectionState::kDisconnected);
    } else if (s == IceAgentState::kReady) {
        // 仅当此前处于 kDisconnected 时才视为自愈恢复并切回 kConnected；
        // 首次 ICE Ready（当前为 kConnecting）仍由 OnDtlsStateChange(kConnected)
        // 负责切 kConnected（DTLS 未就绪时不能提前报 Connected）。
        if (state_.load() == PeerConnectionState::kDisconnected) {
            SetConnectionState(PeerConnectionState::kConnected);
        }
    }
}

bool PeerConnectionImpl::HandleIncomingRtp(const std::uint8_t* data, std::uint32_t len) {
    if (data == nullptr || len < 12) return false;

    const std::uint32_t pkt_ssrc =
        (static_cast<std::uint32_t>(data[8]) << 24) |
        (static_cast<std::uint32_t>(data[9]) << 16) |
        (static_cast<std::uint32_t>(data[10]) << 8) |
        static_cast<std::uint32_t>(data[11]);

    std::shared_ptr<RtpReceiver> target;
    std::vector<std::shared_ptr<RtpReceiver>> try_receivers;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        const auto it = receiver_by_ssrc_.find(pkt_ssrc);
        if (it != receiver_by_ssrc_.end()) {
            target = it->second;
        } else {
            if (receivers_.empty()) {
                XRTC_LOGW("pc: discard RTP before receivers are initialized (%u bytes)", len);
                return false;
            }
            try_receivers.assign(receivers_.begin(), receivers_.end());
        }
    }
    if (target != nullptr) {
        return target->HandleDecryptedRtpPacket(data, len);
    }

    // 未知 SSRC（学习模式首包 / BWE probe 等）：线性试探兜底。TWCC 是
    // transport 级信息，只由首个 receiver 记录一次，避免同包重复入反馈。
    for (std::size_t i = 0; i < try_receivers.size(); ++i) {
        if (try_receivers[i] != nullptr &&
            try_receivers[i]->HandleDecryptedRtpPacket(data, len, i == 0)) {
            // 学习模式 receiver 已锁定该 SSRC，回填直路由表。
            std::lock_guard<std::mutex> lk(state_mu_);
            receiver_by_ssrc_.emplace(pkt_ssrc, try_receivers[i]);
            return true;
        }
    }
    return false;
}

void PeerConnectionImpl::CreateRtpReceivers() {
    std::lock_guard<std::mutex> lk(state_mu_);
    for (const auto& tx : transceivers_) {
        if (receiver_mids_.count(tx->Mid()) != 0) continue;
        auto track = tx->RemoteTrackImpl();
        if (track == nullptr) continue;
        const SdpRemoteMediaInfo* m = FindRemoteMediaByMid(tx->Mid());
        const MediaTrackKind kind = tx->Kind();
        const std::uint32_t ssrc = m != nullptr ? m->ssrc : 0;
        const std::uint8_t pt = m != nullptr && m->payload_type != 0
            ? m->payload_type
            : (kind == MediaTrackKind::kVideo ? kRtpPtH264 : kRtpPtOpus);
        const std::uint32_t clock =
            (kind == MediaTrackKind::kVideo) ? 90000u : 48000u;
        auto rtp_receiver = std::make_shared<RtpReceiver>(kind, ssrc, pt, clock);
        XRTC_LOGI("pc: create %s receiver pt=%u ssrc=%u mid=%s",
            kind == MediaTrackKind::kVideo ? "video" : "audio",
            static_cast<unsigned>(pt), ssrc, tx->Mid().c_str());
        if (kind == MediaTrackKind::kVideo && m != nullptr) {
            rtp_receiver->ConfigureRtx(m->rtx_ssrc, m->rtx_payload_type);
        }
        rtp_receiver->SetNackEnabled(m != nullptr && m->nack_enabled);
        rtp_receiver->SetOnFrame([this, track](const Frame& f) {
            PostFrame(track, f);
        });
        rtp_receiver->SetNackRequestHandler(
            [this](std::uint32_t media_ssrc,
                const std::uint16_t* seqs, std::uint32_t n) {
            if (rtcp_agent_ != nullptr) rtcp_agent_->Handler()->SendNack(media_ssrc, seqs, n);
        });
        // TWCC 到达时间上报：远端声明了扩展就用其 id，否则用本端 offer 的默认 id。
        rtp_receiver->SetTwccExtId(m != nullptr && m->twcc_ext_id != 0
            ? m->twcc_ext_id
            : kExtIdTwcc);
        // abs-send-time 单向延迟统计：同理取远端声明 id，缺省用本端默认 id。
        rtp_receiver->SetAbsSendTimeExtId(m != nullptr && m->abs_send_time_ext_id != 0
            ? m->abs_send_time_ext_id
            : kExtIdAbsSendTime);
        rtp_receiver->SetOnTwccPacketReceived(
            [this](std::uint16_t seq, std::uint64_t arrival_us,
                   std::uint32_t media_ssrc) {
            twcc_feedback_generator_.AddPacket(seq, arrival_us, media_ssrc);
        });
        if (rtcp_agent_ != nullptr) {
            rtcp_agent_->AddReceiver(rtp_receiver);
        }
        if (ssrc != 0) {
            receiver_by_ssrc_[ssrc] = rtp_receiver;
        }
        if (m != nullptr && m->rtx_ssrc != 0) {
            receiver_by_ssrc_[m->rtx_ssrc] = rtp_receiver;
        }
        receiver_mids_.insert(tx->Mid());
        receiver_by_mid_[tx->Mid()] = rtp_receiver;
        receivers_.push_back(std::move(rtp_receiver));
    }
}

void PeerConnectionImpl::StopReceiverForMid(const std::string& mid) {
    std::shared_ptr<RtpReceiver> receiver;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        const auto it = receiver_by_mid_.find(mid);
        if (it == receiver_by_mid_.end()) return;
        receiver = it->second;
        receiver_by_mid_.erase(it);
        receiver_mids_.erase(mid);
        receivers_.erase(
            std::remove_if(receivers_.begin(), receivers_.end(),
                [&receiver](const auto& item) { return item == receiver; }),
            receivers_.end());
        for (auto it = receiver_by_ssrc_.begin(); it != receiver_by_ssrc_.end();) {
            if (it->second == receiver) {
                it = receiver_by_ssrc_.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (rtcp_agent_ != nullptr) {
        rtcp_agent_->RemoveReceiver(receiver.get());
    }
}

void PeerConnectionImpl::OnDtlsStateChange(DtlsTransportState dtls_state) {
    if (dtls_state == DtlsTransportState::kConnected) {
        // 到达此回调时 ICE 内部已完成指纹校验 + SRTP 密钥导出
        // （失败会改报 kFailed）。
        XRTC_LOGI("pc: DTLS connected; SRTP ready (ICE boundary)");
        // GCC：传输连通，允许开始带宽估计与探测。
        if (gcc_controller_ != nullptr) {
            gcc_controller_->OnTransportConnected();
        }
        // 二阶段：初始化接收侧，并启动 5ms RTC 节拍——RTCP 报告、收侧
        // NACK 扫描、GCC 推进、TWCC 反馈生成均挂在节拍上，内部按各自周期判断。
        CreateRtpReceivers();
        StartRtcTick();
        SetConnectionState(PeerConnectionState::kConnected);
        // DataChannel 的 SCTP 启动由 data 模块自理（内部异步投递）；
        // 出站经 ICE 的 DTLS application data。
        if (data_channels_ != nullptr) {
            data_channels_->StartAsync(
                [this](const std::uint8_t* d, std::uint32_t n) {
                return ice_agent_ != nullptr && ice_agent_->SendApplicationData(d, n);
            });
        }
    } else if (dtls_state == DtlsTransportState::kFailed) {
        if (gcc_controller_ != nullptr) {
            gcc_controller_->OnTransportDisconnected();
        }
        SetConnectionState(PeerConnectionState::kFailed);
    } else if (dtls_state == DtlsTransportState::kClosed) {
        if (gcc_controller_ != nullptr) {
            gcc_controller_->OnTransportDisconnected();
        }
        SetConnectionState(PeerConnectionState::kDisconnected);
    }
}

void PeerConnectionImpl::StartRtcTick() {
    if (rtc_tick_timer_ != 0 || rtc_queue_ == nullptr || rtcp_agent_ == nullptr) {
        return;
    }
    rtc_tick_timer_ = rtc_queue_->AddTimer(
        std::chrono::milliseconds(kRtcTickMs), std::chrono::milliseconds(kRtcTickMs),
        [this]() {
            rtcp_agent_->Poll(NowUptimeMs());
            // GCC 周期驱动（推荐 5-25ms）：出队发送记录/反馈、推进估计、
            // 按需触发探测包与码率回调。
            if (gcc_controller_ != nullptr) {
                gcc_controller_->Process();
            }
            // 接收端 TWCC 反馈生成（内部按 50ms/包数阈值判断）。
            twcc_feedback_generator_.MaybeGenerate(NowUptimeMs());
        });
}

void PeerConnectionImpl::SetConnectionState(PeerConnectionState new_state) {
    const auto from = state_.load();
    if (from == new_state) return;
    state_.store(new_state);
    OnConnectionStateChangeCallback cb;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        cb = on_state_;
    }
    if (cb) {
        PostUserTask([cb = std::move(cb), new_state]() { cb(new_state); });
    }
}

std::shared_ptr<PeerConnection> PeerConnection::Create() {
    return std::make_shared<PeerConnectionImpl>();
}

}  // namespace xrtc
