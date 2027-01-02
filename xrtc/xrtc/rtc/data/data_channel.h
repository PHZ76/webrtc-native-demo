#ifndef XRTC_RTC_DATA_DATA_CHANNEL_H_
#define XRTC_RTC_DATA_DATA_CHANNEL_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include "rtc/xrtc_api.h"

namespace xrtc {

/// @brief DataChannel 的 SCTP-over-DTLS 内部实现。
/// @note 状态、统计和回调由内部锁保护。
class DataChannelImpl final : public DataChannel {
 public:
    using PacketSendCallback =
        std::function<bool(std::uint16_t, bool, bool, const std::uint8_t*, std::uint32_t)>;
    using CloseCallback = std::function<void(std::uint16_t)>;

    static std::shared_ptr<DataChannelImpl> Create(std::string label,
                                                   std::uint16_t id,
                                                   bool ordered);

    // ---- DataChannel 接口 ----
    const std::string& Label() const override { return label_; }
    std::uint16_t Id() const override;
    DataChannelState State() const override;
    std::uint64_t MessagesSent() const override;
    std::uint64_t BytesSent() const override;
    std::uint64_t MessagesReceived() const override;
    std::uint64_t BytesReceived() const override;
    void SetOnOpen(OnOpenCallback cb) override;
    void SetOnMessage(OnMessageCallback cb) override;
    void SetOnClose(OnCloseCallback cb) override;
    bool SendText(const std::string& text) override;
    bool SendBinary(const std::uint8_t* data, std::uint32_t size) override;
    void Close() override;

    // ---- 库内接口（PeerConnection / 测试使用）----

    bool Ordered() const { return ordered_; }
    /// @brief 注入底层 SCTP 发送函数。
    void SetPacketSendCallback(PacketSendCallback fn);
    /// @brief 注入单通道关闭回调（通知 DataChannelManager 注销并发送 stream reset）。
    void SetCloseCallback(CloseCallback fn);
    /// @brief 解绑管理器回调，防止 DataChannelManager 销毁后残留悬空指针。
    void DetachManager();
    /// @brief 在 Connecting 状态按 DTLS 角色重分配 stream ID。
    void SetIdForTransport(std::uint16_t id);
    /// @brief 迁移为 Open 或 Closed，并触发相应用户回调。
    void MarkOpen();
    void MarkClosed();
    /// @brief 交付接收消息、更新统计并触发 OnMessage。
    void DeliverMessage(const std::uint8_t* data, std::uint32_t size, bool binary);

 private:
    // 只允许经 Create 创建（shared_ptr 管理），故构造函数私有。
    DataChannelImpl(std::string label, std::uint16_t id, bool ordered);

    bool Send(bool binary, const std::uint8_t* data, std::uint32_t size);

    std::string label_;
    std::uint16_t id_ = 0;
    bool ordered_ = true;
    DataChannelState state_ = DataChannelState::kConnecting;
    bool close_notified_ = false;
    OnOpenCallback on_open_;
    OnMessageCallback on_message_;
    OnCloseCallback on_close_;
    PacketSendCallback packet_send_callback_;
    CloseCallback close_callback_;

    std::uint64_t messages_sent_ = 0;
    std::uint64_t bytes_sent_ = 0;
    std::uint64_t messages_received_ = 0;
    std::uint64_t bytes_received_ = 0;
    mutable std::mutex mu_;
};

}  // namespace xrtc

#endif  // XRTC_RTC_DATA_DATA_CHANNEL_H_
