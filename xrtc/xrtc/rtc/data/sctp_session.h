#ifndef XRTC_RTC_DATA_SCTP_SESSION_H_
#define XRTC_RTC_DATA_SCTP_SESSION_H_

#include <condition_variable>
#include <cstdint>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

struct socket;
union sctp_sockstore;
struct sctp_rcvinfo;

namespace xrtc {

class SctpSession;

/// @brief usrsctp C 回调与 SctpSession 之间的生命周期网关。
/// @details usrsctp 的出站/入站回调由其内部定时器线程触发，且回调地址是
///          association 建立时缓存的裸指针，与 SctpSession 析构存在竞态。
///          所有 C 回调先经全局注册表按裸指针换取 gate 的 shared_ptr 保活，
///          并计入 inflight；Close() 置 closed 后等待 inflight 排空才返回，
///          保证回调不会触碰已销毁的 SctpSession 及其下游（ICE/DTLS）。
struct SctpCallbackGate {
    std::mutex mu;
    std::condition_variable cv;
    bool closed = false;
    int inflight = 0;
    SctpSession* owner = nullptr;
    std::function<bool(const std::uint8_t* data, std::uint32_t len)> outbound;
};

/// @brief 基于 usrsctp 的单 SCTP association 与 DCEP 传输。
/// @note usrsctp_conninput 可同步触发出站回调，内部使用递归锁避免重入死锁。
class SctpSession {
 public:
    /// @brief 将 SCTP 数据报交给 DTLS application-data 下层的回调。
    using OutboundFn =
        std::function<bool(const std::uint8_t* data, std::uint32_t len)>;
    using OnDataChannelOpenFn =
        std::function<void(std::uint16_t stream_id,
                           const std::string& label,
                           bool ordered)>;
    using OnDataChannelAckFn = std::function<void(std::uint16_t stream_id)>;
    using OnStreamResetFn = std::function<void(std::uint16_t stream_id)>;
    using OnAssociationUpFn = std::function<void()>;
    /// @brief association 丢失回调（SCTP_COMM_LOST/CANT_STR_ASSOC）。
    /// @details 表示中断已超过 SCTP 心跳与重传阈值、关联不可恢复，用于把
    ///          "超长中断"显式上抛为 DataChannel 关闭，而非静默挂死。
    using OnAssociationDownFn = std::function<void()>;
    using OnMessageFn =
        std::function<void(std::uint16_t stream_id,
                           bool binary,
                           const std::uint8_t* data,
                           std::uint32_t len)>;

    SctpSession();
    ~SctpSession();

    SctpSession(const SctpSession&) = delete;
    SctpSession& operator=(const SctpSession&) = delete;

    /// @brief 注入出站通道并建立 SCTP association。
    bool Init(OutboundFn outbound);
    /// @brief 关闭 association；可安全重复调用。
    void Close();
    bool ProcessPacket(const std::uint8_t* data, std::uint32_t len);

    /// @brief 发送 DCEP OPEN 开通数据通道。
    bool SendDcep(std::uint16_t stream_id,
                  const std::string& label,
                  bool ordered);
    bool SendDataMessage(std::uint16_t stream_id,
                         bool binary,
                         bool ordered,
                         const std::uint8_t* data,
                         std::uint32_t len);

    /// @brief 发起 RFC 6525 出向 stream reset（将发送侧 SSN 归零）；若当前有在途 reset
    ///        则自动入队等待上一轮完成后批量发出。
    bool ResetStream(std::uint16_t stream_id);

    void SetOnDataChannelOpen(OnDataChannelOpenFn fn) {
        on_open_ = std::move(fn);
    }
    void SetOnMessage(OnMessageFn fn) {
        on_message_ = std::move(fn);
    }
    void SetOnDataChannelAck(OnDataChannelAckFn fn) {
        on_ack_ = std::move(fn);
    }
    void SetOnStreamReset(OnStreamResetFn fn) {
        on_stream_reset_ = std::move(fn);
    }
    void SetOnAssociationUp(OnAssociationUpFn fn) {
        on_association_up_ = std::move(fn);
    }
    void SetOnAssociationDown(OnAssociationDownFn fn) {
        on_association_down_ = std::move(fn);
    }

 private:
    bool ConfigureSocket(void* addr_key);
    void ApplyPeerAddrParams(void* addr_key);
    void DispatchCompleteMessage(std::uint16_t sid, std::uint32_t ppid,
                                 const std::uint8_t* bytes, std::size_t length);
    bool SendDcepAck(std::uint16_t stream_id);
    bool SendResetStreamsLocked(const std::vector<std::uint16_t>& streams);
    void FlushPendingStreamResets();
    static void EnsureUsrsctpInit();
    static void ReleaseUsrsctp();

    // usrsctp C 回调；仅在类内注册，经函数指针回调。
    static int OutboundPacket(void* addr, void* data, std::size_t length,
                              std::uint8_t tos, std::uint8_t set_df);
    static int InboundPacket(struct socket* sock,
                             union sctp_sockstore addr,
                             void* data,
                             std::size_t length,
                             struct sctp_rcvinfo rcv,
                             int flags,
                             void* ulp_info);

    OutboundFn outbound_;
    std::shared_ptr<SctpCallbackGate> gate_;
    struct socket* socket_ = nullptr;
    bool closed_ = false;
    // usrsctp_conninput 会同步触发 InboundPacket，后者可能发送 DCEP ACK。
    std::recursive_mutex mu_;
    OnDataChannelOpenFn on_open_;
    OnDataChannelAckFn on_ack_;
    OnStreamResetFn on_stream_reset_;
    OnAssociationUpFn on_association_up_;
    OnAssociationDownFn on_association_down_;
    OnMessageFn on_message_;
    // RFC 6525 同一时刻只允许一个在途出向 reset 请求；冲突时暂存待上一轮完成后刷新。
    std::vector<std::uint16_t> pending_reset_streams_;
    // 按 stream id 重组跨多个 SCTP DATA chunk 的分片消息（直到 MSG_EOR 置位）。
    struct RxFragmentBuffer {
        std::uint32_t ppid = 0;
        std::vector<std::uint8_t> data;
    };
    std::unordered_map<std::uint16_t, RxFragmentBuffer> rx_fragments_;
};

}  // namespace xrtc

#endif  // XRTC_RTC_DATA_SCTP_SESSION_H_
