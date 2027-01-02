// xrtc 对外接口
//
// 能力范围：
//  - 1 路或多路音视频（H.264 + Opus），支持双向收发
//  - 数据通道（DataChannel）
//  - 仅 UDP 传输（ICE/STUN，无 TURN/TCP）
//
// 信令说明：xrtc 不提供信令通道。offer/answer 以 SDP 文本（std::string）
// 经 CreateOffer/CreateAnswer 产出、SetLocalDescription/SetRemoteDescription
// 喂入；ICE 候选经 OnIceCandidate 回调产出、AddIceCandidate 喂入。
// 信令的传输（HTTP/WebSocket/自定义协议等）由应用自行完成。
//
// 线程模型：所有回调（OnIceCandidate / OnConnectionStateChange / OnTrack /
// OnFrame / DataChannel 回调等）都在库内部线程上触发，回调内可安全调用
// 本接口的任何方法；耗时操作请自行投递到应用线程。
//
// 生命周期：PeerConnection / MediaTrack / RtpTransceiver / DataChannel
// 均以 std::shared_ptr 共享持有；PeerConnection::Close() 后，轨道写帧安全
// 返回 false，回调不再触发。

#ifndef XRTC_XRTC_API_H_
#define XRTC_XRTC_API_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace xrtc {

// ============================================================================
// 公开类型定义
// ============================================================================

// ---- 媒体轨道 ----

// 媒体轨道类型
enum class MediaTrackKind {
    kAudio,
    kVideo
};

// Transceiver 方向（对应 WebRTC RTCRtpTransceiverDirection）
enum class RtpTransceiverDirection {
    kSendRecv,
    kSendOnly,
    kRecvOnly,
    kInactive
};

// 帧结构（应用层喂给本地 MediaTrack::WriteFrame 的编码后帧；
// 接收侧组帧完成后也通过该结构经 OnFrameCallback 上抛）。
//
// 字段说明：
//   - data/size：编码帧字节（H.264 Annex-B 字节流；Opus 单帧裸数据）。
//     发送侧：调用方拥有；WriteFrame 返回前完成读取。
//     接收侧：xrtc 内部持有的临时缓冲；回调返回后即失效，用户需自行拷贝。
//   - timestamp：采集/播放时间戳，单位毫秒。
//     发送侧 = 采集时间戳（单调毫秒）。0（推荐）= 库内部按 WebRTC 风格生成
//     （随机初始偏移 + 单调时钟推进，音频按 duration 采样数精确累进）；
//     非 0 = 以该值为采集时刻，库内部按协商时钟速率换算为 RTP 时间戳
//     （首帧为时间轴原点 + 随机初始偏移），调用方须保证单调非递减。
//     接收侧 = 该帧的播放时间戳（流内单调毫秒，由收到的 RTP 时间戳换算），
//     用于 A/V 同步与帧序判定。
//   - duration：帧时长（ms）。仅发送侧音频需要，供内部时间轴按采样数
//     累进；视频与接收侧可为 0。
//   - kind / ssrc / payload_type：接收侧附加上下文，发送侧可保持默认值。
struct Frame {
    uint64_t timestamp = 0;
    uint64_t duration = 0;
    const uint8_t* data = nullptr;
    uint32_t size = 0;
    bool is_keyframe = false;

    // 接收侧附加上下文（发送侧可忽略）。
    MediaTrackKind kind = MediaTrackKind::kVideo;
    uint32_t ssrc = 0;
    uint8_t  payload_type = 0;
};

// Simulcast 发送层参数：单层的 rid 与码率/分辨率配置（对应 WebRTC 发送编码
// 参数的字段子集）。多层时下标即 spatial layer：0 为最低档，逐层升高。
struct SimulcastLayerParameters {
    // RFC 8853 rid 标识（如 "0"/"1"/"2"）；为空时库内按下标生成。
    std::string rid;
    // 该层码率下限（bps）：层间带宽分配的砍层线——本层分不到 min 时
    // 暂停该层（见 simulcast-design.md 阶段二）。0 = 无下限（永不砍）。
    uint32_t min_bitrate_bps = 0;
    // 该层码率上限（bps）；0 = 不限（仍受传输总上限约束）。
    uint32_t max_bitrate_bps = 0;
    // 该层常态目标码率（bps）：带宽充足时本层分配到的基准值，也是砍层后
    // 恢复判定（余量 ≥ target×1.2 持续 3s）的基准。0 = 取 (min+max)/2。
    uint32_t target_bitrate_bps = 0;
    // 相对采集分辨率的缩小倍数（如 720p 采集下 4.0 ≈ 180p）；仅作
    // 应用参考，库不据此缩放（编码分辨率由应用自行控制）。
    double scale_resolution_down_by = 1.0;
};

// Simulcast 发送轨单层下发状态（SimulcastRateAllocator 输出，索引即
// spatial layer）。active=false 时库内暂停该层发送流，应用应同步暂停该层
// 编码；active 由 false 转 true 时应用恢复编码并保证首帧为 IDR。
// 注：该层 NACK 重传令牌桶由库内部按比例拆分并配置到发送流，不外露。
struct SimulcastLayerUpdate {
    bool active = false;          // 该层是否存活
    uint32_t bitrate_bps = 0;     // 该层编码器目标码率（存活层）
};

// Transceiver 初始化参数（对应 WebRTC RTCRtpTransceiverInit；
// direction 缺省 sendrecv，与 WebRTC addTransceiver 一致）
struct RtpTransceiverInit {
    RtpTransceiverDirection direction = RtpTransceiverDirection::kSendRecv;
    std::string stream_id;
    std::string track_id;
    // 视频 simulcast 发送层（≥2 层时生效）：本 transceiver 按层数创建
    // 多条独立发送流（各自 SSRC/RTX/NACK），offer 中声明 RFC 8853
    // rid/simulcast/ssrc-group:SIM。空 = 单流（默认，行为不变）。
    // 仅视频且方向含发送时有效；音频与接收方向忽略。
    std::vector<SimulcastLayerParameters> send_layers;
};

// 每轨码率配置：min/max 与 bitrate_priority（对应 WebRTC 发送编码参数的
// 字段子集）。供 RtpTransceiver::SetBitrateConfig 使用；内部 BitrateAllocator 据此把
// GCC 总目标码率拆分到各发送轨。
struct RtpBitrateConfig {
    // 该轨保底码率（bps）；0 = 库默认（音频 64k / 视频 30k）。
    uint32_t min_bitrate_bps = 0;
    // 该轨码率上限（bps）；0 = 不限（仍受传输总上限约束）。
    // 固定码率轨（如 CBR 音频）应把 min/max 设为同一实际编码码率。
    uint32_t max_bitrate_bps = 0;
    // WebRTC bitrate_priority 语义：剩余带宽按优先级比例分配；<=0 按 1.0。
    double bitrate_priority = 1.0;
};

using OnFrameCallback = std::function<void(const Frame& frame)>;

// ---- 数据通道 ----

enum class DataChannelState {
    kConnecting,
    kOpen,
    kClosing,
    kClosed
};

// CreateDataChannel 的可选参数。
struct DataChannelInit {
    bool ordered = true;        // 是否保序交付（true=有序流，false=乱序流，发送端置 SCTP_UNORDERED）
    uint16_t id = 0;            // negotiated=true 时指定的 SCTP 流 id，两端需一致
    bool negotiated = false;    // true=外部协商（用 id，不发 DCEP OPEN）；false=内部协商（自动分配 id）
    // 注：v1 不支持 PR-SCTP（maxRetransmits / maxPacketLifeTime），发送端恒为可靠传输。
};

struct DataChannelMessage {
    const uint8_t* data = nullptr;
    uint32_t size = 0;
    bool binary = false;
};

// ---- 会话描述 ----

// SDP 类型
enum class SdpType {
    kOffer,
    kAnswer
};

// ---- 连接 ----

// PeerConnection 聚合状态
enum class PeerConnectionState {
    kNew,
    kConnecting,
    kConnected,
    kDisconnected,
    kFailed,
    kClosed
};

// ICE 传输策略（当前无 TURN，仅 kAll）。
enum class IceTransportPolicy {
    kAll
};

// 候选协议（当前仅 UDP）。
enum class CandidateProtocol {
    kUdp
};

enum class RtcStatsType {
    kCandidatePair,
    kOutboundRtp,
    kInboundRtp,
    kRemoteInboundRtp,
    kTransport,
    kDataChannel
};

// ICE 服务器配置
struct IceServer {
    std::string url;          // e.g. "stun:stun.l.google.com:19302"
    std::string username;
    std::string credential;
};

// RTC 配置。仅 UDP（IPv4/IPv6 dual-stack），不出现 TCP 相关字段。
struct RtcConfiguration {
    IceTransportPolicy ice_transport_policy = IceTransportPolicy::kAll;
    std::vector<IceServer> ice_servers;
    // GCC 发送带宽总探测范围（bps）；0 = 库默认（min 30k / start 300k /
    // max 10M）。对应 WebRTC BitrateConstraints 的 min/start/max。
    uint32_t send_bitrate_min_bps = 0;
    uint32_t send_bitrate_start_bps = 0;
    uint32_t send_bitrate_max_bps = 0;
};

// ICE 候选结构（本地候选回调使用）
struct IceCandidate {
    std::string foundation;
    uint32_t component = 1;
    CandidateProtocol protocol = CandidateProtocol::kUdp;
    uint32_t priority = 0;
    std::string address;
    uint16_t port = 0;
    std::string type;   // "host" / "srflx" / "prflx"
    std::string sdp_mid;
    uint16_t sdp_mline_index = 0;
};

// 本地 ICE 候选回调。
using OnIceCandidateCallback = std::function<void(const IceCandidate& candidate)>;
// 连接状态变化回调。
using OnConnectionStateChangeCallback = std::function<void(PeerConnectionState state)>;
// GCC 目标码率更新回调。
using OnTargetBitrateChangeCallback = std::function<void(uint32_t bitrate_bps)>;

// 远端关键帧请求（RTCP PLI/FIR）：media_ssrc 为被请求的本端发送流 SSRC。
using OnKeyFrameRequestedCallback =
    std::function<void(MediaTrackKind kind, uint32_t media_ssrc)>;

struct RtcStats {
    RtcStatsType type = RtcStatsType::kTransport;
    std::string id;
    uint64_t timestamp_ms = 0;
    MediaTrackKind kind = MediaTrackKind::kVideo;
    uint32_t ssrc = 0;
    uint64_t packets_sent = 0;
    uint64_t bytes_sent = 0;
    uint64_t packets_received = 0;
    uint64_t bytes_received = 0;
    uint32_t packets_lost = 0;
    uint8_t fraction_lost = 0;
    uint32_t highest_sequence = 0;
    double jitter = 0.0;
    uint32_t rtt_ms = 0;
    uint32_t nack_count = 0;
    uint64_t nack_sent = 0;
    uint64_t nack_received = 0;
    uint64_t retransmitted_packets = 0;
    uint64_t retransmit_cache_misses = 0;
    uint64_t retransmit_throttled = 0;
    uint32_t pli_count = 0;
    DataChannelState data_channel_state = DataChannelState::kClosed;
    // ---- RTCP XR 风格的细粒度 QoS（窗口级指标，非会话累计）----
    // 最近一个统计窗口（与质量评估窗口一致，默认 2s）的区间丢包率（0.0~1.0）：
    // kInboundRtp 取本地接收序列统计，kRemoteInboundRtp 取远端 RR fraction_lost。
    double window_packet_loss = 0.0;
    // 窗口内累计乱序包数（序号小于已见最大序号的有效媒体包）。
    uint64_t window_packets_disordered = 0;
    // 窗口内被 JitterBuffer 丢弃的过期/缺帧 RTP 包数（卡顿/花屏的直接前因）。
    uint64_t window_packets_dropped = 0;
    // 窗口内实际收到的媒体包数（含重传补齐，不含 PT/SSRC 拒绝包）。
    uint64_t window_packets_received = 0;
    // 抖动（毫秒）：RTCStats jitter 字段为 RTP 时钟单位的累计估计，本字段
    // 统一换算为毫秒，便于跨音视频轨道比较与质量分档。
    double jitter_ms = 0.0;
};

// ============================================================================
// 内存统计（编译开关 XRTC_MEM_TRACK；实现见 net/mem_track.h）
// ============================================================================

/// @brief 内存统计快照。
/// @details 统计的是分配「请求字节」，不含 malloc 元数据、对齐舍入、空闲
/// 缓存与碎片，也不含线程栈与代码段，进程 RSS 会高于该值。
struct XrtcMemStats {
    bool enabled = false;             ///< 统计是否开启（XRTC_MEM_TRACK 编译）
    // ---- C++ 桶：全局 operator new/delete 拦截（进程级；xrtc 占绝对大头）----
    uint64_t cxx_live_bytes = 0;      ///< 当前存活请求字节
    uint64_t cxx_peak_bytes = 0;      ///< 峰值请求字节
    uint64_t cxx_alloc_calls = 0;     ///< 累计分配次数
    uint64_t cxx_free_calls = 0;      ///< 累计释放次数（alloc-free ≈ 存活块数）
    // ---- C 桶：--wrap=malloc/calloc/realloc/free 拦截（GNU ld，覆盖
    // mbedtls/libsrtp/usrsctp；未启用 --wrap 的平台恒为 0）----
    uint64_t c_live_bytes = 0;
    uint64_t c_peak_bytes = 0;
    uint64_t c_alloc_calls = 0;
    uint64_t c_free_calls = 0;
};

// ============================================================================
// 全局初始化 / 版本
// ============================================================================

/// @brief 日志严重级别，数值越大表示越严重。
enum class XrtcLogLevel : int {
    kVerbose = 1,
    kDebug   = 2,
    kInfo    = 3,
    kWarn    = 4,
    kError   = 5,
    kFatal   = 6,
    kSilent  = 7,
};

/// @brief 已格式化日志行（含时间戳、级别、调用点，以 '\n' 结尾）。
using LogSinkCallback =
    std::function<void(XrtcLogLevel level, std::string_view formatted_line)>;

/// @brief xrtc 库的进程级生命周期管理器。
/// @note 使用任何其它接口前必须调用 Init；所有 xrtc 实例销毁后再调用 Deinit。
class Library {
 public:
    /// @brief 初始化网络、密码学和 SRTP 全局资源。
    /// @return 初始化成功或已初始化时返回 true。
    static bool Init();

    /// @brief 释放由 Init 建立的进程级资源。
    /// @pre 不再有存活的 xrtc 对象或后台任务。
    static void Deinit();

    /// @brief 获取静态版本字符串，格式为 "x.y.z"。
    static const char* GetVersion();

    /// @brief 设置全局最低日志输出级别（默认 kInfo）。
    static void SetLogLevel(XrtcLogLevel level);

    /// @brief 接管日志输出；回调在库后台日志线程上触发，可做 IO（写文件等）。
    /// @note 传入 nullptr 恢复默认输出（Warn 及以上到 stderr，其余到 stdout）。
    static void SetLogSink(LogSinkCallback cb);

    /// @brief 读取内存统计快照（线程安全）。
    /// @details enabled=false 表示未开启统计；需以 XRTC_MEM_TRACK 编译
    /// （xrtc_native CMake 选项 / demo_ipc 的 MEM_TRACK=1），统计口径与精度
    /// 说明见 net/mem_track.h 与 XrtcMemStats。
    static XrtcMemStats GetMemStats();

 private:
    Library() = delete;
};

// ============================================================================
// 公开接口（纯虚；实例由库创建，经 std::shared_ptr 交付）
// ============================================================================

/// @brief 编码媒体帧的发送或接收轨道，对应 WebRTC MediaStreamTrackInterface。
/// @details 本地轨由 CreateLocalTrack 创建并通过 WriteFrame 喂入编码帧；远端轨在
///          SDP 协商期间创建，经 SetOnTrackCallback 交付并通过 SetOnFrame 收帧。
class MediaTrack {
 public:
    virtual ~MediaTrack() = default;

    /// @brief 获取轨道媒体种类。
    virtual MediaTrackKind Kind() const = 0;
    /// @brief 获取轨道标识；远端轨优先使用 SDP msid 的 track id。
    virtual const std::string& Id() const = 0;
    /// @brief 获取所属媒体流标识。
    virtual std::string StreamId() const = 0;
    /// @brief 返回 true 表示这是接收远端媒体的轨道。
    virtual bool IsRemote() const = 0;

    /// @brief 发送一个编码帧。
    /// @param frame H.264 Annex-B 或单帧 Opus 数据；调用返回前会完成读取。
    /// @return 成功交给发送管线返回 true；远端轨、未挂接到 PeerConnection 或发送失败时返回 false。
    /// @note simulcast 轨上等价于 WriteFrameToLayer(frame, 0)。
    virtual bool WriteFrame(const Frame& frame) = 0;

    /// @brief 向指定 simulcast 层发送一个编码帧。
    /// @param spatial_layer 层下标（0 = 最低档），须小于 AddTransceiver 时
    ///        send_layers 的层数；各层应喂入对应分辨率的编码帧。
    /// @return 层不存在、远端轨或未挂接时返回 false。单流轨仅接受层 0。
    virtual bool WriteFrameToLayer(const Frame& frame,
                                   uint32_t spatial_layer) = 0;

    /// @brief 设置远端轨的组帧回调。
    /// @param cb 回调在内部 TaskQueue 线程执行；Frame::data 仅在回调期间有效。
    /// @note 对本地轨调用无效果；传入空回调会取消现有回调。
    virtual void SetOnFrame(OnFrameCallback cb) = 0;

 protected:
    MediaTrack() = default;
    MediaTrack(const MediaTrack&) = delete;
    MediaTrack& operator=(const MediaTrack&) = delete;
};

/// @brief Unified Plan 的一个 m-line，承载本地与远端媒体轨。
/// @details Direction 是本端意愿方向，CurrentDirection 是最近一次 SDP 协商结果。
class RtpTransceiver {
 public:
    virtual ~RtpTransceiver() = default;

    virtual MediaTrackKind Kind() const = 0;
    /// @brief 获取本端意愿方向。
    virtual RtpTransceiverDirection Direction() const = 0;
    /// @brief 获取协商方向；未完成协商时返回 kInactive。
    virtual RtpTransceiverDirection CurrentDirection() const = 0;
    /// @brief 获取协商得到的 m-line mid；协商前为空。
    virtual std::string Mid() const = 0;
    /// @brief 获取本地发送轨；不存在时返回 nullptr。
    virtual std::shared_ptr<MediaTrack> LocalTrack() const = 0;
    /// @brief 获取远端接收轨；不存在时返回 nullptr。
    virtual std::shared_ptr<MediaTrack> RemoteTrack() const = 0;

    /// @brief 设置该轨的码率配置（min/max/priority），运行中可改并立即
    /// 触发带宽重分配。仅对发送方向有意义。
    virtual void SetBitrateConfig(const RtpBitrateConfig& config) = 0;
    /// @brief 获取最近一次设置的码率配置（未设置时为全默认值）。
    virtual RtpBitrateConfig BitrateConfig() const = 0;
    /// @brief 设置「编码器就绪」码率回调：GCC 总目标经内部 BitrateAllocator
    /// 分配到本轨后的目标码率（bps），可直接设置到编码器。在用户任务队列
    /// 异步执行；仅发送方向会触发。
    virtual void SetOnEncoderBitrateCallback(
        std::function<void(uint32_t bitrate_bps)> cb) = 0;
    /// @brief 设置 simulcast 层状态回调：视频轨配了 ≥2 个发送层时，轨级
    /// 分配结果经层间分配器（低层优先、min 砍层线、滞回恢复）转为各层
    /// {active, bitrate_bps}（索引即 spatial layer）。在用户任务队列异步
    /// 执行；单流轨不触发（用 SetOnEncoderBitrateCallback）。各层 NACK
    /// 重传令牌桶由库内部按比例拆分并配置到发送流，不随本回调外露。
    virtual void SetOnSimulcastLayerCallback(
        std::function<void(const std::vector<SimulcastLayerUpdate>&)> cb) = 0;

 protected:
    RtpTransceiver() = default;
    RtpTransceiver(const RtpTransceiver&) = delete;
    RtpTransceiver& operator=(const RtpTransceiver&) = delete;
};

/// @brief SCTP over DTLS 数据通道。
/// @details 实例由 CreateDataChannel 创建，或通过 SetOnDataChannelCallback 接收远端通道。
class DataChannel {
 public:
    using OnOpenCallback = std::function<void()>;
    using OnMessageCallback = std::function<void(const DataChannelMessage& message)>;
    using OnCloseCallback = std::function<void()>;

    virtual ~DataChannel() = default;

    /// @brief 获取 DCEP label。
    virtual const std::string& Label() const = 0;
    /// @brief 获取 SCTP stream id。
    virtual std::uint16_t Id() const = 0;
    /// @brief 获取当前通道状态。
    virtual DataChannelState State() const = 0;
    virtual std::uint64_t MessagesSent() const = 0;
    virtual std::uint64_t BytesSent() const = 0;
    virtual std::uint64_t MessagesReceived() const = 0;
    virtual std::uint64_t BytesReceived() const = 0;

    /// @brief 设置 association/DCEP 建立后的打开回调。
    virtual void SetOnOpen(OnOpenCallback cb) = 0;
    /// @brief 设置入站消息回调；消息数据仅在回调期间有效。
    virtual void SetOnMessage(OnMessageCallback cb) = 0;
    /// @brief 设置关闭回调；Close 期间已入队的关闭通知会被排空执行。
    virtual void SetOnClose(OnCloseCallback cb) = 0;

    /// @brief 发送 UTF-8 文本消息；仅 kOpen 状态可成功。
    /// @note 单条消息建议 ≤ 256 KiB（与本端公告的 a=max-message-size 一致）；
    ///       超过底层 SCTP 承载能力时返回 false，超大内容请自行分片。
    virtual bool SendText(const std::string& text) = 0;
    /// @brief 发送二进制消息；data 为 nullptr 或 size 为 0 时返回 false。
    /// @note 单条消息建议 ≤ 256 KiB（与本端公告的 a=max-message-size 一致）；
    ///       超过底层 SCTP 承载能力时返回 false，超大内容请自行分片。
    virtual bool SendBinary(const std::uint8_t* data, std::uint32_t size) = 0;

    /// @brief 关闭单条数据通道（幂等）。
    /// @details 立即将本地状态置为 kClosed 并从流注册表注销该 stream id（调用返回后
    ///          即可用同 id 重建 negotiated 通道）；若 SCTP association 已建立，异步
    ///          发送 RFC 6525 出向 stream reset 使同 id 复用时 SSN 归零，并通过用户回调
    ///          线程触发 OnClose。不影响同一 PeerConnection 上的其他数据通道与音视频流。
    virtual void Close() = 0;

 protected:
    DataChannel() = default;
    DataChannel(const DataChannel&) = delete;
    DataChannel& operator=(const DataChannel&) = delete;
};

/// @brief WebRTC 风格连接会话接口。
/// @details 使用 Unified Plan：本地轨经 CreateLocalTrack 和 AddTrack 挂接；远端轨在
///          SetRemoteDescription 期间通过 SetOnTrackCallback 逐条交付。
class PeerConnection {
 public:
    /// @brief 创建未初始化的 PeerConnection 实例。
    static std::shared_ptr<PeerConnection> Create();

    virtual ~PeerConnection() = default;

    /// @brief 分配 ICE、DTLS、RTCP 与回调队列等运行时资源。
    /// @return 初始化成功时返回 true；失败原因写入日志。
    virtual bool Init(const RtcConfiguration& config) = 0;

    /// @brief 生成本地 offer SDP，不执行信令传输。
    virtual bool CreateOffer(std::string* out_sdp) = 0;
    /// @brief 根据已设置的远端 offer 生成本地 answer SDP。
    virtual bool CreateAnswer(std::string* out_sdp) = 0;
    /// @brief 保存本地 SDP 并设置 ICE controlling 角色。
    virtual bool SetLocalDescription(SdpType type, const std::string& sdp) = 0;
    /// @brief 解析远端 SDP，配置 ICE/DTLS 并建立或匹配 transceiver。
    virtual bool SetRemoteDescription(SdpType type, const std::string& sdp) = 0;
    /// @brief 读取已设置的本地描述；尚未设置时返回 false。
    virtual bool GetLocalDescription(SdpType* type, std::string* sdp) const = 0;

    /// @brief 创建用于喂入编码帧的本地轨。
    /// @param track_id 应用标识，会写入 SDP msid。
    virtual std::shared_ptr<MediaTrack> CreateLocalTrack(
        MediaTrackKind kind, const std::string& track_id) = 0;

    /// @brief 将本地轨挂接到 transceiver；必要时创建新的 sendrecv transceiver。
    /// @return 挂接后的 transceiver；传入远端轨或无效轨时返回 nullptr。
    virtual std::shared_ptr<RtpTransceiver> AddTrack(
        std::shared_ptr<MediaTrack> local_track, const std::string& stream_id) = 0;

    /// @brief 替换 mid 对应的本地轨，保留 transceiver、sender 和 SSRC。
    virtual bool ReplaceTrack(const std::string& mid,
                              std::shared_ptr<MediaTrack> local_track) = 0;
    /// @brief 移除 mid 对应的本地轨并回收发送引擎；后续可重新 AddTrack。
    virtual bool RemoveTrack(const std::string& mid) = 0;

    /// @brief 创建指定方向的 transceiver；recvonly 可用于纯拉流端。
    virtual std::shared_ptr<RtpTransceiver> AddTransceiver(
        MediaTrackKind kind, const RtpTransceiverInit& init) = 0;

    /// @brief 按 m-line 顺序返回全部 transceiver 的快照。
    virtual std::vector<std::shared_ptr<RtpTransceiver>> GetTransceivers() const = 0;

    /**
     * @brief 喂入远端 ICE 候选（WebRTC 风格字符串接口）。
     * @param candidate_sdp 信令透传的候选文本，容忍三种形态：
     *        "a=candidate:..." / "candidate:..." / 裸值 "<foundation> <comp> udp ..."
     * @return 解析失败（非 UDP、字段不全、地址非法等）或 ICE 未初始化时 false
     * @note BUNDLE 下 sdpMid/sdpMLineIndex 无实际意义，无需提供；
     *       行尾 \r\n 与多余空白会被忽略
     *
     * 示例（信令收到什么就传什么，无需拆字段）：
     * @code
     *   // 对端经信令发来的候选文本
     *   pc->AddIceCandidate(
     *       "candidate:842163049 1 udp 1677729535 192.168.1.2 53550 typ host");
     * @endcode
     */
    virtual bool AddIceCandidate(const std::string& candidate_sdp) = 0;

    /// @brief 设置本地 ICE 候选回调；候选由应用经自身信令通道发送。
    virtual void SetOnIceCandidateCallback(OnIceCandidateCallback callback) = 0;
    /// @brief 设置连接状态迁移回调，在用户任务队列异步执行。
    virtual void SetOnConnectionStateChangeCallback(
        OnConnectionStateChangeCallback callback) = 0;
    /// @brief 设置 GCC 拥塞控制的目标码率更新回调，在用户任务队列异步执行。
    virtual void SetOnTargetBitrateChangeCallback(
        OnTargetBitrateChangeCallback callback) = 0;
    /// @brief 设置远端关键帧请求（PLI/FIR）回调，在用户任务队列异步执行。
    /// @details 远端（含 SFU 转发）请求本端立即产出 IDR 时触发，仅发送方向
    ///          且 SSRC 匹配到本地发送流时回调。应用应让编码器在下一帧强制
    ///          输出关键帧；未设置时请求仅计入 GetStats 的 pli_count。
    virtual void SetOnKeyFrameRequestedCallback(
        OnKeyFrameRequestedCallback callback) = 0;
    /// @brief 告知拥塞控制当前编码器目标码率（各发送流之和，bps）。
    /// @details GCC 据此判定应用受限区域（ALR）并调度带宽探测；编码器码率
    /// 调整（含响应 OnTargetBitrateChangeCallback 的重配）后应同步调用。
    /// @note 使用轨级分配（SetOnEncoderBitrateCallback）时无需调用：内部
    /// 会在每次分配后自动回写分配和，手动值会被下次分配覆盖。
    virtual void SetDesiredSendBitrate(std::uint32_t bitrate_bps) = 0;
    /// @brief 运行时调整 GCC 发送带宽总探测范围（bps）；传 0 的维保持不变。
    /// @details 对应 RtcConfiguration 的 send_bitrate_min/max_bps；初始码率
    /// 只在构造时生效，不可运行时调整。
    virtual void SetSendBitrateLimits(std::uint32_t min_bps,
                                      std::uint32_t max_bps) = 0;

    /// @brief 设置远端轨回调。
    /// @note 回调时 tx->RemoteTrack() 已就绪，可立即设置帧回调。
    virtual void SetOnTrackCallback(
        std::function<void(std::shared_ptr<RtpTransceiver>)> cb) = 0;

    /// @brief 创建本地 DataChannel；SCTP association 就绪后自动通过 DCEP 打开。
    virtual std::shared_ptr<DataChannel> CreateDataChannel(
        const std::string& label, const DataChannelInit& init) = 0;
    /// @brief 设置远端 DataChannel 创建回调。
    virtual void SetOnDataChannelCallback(
        std::function<void(std::shared_ptr<DataChannel>)> callback) = 0;

    /// @brief 返回当前统计快照；时间戳采用 wall clock 毫秒。
    virtual std::vector<RtcStats> GetStats() const = 0;

    /// @brief 幂等关闭连接并停止内部工作线程。
    /// @note 已排队的 kClosed 与 DataChannel 关闭回调会在队列退出前执行。
    virtual void Close() = 0;

    /// @brief 无锁读取当前聚合连接状态。
    virtual PeerConnectionState GetConnectionState() const = 0;

 protected:
    PeerConnection() = default;
    PeerConnection(const PeerConnection&) = delete;
    PeerConnection& operator=(const PeerConnection&) = delete;
};

}  // namespace xrtc

#endif  // XRTC_XRTC_API_H_
