// xrtc.h — xrtc_device 公开头文件。
//
// 提供进程级生命周期/日志/内存统计、PeerConnection 音视频收发以及
// DataChannel（SCTP over DTLS，文本/二进制消息收发）C API。
// 线程模型：所有用户回调在库内部线程触发，回调内可安全重入本接口；
// 耗时操作请投递到应用线程。
// 生命周期：XrtcPeerConnection 由 xrtc_pc_create / xrtc_pc_destroy 配对管理；
// XrtcMediaTrack / XrtcRtpTransceiver / XrtcDataChannel 采用侵入式引用计数，
// create/add 返回 owned 引用，回调交付 borrowed 指针（跨回调持有须先 ref）。

#ifndef XRTC_H_
#define XRTC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ============================================================================
// 错误码（0 表示成功，负值为各类错误）
// ============================================================================

typedef enum XrtcError {
    XRTC_OK = 0,
    XRTC_ERR_INVALID = -1,   // 参数非法
    XRTC_ERR_FAILED = -2,    // 运行时错误
    XRTC_ERR_NOT_AVAIL = -3, // 资源不可用
    XRTC_ERR_IGNORED = -4,   // 被忽略（如重复关闭）
} XrtcError;

// ============================================================================
// 日志
// ============================================================================

/// @brief 日志严重级别，数值越大表示越严重。
typedef enum XrtcLogLevel {
    XRTC_LOG_VERBOSE = 1,
    XRTC_LOG_DEBUG = 2,
    XRTC_LOG_INFO = 3,
    XRTC_LOG_WARN = 4,
    XRTC_LOG_ERROR = 5,
    XRTC_LOG_FATAL = 6,
    XRTC_LOG_SILENT = 7,
} XrtcLogLevel;

/// @brief 已格式化日志行回调；line 含时间戳/级别/调用点，以 '\n' 结尾。
/// 在库后台线程上触发，可做 IO（写文件等）。user 为注册时传入的指针。
typedef void (*XrtcLogSink)(XrtcLogLevel level, const char *line, void *user);

// ============================================================================
// 内存统计（构建开关 XRTC_MEM_TRACK；实现见 xrtc_c/util/mem_track.h）
// ============================================================================

/// @brief 内存统计快照。
/// @details 统计的是分配「请求字节」，不含 malloc 元数据、对齐舍入、空闲
/// 缓存与碎片，也不含线程栈与代码段，进程 RSS 会高于该值。
typedef struct XrtcMemStats {
    bool enabled;        // 统计是否开启（XRTC_MEM_TRACK 编译且链接 --wrap）
    uint64_t c_live;     // 当前存活请求字节
    uint64_t c_peak;     // 峰值请求字节
    uint64_t c_allocs;   // 累计分配次数
    uint64_t c_frees;    // 累计释放次数（allocs-frees ≈ 存活块数）
} XrtcMemStats;

// ============================================================================
// 进程级生命周期
// ============================================================================

/// @brief 初始化网络、日志等进程级资源。
/// @return 初始化成功或已初始化时返回 true。
bool xrtc_init(void);

/// @brief 释放 xrtc_init 建立的进程级资源。
/// @pre 不再有存活的 xrtc 对象或后台任务。
void xrtc_deinit(void);

/// @brief 获取静态版本字符串，格式为 "x.y.z"。
const char *xrtc_version(void);

/// @brief 设置全局最低日志输出级别（默认 XRTC_LOG_INFO）。
void xrtc_set_log_level(XrtcLogLevel level);

/// @brief 接管日志输出；传 NULL 恢复默认输出（WARN 及以上到 stderr，其余
/// 到 stdout）。
void xrtc_set_log_sink(XrtcLogSink cb, void *user);

/// @brief 读取内存统计快照（线程安全）。enabled=false 表示未开启统计。
XrtcMemStats xrtc_get_mem_stats(void);

// ============================================================================
// 媒体轨与收发器
// ============================================================================

typedef struct XrtcMediaTrack XrtcMediaTrack;
typedef struct XrtcRtpTransceiver XrtcRtpTransceiver;
typedef struct XrtcPeerConnection XrtcPeerConnection;
typedef struct XrtcDataChannel XrtcDataChannel;

/// @brief 媒体轨道类型。
typedef enum XrtcMediaKind {
    XRTC_MEDIA_AUDIO = 0,
    XRTC_MEDIA_VIDEO = 1,
} XrtcMediaKind;

/// @brief Transceiver 方向（对应 WebRTC RTCRtpTransceiverDirection；
/// 数值与内部 SDP 方向枚举一致）。
typedef enum XrtcTransceiverDirection {
    XRTC_DIRECTION_SENDRECV = 0,
    XRTC_DIRECTION_SENDONLY = 1,
    XRTC_DIRECTION_RECVONLY = 2,
    XRTC_DIRECTION_INACTIVE = 3,
} XrtcTransceiverDirection;

/// @brief 已编码媒体帧（发送输入 / 接收输出）。
/// @details data/size：H.264 Annex-B 字节流或 Opus 单帧裸数据。发送侧调用方
/// 拥有，write_frame 返回前完成读取；接收侧仅在帧回调期间有效，需自行拷贝。
/// timestamp：发送侧为采集毫秒（0 = 库内部按 WebRTC 风格生成：随机初始
/// 偏移 + 单调推进，音频按 duration 采样数精确累进）；接收侧为流内单调
/// 毫秒（由 RTP 时间戳换算），用于 A/V 同步与帧序判定。
/// kind/ssrc/payload_type 为接收侧附加上下文，发送侧可保持默认值。
typedef struct XrtcFrame {
    uint64_t timestamp;
    uint64_t duration;
    const uint8_t *data;
    uint32_t size;
    bool is_keyframe;
    XrtcMediaKind kind;
    uint32_t ssrc;
    uint8_t payload_type;
} XrtcFrame;

/// @brief 远端轨组帧回调；在库内部线程触发，frame 仅在回调期间有效。
typedef void (*XrtcOnFrameFn)(const XrtcFrame *frame, void *user);

// ---- MediaTrack ----

XrtcMediaKind xrtc_track_kind(const XrtcMediaTrack *t);
/// @brief 轨道标识；远端轨为 SDP msid 的 track id。borrowed。
const char *xrtc_track_id(const XrtcMediaTrack *t);
/// @brief 所属媒体流标识。borrowed。
const char *xrtc_track_stream_id(const XrtcMediaTrack *t);
bool xrtc_track_is_remote(const XrtcMediaTrack *t);

/// @brief 发送一个编码帧（仅本地轨）。
/// @return 成功交给发送管线返回 true；远端轨、未挂接到 PeerConnection
/// （或 PC 已关闭）时返回 false。
bool xrtc_track_write_frame(XrtcMediaTrack *t, const XrtcFrame *frame);

/// @brief 设置远端轨的组帧回调；对本地轨调用无效果。
void xrtc_track_on_frame(XrtcMediaTrack *t, XrtcOnFrameFn fn, void *user);

/// @brief 引用计数 +1 / -1；-1 归零时释放。回调交付的 borrowed 指针需要
/// 跨回调持有时先 ref。
void xrtc_track_ref(XrtcMediaTrack *t);
void xrtc_track_unref(XrtcMediaTrack *t);

// ---- RtpTransceiver ----

XrtcMediaKind xrtc_transceiver_kind(const XrtcRtpTransceiver *tx);
/// @brief 本端意愿方向。
XrtcTransceiverDirection
xrtc_transceiver_direction(const XrtcRtpTransceiver *tx);
/// @brief 最近一次 SDP 协商结果；未协商时为 XRTC_DIRECTION_INACTIVE。
XrtcTransceiverDirection
xrtc_transceiver_current_direction(const XrtcRtpTransceiver *tx);
/// @brief 协商得到的 m-line mid；协商前为空串。borrowed。
const char *xrtc_transceiver_mid(const XrtcRtpTransceiver *tx);
/// @brief 本地发送轨 / 远端接收轨；不存在时返回 NULL。borrowed。
XrtcMediaTrack *xrtc_transceiver_local_track(const XrtcRtpTransceiver *tx);
XrtcMediaTrack *xrtc_transceiver_remote_track(const XrtcRtpTransceiver *tx);
/// @brief 在 transceiver 锁内取得远端轨并增加引用，用于与重协商并发的场景。
/// @return owned 引用；不存在时返回 NULL，用完调用 xrtc_track_unref()。
XrtcMediaTrack *xrtc_transceiver_remote_track_ref(XrtcRtpTransceiver *tx);

void xrtc_transceiver_ref(XrtcRtpTransceiver *tx);
void xrtc_transceiver_unref(XrtcRtpTransceiver *tx);

// ============================================================================
// 数据通道（DataChannel，SCTP over DTLS）
// ============================================================================

/// @brief 数据通道状态。
typedef enum XrtcDataChannelState {
    XRTC_DC_CONNECTING = 0,
    XRTC_DC_OPEN,
    XRTC_DC_CLOSING,
    XRTC_DC_CLOSED,
} XrtcDataChannelState;

/// @brief 创建数据通道的可选参数；init 传 NULL 等价默认值
/// {ordered=true, id=0, negotiated=false}。
typedef struct XrtcDataChannelInit {
    bool ordered;    // true=保序交付（默认），false=乱序流
    uint16_t id;     // negotiated=true 时指定的 SCTP 流 id，两端需一致
    bool negotiated; // true=外部协商（不发 DCEP OPEN）；false=自动分配 id
} XrtcDataChannelInit;

/// @brief 入站消息；data 仅在回调期间有效，需自行拷贝。
typedef struct XrtcDataChannelMessage {
    const uint8_t *data;
    uint32_t size;
    bool binary;
} XrtcDataChannelMessage;

/// @brief association/DCEP 建立后的打开回调。
typedef void (*XrtcDcOnOpenFn)(void *user);
/// @brief 入站消息回调；在库内部线程触发。
typedef void (*XrtcDcOnMessageFn)(const XrtcDataChannelMessage *message,
                                  void *user);
/// @brief 关闭回调；PC close 期间已排队的关闭通知会被排空执行。
typedef void (*XrtcDcOnCloseFn)(void *user);
/// @brief 远端 DCEP 开通道回调（WebRTC ondatachannel）；dc 为 borrowed，
/// 需持有时先 xrtc_dc_ref。
typedef void (*XrtcOnDataChannelFn)(XrtcDataChannel *dc, void *user);

/// @brief DCEP label（borrowed）。
const char *xrtc_dc_label(const XrtcDataChannel *dc);
/// @brief SCTP stream id。
uint16_t xrtc_dc_id(const XrtcDataChannel *dc);
XrtcDataChannelState xrtc_dc_state(const XrtcDataChannel *dc);
uint64_t xrtc_dc_messages_sent(const XrtcDataChannel *dc);
uint64_t xrtc_dc_bytes_sent(const XrtcDataChannel *dc);
uint64_t xrtc_dc_messages_received(const XrtcDataChannel *dc);
uint64_t xrtc_dc_bytes_received(const XrtcDataChannel *dc);

void xrtc_dc_on_open(XrtcDataChannel *dc, XrtcDcOnOpenFn fn, void *user);
void xrtc_dc_on_message(XrtcDataChannel *dc, XrtcDcOnMessageFn fn,
                        void *user);
void xrtc_dc_on_close(XrtcDataChannel *dc, XrtcDcOnCloseFn fn, void *user);

/// @brief 发送 UTF-8 文本消息（含空文本）；仅 XRTC_DC_OPEN 可成功。
/// @note 单条消息建议 <= 256 KiB（与本端公告的 a=max-message-size 一致）。
bool xrtc_dc_send_text(XrtcDataChannel *dc, const char *text);
/// @brief 发送二进制消息；data 为 NULL 或 size 为 0 时返回 false。
bool xrtc_dc_send_binary(XrtcDataChannel *dc, const uint8_t *data,
                         uint32_t size);

/// @brief 引用计数 +1 / -1；-1 归零时释放。
void xrtc_dc_ref(XrtcDataChannel *dc);
void xrtc_dc_unref(XrtcDataChannel *dc);

// ============================================================================
// PeerConnection
// ============================================================================

/// @brief SDP 类型。
typedef enum XrtcSdpType {
    XRTC_SDP_OFFER = 0,
    XRTC_SDP_ANSWER = 1,
} XrtcSdpType;

/// @brief PeerConnection 聚合状态。
typedef enum XrtcPeerConnectionState {
    XRTC_PC_NEW = 0,
    XRTC_PC_CONNECTING,
    XRTC_PC_CONNECTED,
    XRTC_PC_DISCONNECTED,
    XRTC_PC_FAILED,
    XRTC_PC_CLOSED,
} XrtcPeerConnectionState;

/// 配置中 STUN 服务器数量上限与 URL 容量。
#define XRTC_MAX_ICE_SERVERS 4
#define XRTC_ICE_SERVER_URL_LEN 128

/// @brief ICE 服务器（当前仅支持 stun: URL；无 TURN）。
typedef struct XrtcIceServer {
    char url[XRTC_ICE_SERVER_URL_LEN]; // e.g. "stun:stun.l.google.com:19302"
} XrtcIceServer;

/// @brief RTC 配置；仅 UDP（IPv4/IPv6 dual-stack）。
typedef struct XrtcConfiguration {
    XrtcIceServer ice_servers[XRTC_MAX_ICE_SERVERS];
    uint32_t ice_server_count;
} XrtcConfiguration;

/// @brief 本地 ICE 候选（on_ice_candidate 回调交付）。
typedef struct XrtcIceCandidate {
    char foundation[16];
    uint32_t component;
    uint32_t priority;
    char address[64]; // 仅 IP 文本
    uint16_t port;
    char type[8]; // "host" / "srflx" / "prflx"
    char sdp_mid[32];
    uint16_t sdp_mline_index;
} XrtcIceCandidate;

/// @brief 本地 ICE 候选回调；候选由应用经自身信令通道发送。
typedef void (*XrtcOnIceCandidateFn)(const XrtcIceCandidate *candidate,
                                     void *user);
/// @brief 连接状态迁移回调。
typedef void (*XrtcOnConnectionStateFn)(XrtcPeerConnectionState state,
                                        void *user);
/// @brief 远端轨回调；回调时 transceiver 的 remote_track 已就绪，可立即
/// xrtc_track_on_frame。transceiver 为 borrowed，需持有先 ref。
typedef void (*XrtcOnTrackFn)(XrtcRtpTransceiver *transceiver, void *user);
/// @brief 远端关键帧请求（RTCP PLI/FIR）回调；media_ssrc 为被请求的本端
/// 发送流 SSRC。应用应让编码器下一帧强制 IDR。
typedef void (*XrtcOnKeyFrameFn)(XrtcMediaKind kind, uint32_t media_ssrc,
                                 void *user);

/// @brief 创建并初始化 PeerConnection。
/// @param config 可为 NULL（无 STUN 服务器的默认配置）。
/// @return 失败返回 NULL（原因写入日志）。owned：xrtc_pc_destroy 配对。
XrtcPeerConnection *xrtc_pc_create(const XrtcConfiguration *config);

/// @brief 幂等关闭连接并停止内部工作线程（不释放对象）。
/// @note 已排队的 XRTC_PC_CLOSED 回调会在内部队列退出前执行。
void xrtc_pc_close(XrtcPeerConnection *pc);

/// @brief = xrtc_pc_close + 释放对象。
void xrtc_pc_destroy(XrtcPeerConnection *pc);

/// @brief 生成本地 offer SDP（不执行信令传输）。
/// @param out_sdp 输出缓冲（建议 >= 8 KB），成功时以 NUL 结尾。
bool xrtc_pc_create_offer(XrtcPeerConnection *pc, char *out_sdp,
                          uint32_t out_cap);
/// @brief 根据已设置的远端 offer 生成本地 answer SDP。
bool xrtc_pc_create_answer(XrtcPeerConnection *pc, char *out_sdp,
                           uint32_t out_cap);
/// @brief 保存本地 SDP 并设置 ICE controlling 角色。
bool xrtc_pc_set_local_description(XrtcPeerConnection *pc, XrtcSdpType type,
                                   const char *sdp);
/// @brief 解析远端 SDP，配置 ICE/DTLS 并建立或匹配 transceiver。
bool xrtc_pc_set_remote_description(XrtcPeerConnection *pc, XrtcSdpType type,
                                    const char *sdp);

/// @brief 喂入远端 ICE 候选（信令透传文本）。
/// @param candidate_sdp 容忍 "a=candidate:..." / "candidate:..." / 裸值
/// 三种形态；行尾 \r\n 与多余空白会被忽略。
bool xrtc_pc_add_ice_candidate(XrtcPeerConnection *pc,
                               const char *candidate_sdp);

/// @brief 创建用于喂入编码帧的本地轨（初始引用归调用方）。
/// @param track_id 应用标识，会写入 SDP msid。
XrtcMediaTrack *xrtc_pc_create_local_track(XrtcPeerConnection *pc,
                                           XrtcMediaKind kind,
                                           const char *track_id);

/// @brief 将本地轨挂接到 transceiver；必要时创建新的 sendrecv
/// transceiver（对应 WebRTC addTrack 的同 kind 复用规则）。
/// @return 挂接后的 transceiver（初始引用归调用方）；传入远端轨或无效轨
/// 时返回 NULL。
XrtcRtpTransceiver *xrtc_pc_add_track(XrtcPeerConnection *pc,
                                      XrtcMediaTrack *local_track,
                                      const char *stream_id);

/// @brief 创建指定方向的 transceiver（初始引用归调用方）；recvonly 可用于
/// 纯拉流端。stream_id 在随后 add_track 时记录。
XrtcRtpTransceiver *
xrtc_pc_add_transceiver(XrtcPeerConnection *pc, XrtcMediaKind kind,
                        XrtcTransceiverDirection direction);

/// @brief 按 m-line 顺序拷贝全部 transceiver 的 borrowed 快照；
/// @return 写入条数（截断到 cap）。指针仅在 PC 存活期间有效。
uint32_t xrtc_pc_get_transceivers(XrtcPeerConnection *pc,
                                  XrtcRtpTransceiver **out, uint32_t cap);

/// @brief 创建本地 DataChannel（初始引用归调用方）；SCTP association 就绪后
/// 自动经 DCEP 打开。label 超长（>127 字符）会被截断。
/// @note PC 销毁后不得在通道上调用任何方法。
XrtcDataChannel *xrtc_pc_create_data_channel(XrtcPeerConnection *pc,
                                             const char *label,
                                             const XrtcDataChannelInit *init);
/// @brief 设置远端 DataChannel 创建回调（WebRTC ondatachannel）。
void xrtc_pc_on_data_channel(XrtcPeerConnection *pc, XrtcOnDataChannelFn fn,
                             void *user);

void xrtc_pc_on_ice_candidate(XrtcPeerConnection *pc, XrtcOnIceCandidateFn fn,
                              void *user);
void xrtc_pc_on_connection_state(XrtcPeerConnection *pc,
                                 XrtcOnConnectionStateFn fn, void *user);
void xrtc_pc_on_track(XrtcPeerConnection *pc, XrtcOnTrackFn fn, void *user);
void xrtc_pc_on_key_frame_requested(XrtcPeerConnection *pc,
                                    XrtcOnKeyFrameFn fn, void *user);

/// @brief 发送端拥塞控制（简化 GCC）输出的目标码率回调，经 user_queue
/// 串行投递；应用据此调整编码器码率。
typedef void (*XrtcOnTargetBitrateFn)(uint32_t target_bps, void *user);
void xrtc_pc_on_target_bitrate(XrtcPeerConnection *pc,
                               XrtcOnTargetBitrateFn fn, void *user);
/// @brief 发送码率钳位上下限（bps）；0 表示库默认（30k / 10M）。
/// @brief 设置 GCC 起始码率（与编码器初始码率对齐，避免首回调落差）。
void xrtc_pc_set_send_bitrate_start(XrtcPeerConnection *pc,
                                    uint32_t start_bps);
void xrtc_pc_set_send_bitrate_limits(XrtcPeerConnection *pc,
                                     uint32_t min_bps, uint32_t max_bps);

/// @brief 读取当前聚合连接状态。
XrtcPeerConnectionState xrtc_pc_connection_state(XrtcPeerConnection *pc);

// ============================================================================
// 统计
// ============================================================================

typedef enum XrtcStatsType {
    XRTC_STATS_TRANSPORT = 0,
    XRTC_STATS_OUTBOUND_RTP,
    XRTC_STATS_INBOUND_RTP,
    XRTC_STATS_REMOTE_INBOUND_RTP,
    /// 数据通道条目：packets_sent/received 为消息计数，bytes_sent/received
    /// 为消息字节数，data_channel_state 有效。
    XRTC_STATS_DATA_CHANNEL,
} XrtcStatsType;

/// @brief 单条统计快照。
typedef struct XrtcStats {
    XrtcStatsType type;
    char id[48];
    uint64_t timestamp_ms;
    XrtcMediaKind kind;
    uint32_t ssrc;
    uint64_t packets_sent;
    uint64_t bytes_sent;
    uint64_t packets_received;
    uint64_t bytes_received;
    uint32_t packets_lost;
    uint8_t fraction_lost;
    uint32_t highest_sequence;
    double jitter;
    uint32_t rtt_ms;
    uint32_t nack_count;
    uint64_t nack_sent;
    uint64_t nack_received;
    uint64_t retransmitted_packets;
    uint64_t retransmit_cache_misses;
    uint64_t retransmit_throttled;
    uint32_t pli_count;
    /// data-channel 条目有效。
    XrtcDataChannelState data_channel_state;
    /// 窗口级指标：outbound 无；remote-inbound 取远端 RR fraction 换算比率；
    /// inbound 取 JitterBuffer 累计丢弃。
    double window_packet_loss;
    uint64_t window_packets_dropped;
    double jitter_ms;
} XrtcStats;

/// @brief 采集当前统计快照（transport + 逐发送/接收流 + 远端 RR）。
/// @return 写入条数（截断到 cap）；out 为 NULL 时返回所需条数。
uint32_t xrtc_pc_get_stats(XrtcPeerConnection *pc, XrtcStats *out,
                           uint32_t cap);

#ifdef __cplusplus
}
#endif

#endif // XRTC_H_
