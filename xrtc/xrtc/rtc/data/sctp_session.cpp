// usrsctp association 与 DCEP 编解码实现。
//
// SCTP 报文由 DTLS application data 承载。usrsctp 允许 conninput 同步触发上行
// 回调，因而本类以递归锁覆盖输入、输出和通知路径；其调用线程由
// DataChannelManager 固定为 TimerQueue 工作线程。

#include "rtc/data/sctp_session.h"

#include <usrsctp.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <string>
#include <unordered_map>

#include "net/logger.h"

namespace xrtc {

namespace {

constexpr std::uint16_t kSctpPort = 5000;
constexpr std::uint32_t kSctpMtu = 1000;
constexpr std::uint32_t kMaxDcepPacket = 1024;
// 入站 SCTP 分片重组上限（覆盖 SDP 宣告的 256 KiB 并留余量，防无 MSG_EOR 洪泛耗尽内存）。
constexpr std::size_t kMaxSctpReassemblyBytes = 1024 * 1024;
// SCTP 心跳间隔（毫秒）。usrsctp 默认 30s，网络切换场景下探测路径恢复太慢；
// 收到 5s 周期心跳可在 ICE restart 新 pair Ready 后尽快确认 SCTP 可达性，
// 让 association 在弱中断后更快自愈或更快判定不可恢复。
constexpr std::uint32_t kSctpHeartbeatMs = 5000;
constexpr std::uint32_t kPpidDcep = 50;
constexpr std::uint32_t kPpidString = 51;
constexpr std::uint32_t kPpidBinary = 53;
constexpr std::uint8_t kDcepAck = 0x02;
constexpr std::uint8_t kDcepOpen = 0x03;
constexpr std::uint8_t kDcepReliableOrdered = 0x00;
constexpr std::uint8_t kDcepReliableUnordered = 0x80;

// 活跃 gate 注册表：键为 gate 裸指针（即注册给 usrsctp 的 sconn_addr/ulp_info）。
// C 回调进入时先在此查表换 shared_ptr 保活；Close() 摘除后新回调直接丢弃。
std::mutex g_gates_mu;
std::unordered_map<void*, std::weak_ptr<SctpCallbackGate>> g_gates;

// 查找并占位一个在飞回调：成功返回持有 gate 的 shared_ptr（inflight 已 +1），
// 并取出 owner / outbound 快照；gate 已关闭或未注册时返回 nullptr。
std::shared_ptr<SctpCallbackGate> AcquireGate(void* key,
                                              SctpSession** owner_out,
                                              SctpSession::OutboundFn* outbound_out) {
    if (key == nullptr) return nullptr;
    std::shared_ptr<SctpCallbackGate> gate;
    {
        std::lock_guard<std::mutex> lk(g_gates_mu);
        const auto it = g_gates.find(key);
        if (it == g_gates.end()) return nullptr;
        gate = it->second.lock();
    }
    if (gate == nullptr) return nullptr;
    std::lock_guard<std::mutex> lk(gate->mu);
    if (gate->closed) return nullptr;
    ++gate->inflight;
    if (owner_out != nullptr) *owner_out = gate->owner;
    if (outbound_out != nullptr) *outbound_out = gate->outbound;
    return gate;
}

void ReleaseGate(const std::shared_ptr<SctpCallbackGate>& gate) {
    if (gate == nullptr) return;
    std::lock_guard<std::mutex> lk(gate->mu);
    if (--gate->inflight == 0 && gate->closed) {
        gate->cv.notify_all();
    }
}

std::uint16_t ReadU16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8) |
                                      static_cast<std::uint16_t>(p[1]));
}

void WriteU16(std::uint8_t* p, std::uint16_t v) {
    p[0] = static_cast<std::uint8_t>(v >> 8);
    p[1] = static_cast<std::uint8_t>(v);
}

void WriteU32(std::uint8_t* p, std::uint32_t v) {
    p[0] = static_cast<std::uint8_t>(v >> 24);
    p[1] = static_cast<std::uint8_t>(v >> 16);
    p[2] = static_cast<std::uint8_t>(v >> 8);
    p[3] = static_cast<std::uint8_t>(v);
}

bool InitAddr(void* ptr, sockaddr_conn* out) {
    if (out == nullptr) return false;
    std::memset(out, 0, sizeof(*out));
#if defined(HAVE_SCONN_LEN)
    out->sconn_len = sizeof(*out);
#endif
    out->sconn_family = AF_CONN;
    out->sconn_port = htons(kSctpPort);
    out->sconn_addr = ptr;
    return true;
}

}  // namespace

void SctpSession::EnsureUsrsctpInit() {
    // 进程生命周期内只初始化一次，永不 usrsctp_finish()：
    // 1. usrsctp_finish 后无法安全地重新 usrsctp_init（库内全局状态不可重入，
    //    停止最后一个 viewer 再新增 viewer 的二次 init 会导致关闭时崩溃）；
    // 2. finish 与正在执行的内部定时器回调存在竞态。
    static std::once_flag flag;
    std::call_once(flag, [] {
        usrsctp_init(0, &SctpSession::OutboundPacket, nullptr);
        usrsctp_sysctl_set_sctp_ecn_enable(0);
    });
}

void SctpSession::ReleaseUsrsctp() {
    // 见 EnsureUsrsctpInit：usrsctp 永不 finish。
}

SctpSession::SctpSession() = default;

SctpSession::~SctpSession() {
    Close();
}

bool SctpSession::Init(OutboundFn outbound) {
    if (!outbound) return false;
    std::lock_guard<std::recursive_mutex> lk(mu_);
    if (socket_ != nullptr) return true;

    outbound_ = std::move(outbound);
    closed_ = false;
    EnsureUsrsctpInit();

    // 回调网关：usrsctp 侧只持有 gate 裸指针，生命周期由注册表 + inflight 仲裁。
    gate_ = std::make_shared<SctpCallbackGate>();
    gate_->owner = this;
    gate_->outbound = outbound_;
    void* key = gate_.get();
    {
        std::lock_guard<std::mutex> reg_lk(g_gates_mu);
        g_gates[key] = gate_;
    }
    usrsctp_register_address(key);

    socket_ = usrsctp_socket(AF_CONN, SOCK_STREAM, IPPROTO_SCTP,
                             &SctpSession::InboundPacket, nullptr, 0, key);
    if (socket_ == nullptr) {
        XRTC_LOGE("sctp: usrsctp_socket failed");
        usrsctp_deregister_address(key);
        {
            std::lock_guard<std::mutex> reg_lk(g_gates_mu);
            g_gates.erase(key);
        }
        gate_.reset();
        ReleaseUsrsctp();
        return false;
    }
    if (!ConfigureSocket(key)) {
        Close();
        return false;
    }
    if (usrsctp_set_non_blocking(socket_, 1) != 0) {
        XRTC_LOGE("sctp: failed to make socket non-blocking");
        Close();
        return false;
    }

    sockaddr_conn local{};
    sockaddr_conn remote{};
    InitAddr(key, &local);
    InitAddr(key, &remote);
    if (usrsctp_bind(socket_, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) {
        XRTC_LOGE("sctp: bind failed");
        Close();
        return false;
    }
    const int connect_ret =
        usrsctp_connect(socket_, reinterpret_cast<sockaddr*>(&remote), sizeof(remote));
    if (connect_ret < 0 && errno != EINPROGRESS) {
        XRTC_LOGE("sctp: connect failed errno=%d", errno);
        Close();
        return false;
    }
    ApplyPeerAddrParams(key);
    return true;
}

bool SctpSession::ConfigureSocket(void* addr_key) {
    sctp_event event{};
    event.se_assoc_id = SCTP_ALL_ASSOC;
    event.se_on = 1;
    const std::uint16_t events[] = {
        SCTP_ASSOC_CHANGE,
        SCTP_SHUTDOWN_EVENT,
        SCTP_SEND_FAILED_EVENT,
        SCTP_STREAM_RESET_EVENT,
    };
    for (const auto e : events) {
        event.se_type = e;
        usrsctp_setsockopt(socket_, IPPROTO_SCTP, SCTP_EVENT, &event, sizeof(event));
    }

    // 启用 RFC 6525 stream reset（必须在 usrsctp_connect 前开启以便 INIT 携带能力）。
    sctp_assoc_value reset_enable{};
    reset_enable.assoc_id = SCTP_ALL_ASSOC;
    reset_enable.assoc_value = SCTP_ENABLE_RESET_STREAM_REQ |
                               SCTP_ENABLE_RESET_ASSOC_REQ |
                               SCTP_ENABLE_CHANGE_ASSOC_REQ;
    if (usrsctp_setsockopt(socket_, IPPROTO_SCTP, SCTP_ENABLE_STREAM_RESET,
                           &reset_enable, sizeof(reset_enable)) != 0) {
        XRTC_LOGW("sctp: enable SCTP_ENABLE_STREAM_RESET failed errno=%d", errno);
    }

    sctp_initmsg initmsg{};
    initmsg.sinit_num_ostreams = 300;
    initmsg.sinit_max_instreams = 300;
    if (usrsctp_setsockopt(socket_, IPPROTO_SCTP, SCTP_INITMSG,
                           &initmsg, sizeof(initmsg)) != 0) {
        return false;
    }

    ApplyPeerAddrParams(addr_key);
    return true;
}

void SctpSession::ApplyPeerAddrParams(void* addr_key) {
    sockaddr_conn remote{};
    InitAddr(addr_key, &remote);
    sctp_paddrparams params{};
    std::memcpy(&params.spp_address, &remote, sizeof(remote));
    params.spp_flags = SPP_PMTUD_DISABLE | SPP_HB_ENABLE;
    params.spp_pathmtu = kSctpMtu;
    // 心跳加急：默认 30s 太慢，网络切换后缩短到 5s，使 SCTP 更快探测新 pair。
    params.spp_hbinterval = kSctpHeartbeatMs;
    usrsctp_setsockopt(socket_, IPPROTO_SCTP, SCTP_PEER_ADDR_PARAMS,
                       &params, sizeof(params));
}

void SctpSession::Close() {
    std::shared_ptr<SctpCallbackGate> gate;
    bool had_socket = false;
    {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        if (closed_) return;
        closed_ = true;
        gate = gate_;
        had_socket = (socket_ != nullptr);
        if (socket_ != nullptr) {
            usrsctp_set_ulpinfo(socket_, nullptr);
            usrsctp_shutdown(socket_, SHUT_RDWR);
            usrsctp_close(socket_);
            socket_ = nullptr;
            // socket_ 存在时 gate 必然已建（Init 先建 gate 再建 socket）。
            usrsctp_deregister_address(gate.get());
        }
        outbound_ = nullptr;
        pending_reset_streams_.clear();
        rx_fragments_.clear();
    }
    // 锁外摘除并排空在飞回调：回调此时可能正沿 outbound → ICE/DTLS 路径
    // 执行（usrsctp 内部线程），其依赖对象随本会话析构，必须等其返回。
    // 注意不能在 mu_ 内等待：在飞的 InboundPacket 可能正在取 mu_。
    if (gate != nullptr) {
        {
            std::lock_guard<std::mutex> gate_lk(gate->mu);
            gate->closed = true;
            gate->owner = nullptr;
            gate->outbound = nullptr;
        }
        {
            std::lock_guard<std::mutex> reg_lk(g_gates_mu);
            g_gates.erase(gate.get());
        }
        std::unique_lock<std::mutex> lk(gate->mu);
        gate->cv.wait(lk, [&gate] { return gate->inflight == 0; });
        gate_.reset();
    }
    if (had_socket) {
        ReleaseUsrsctp();
    }
}

bool SctpSession::ProcessPacket(const std::uint8_t* data, std::uint32_t len) {
    if (data == nullptr || len == 0) return false;
    std::lock_guard<std::recursive_mutex> lk(mu_);
    if (socket_ == nullptr || closed_ || gate_ == nullptr) return false;
    usrsctp_conninput(gate_.get(), const_cast<std::uint8_t*>(data), len, 0);
    return true;
}

bool SctpSession::SendDcepAck(std::uint16_t stream_id) {
    std::uint8_t packet[1] = {kDcepAck};
    sctp_sendv_spa spa{};
    spa.sendv_flags |= SCTP_SEND_SNDINFO_VALID;
    spa.sendv_sndinfo.snd_sid = stream_id;
    spa.sendv_sndinfo.snd_ppid = htonl(kPpidDcep);

    std::lock_guard<std::recursive_mutex> lk(mu_);
    if (socket_ == nullptr || closed_) return false;
    const auto ret = usrsctp_sendv(socket_, packet, sizeof(packet), nullptr, 0,
                                   &spa, sizeof(spa), SCTP_SENDV_SPA, 0);
    return ret > 0;
}

bool SctpSession::SendDcep(std::uint16_t stream_id,
                           const std::string& label,
                           bool ordered) {
    if (label.size() + 12 > kMaxDcepPacket) return false;
    std::uint8_t packet[kMaxDcepPacket] = {};
    packet[0] = kDcepOpen;
    packet[1] = ordered ? kDcepReliableOrdered : kDcepReliableUnordered;
    WriteU32(packet + 4, 0);
    WriteU16(packet + 8, static_cast<std::uint16_t>(label.size()));
    WriteU16(packet + 10, 0);
    std::memcpy(packet + 12, label.data(), label.size());

    sctp_sendv_spa spa{};
    spa.sendv_flags |= SCTP_SEND_SNDINFO_VALID;
    spa.sendv_sndinfo.snd_sid = stream_id;
    spa.sendv_sndinfo.snd_ppid = htonl(kPpidDcep);

    std::lock_guard<std::recursive_mutex> lk(mu_);
    if (socket_ == nullptr || closed_) return false;
    const auto ret = usrsctp_sendv(
        socket_, packet, 12 + label.size(), nullptr, 0, &spa, sizeof(spa),
        SCTP_SENDV_SPA, 0);
    return ret > 0;
}

bool SctpSession::SendDataMessage(std::uint16_t stream_id,
                                  bool binary,
                                  bool ordered,
                                  const std::uint8_t* data,
                                  std::uint32_t len) {
    if (len > 0 && data == nullptr) return false;
    sctp_sendv_spa spa{};
    spa.sendv_flags |= SCTP_SEND_SNDINFO_VALID;
    spa.sendv_sndinfo.snd_sid = stream_id;
    spa.sendv_sndinfo.snd_ppid = htonl(binary ? kPpidBinary : kPpidString);
    if (!ordered) {
        spa.sendv_sndinfo.snd_flags |= SCTP_UNORDERED;
    }

    std::lock_guard<std::recursive_mutex> lk(mu_);
    if (socket_ == nullptr || closed_) return false;
    const auto ret = usrsctp_sendv(
        socket_, data, len, nullptr, 0, &spa, sizeof(spa), SCTP_SENDV_SPA, 0);
    return ret >= 0;
}

bool SctpSession::SendResetStreamsLocked(
    const std::vector<std::uint16_t>& streams) {
    if (socket_ == nullptr || closed_ || streams.empty()) return false;
    const std::size_t len =
        sizeof(sctp_reset_streams) + streams.size() * sizeof(std::uint16_t);
    std::vector<std::uint8_t> buf(len, 0);
    auto* srs = reinterpret_cast<sctp_reset_streams*>(buf.data());
    srs->srs_assoc_id = SCTP_ALL_ASSOC;
    srs->srs_flags = SCTP_STREAM_RESET_OUTGOING;
    srs->srs_number_streams = static_cast<std::uint16_t>(streams.size());
    for (std::size_t i = 0; i < streams.size(); ++i) {
        srs->srs_stream_list[i] = streams[i];
    }
    const int ret = usrsctp_setsockopt(
        socket_, IPPROTO_SCTP, SCTP_RESET_STREAMS,
        srs, static_cast<socklen_t>(len));
    if (ret == 0) {
        return true;
    }
    if (errno == EINPROGRESS || errno == EALREADY) {
        for (const auto sid : streams) {
            if (std::find(pending_reset_streams_.begin(),
                          pending_reset_streams_.end(), sid) ==
                pending_reset_streams_.end()) {
                pending_reset_streams_.push_back(sid);
            }
        }
        return true;
    }
    XRTC_LOGW("sctp: SCTP_RESET_STREAMS count=%zu failed errno=%d",
              streams.size(), errno);
    return false;
}

bool SctpSession::ResetStream(std::uint16_t stream_id) {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    return SendResetStreamsLocked({stream_id});
}

void SctpSession::FlushPendingStreamResets() {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    if (pending_reset_streams_.empty() || socket_ == nullptr || closed_) {
        return;
    }
    std::vector<std::uint16_t> batch;
    batch.swap(pending_reset_streams_);
    SendResetStreamsLocked(batch);
}

int SctpSession::OutboundPacket(void* addr,
                                void* data,
                                std::size_t length,
                                std::uint8_t /*tos*/,
                                std::uint8_t /*set_df*/) {
    // 可能由 usrsctp 内部定时器线程触发，addr 是 association 缓存的 gate
    // 裸指针；必须经注册表保活，会话已关闭时直接丢弃。
    if (data == nullptr) {
        return -1;
    }
    OutboundFn outbound;
    auto gate = AcquireGate(addr, nullptr, &outbound);
    if (gate == nullptr || !outbound) {
        return -1;
    }
    // usrsctp retains ownership of data and frees it after this callback.
    const bool ok = outbound(static_cast<const std::uint8_t*>(data),
                             static_cast<std::uint32_t>(length));
    ReleaseGate(gate);
    return ok ? 0 : -1;
}

int SctpSession::InboundPacket(struct socket* /*sock*/,
                               union sctp_sockstore /*addr*/,
                               void* data,
                               std::size_t length,
                               struct sctp_rcvinfo rcv,
                               int flags,
                               void* ulp_info) {
    auto* self = static_cast<SctpSession*>(nullptr);
    // ulp_info 为 gate 裸指针（Close 已先置 nullptr，新通知直接丢弃）。
    if (ulp_info == nullptr) {
        if (data != nullptr) free(data);
        return 1;
    }
    auto gate = AcquireGate(ulp_info, &self, nullptr);
    if (gate == nullptr || self == nullptr) {
        if (data != nullptr) free(data);
        return 1;
    }

    auto* bytes = static_cast<std::uint8_t*>(data);
    if ((flags & MSG_NOTIFICATION) != 0) {
        if (bytes != nullptr && length >= 8u) {  // sctp_notification header
            const auto* notification =
                reinterpret_cast<const union sctp_notification*>(bytes);
            if (notification->sn_header.sn_type == SCTP_ASSOC_CHANGE &&
                length >= sizeof(sctp_assoc_change)) {
                const auto state = notification->sn_assoc_change.sac_state;
                if (state == SCTP_COMM_UP) {
                    XRTC_LOGI("sctp: association established");
                    if (self->on_association_up_) self->on_association_up_();
                } else if (state == SCTP_COMM_LOST ||
                           state == SCTP_CANT_STR_ASSOC) {
                    // 超长中断超过 SCTP 心跳/重传阈值，关联不可恢复：显式上抛，
                    // 由 DataChannelManager 把通道标记 Closed（不再静默挂死）。
                    XRTC_LOGW("sctp: association lost, sac_state=%u",
                              static_cast<unsigned>(state));
                    if (self->on_association_down_) {
                        self->on_association_down_();
                    }
                }
            } else if (notification->sn_header.sn_type == SCTP_STREAM_RESET_EVENT &&
                       length >= sizeof(sctp_stream_reset_event)) {
                const auto& ev = notification->sn_strreset_event;
                const std::uint16_t ev_flags = ev.strreset_flags;
                if ((ev_flags & (SCTP_STREAM_RESET_DENIED |
                                 SCTP_STREAM_RESET_FAILED)) != 0) {
                    XRTC_LOGW("sctp: stream reset denied/failed flags=0x%x",
                              static_cast<unsigned>(ev_flags));
                } else {
                    const std::size_t hdr_len = sizeof(sctp_stream_reset_event);
                    const std::size_t total_len = std::min<std::size_t>(
                        ev.strreset_length, length);
                    const std::size_t num_streams =
                        total_len > hdr_len
                            ? (total_len - hdr_len) / sizeof(std::uint16_t)
                            : 0;
                    if ((ev_flags & SCTP_STREAM_RESET_INCOMING_SSN) != 0) {
                        for (std::size_t i = 0; i < num_streams; ++i) {
                            const std::uint16_t sid = ev.strreset_stream_list[i];
                            XRTC_LOGD("sctp: incoming stream reset sid=%u", sid);
                            {
                                std::lock_guard<std::recursive_mutex> lk(self->mu_);
                                self->rx_fragments_.erase(sid);
                            }
                            if (self->on_stream_reset_) {
                                self->on_stream_reset_(sid);
                            }
                        }
                    }
                    if ((ev_flags & SCTP_STREAM_RESET_OUTGOING_SSN) != 0) {
                        self->FlushPendingStreamResets();
                    }
                }
            }
        }
        if (data != nullptr) free(data);
        ReleaseGate(gate);
        return 1;
    }

    const auto ppid = ntohl(rcv.rcv_ppid);
    const bool is_eor = (flags & MSG_EOR) != 0;
    std::vector<std::uint8_t> assembled;
    std::uint32_t assembled_ppid = ppid;
    bool use_assembled = false;
    bool ready_to_dispatch = false;
    {
        std::lock_guard<std::recursive_mutex> lk(self->mu_);
        auto it = self->rx_fragments_.find(rcv.rcv_sid);
        if (is_eor && it == self->rx_fragments_.end()) {
            // 单 chunk 完整消息快速路径：零拷贝直派。
            ready_to_dispatch = true;
        } else if (bytes != nullptr) {
            auto& frag = (it != self->rx_fragments_.end())
                ? it->second
                : self->rx_fragments_[rcv.rcv_sid];
            if (frag.data.empty()) {
                frag.ppid = ppid;
            }
            if (frag.data.size() + length > kMaxSctpReassemblyBytes) {
                XRTC_LOGW("sctp: stream=%u message exceeds %zu bytes, dropping",
                          rcv.rcv_sid, kMaxSctpReassemblyBytes);
                self->rx_fragments_.erase(rcv.rcv_sid);
            } else {
                frag.data.insert(frag.data.end(), bytes, bytes + length);
                if (is_eor) {
                    assembled_ppid = frag.ppid;
                    assembled = std::move(frag.data);
                    self->rx_fragments_.erase(rcv.rcv_sid);
                    use_assembled = true;
                    ready_to_dispatch = true;
                }
            }
        }
    }

    if (ready_to_dispatch) {
        if (use_assembled) {
            self->DispatchCompleteMessage(rcv.rcv_sid, assembled_ppid,
                                          assembled.data(), assembled.size());
        } else {
            self->DispatchCompleteMessage(rcv.rcv_sid, ppid, bytes, length);
        }
    }

    if (data != nullptr) free(data);
    ReleaseGate(gate);
    return 1;
}

void SctpSession::DispatchCompleteMessage(std::uint16_t sid,
                                          std::uint32_t ppid,
                                          const std::uint8_t* bytes,
                                          std::size_t length) {
    if (ppid == kPpidDcep && bytes != nullptr) {
        if (length >= 12 && bytes[0] == kDcepOpen) {
            const bool ordered = (bytes[1] & 0x80u) == 0;
            const std::uint16_t label_len = ReadU16(bytes + 8);
            if (12u + label_len <= length) {
                SendDcepAck(sid);
                if (on_open_) {
                    on_open_(sid,
                             std::string(reinterpret_cast<const char*>(bytes + 12),
                                         label_len),
                             ordered);
                }
            }
        } else if (length >= 1 && bytes[0] == kDcepAck) {
            XRTC_LOGD("sctp: DCEP ack stream=%u", sid);
            if (on_ack_) {
                on_ack_(sid);
            }
        }
    } else if (ppid == kPpidString || ppid == kPpidBinary) {
        if (on_message_) {
            on_message_(sid, ppid == kPpidBinary, bytes,
                        static_cast<std::uint32_t>(length));
        }
    }
}

}  // namespace xrtc
