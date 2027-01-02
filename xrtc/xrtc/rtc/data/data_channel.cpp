// DataChannel 对象实现。
//
// 该对象只维护 API 可见状态、统计与回调，SCTP/DCEP 协议细节由 manager/session
// 负责。回调在调用 MarkOpen、MarkClosed 或 DeliverMessage 的线程运行；manager
// 负责将这些调用投递至用户队列，从而不在此层引入额外线程策略。

#include "rtc/data/data_channel.h"

#include <utility>

namespace xrtc {

std::shared_ptr<DataChannelImpl> DataChannelImpl::Create(std::string label,
                                                         std::uint16_t id,
                                                         bool ordered) {
    // 构造函数为 private，std::make_shared 无法访问，故直接 new。
    return std::shared_ptr<DataChannelImpl>(
        new DataChannelImpl(std::move(label), id, ordered));
}

DataChannelImpl::DataChannelImpl(std::string label, std::uint16_t id, bool ordered)
    : label_(std::move(label)), id_(id), ordered_(ordered) {}

std::uint16_t DataChannelImpl::Id() const {
    std::lock_guard<std::mutex> lk(mu_);
    return id_;
}

DataChannelState DataChannelImpl::State() const {
    std::lock_guard<std::mutex> lk(mu_);
    return state_;
}

std::uint64_t DataChannelImpl::MessagesSent() const {
    std::lock_guard<std::mutex> lk(mu_);
    return messages_sent_;
}

std::uint64_t DataChannelImpl::BytesSent() const {
    std::lock_guard<std::mutex> lk(mu_);
    return bytes_sent_;
}

std::uint64_t DataChannelImpl::MessagesReceived() const {
    std::lock_guard<std::mutex> lk(mu_);
    return messages_received_;
}

std::uint64_t DataChannelImpl::BytesReceived() const {
    std::lock_guard<std::mutex> lk(mu_);
    return bytes_received_;
}

void DataChannelImpl::SetOnOpen(OnOpenCallback cb) {
    std::lock_guard<std::mutex> lk(mu_);
    on_open_ = std::move(cb);
}

void DataChannelImpl::SetOnMessage(OnMessageCallback cb) {
    std::lock_guard<std::mutex> lk(mu_);
    on_message_ = std::move(cb);
}

void DataChannelImpl::SetOnClose(OnCloseCallback cb) {
    std::lock_guard<std::mutex> lk(mu_);
    on_close_ = std::move(cb);
}

bool DataChannelImpl::SendText(const std::string& text) {
    return Send(false, reinterpret_cast<const std::uint8_t*>(text.data()),
                static_cast<std::uint32_t>(text.size()));
}

bool DataChannelImpl::SendBinary(const std::uint8_t* data, std::uint32_t size) {
    // 接口约定：data 为 nullptr 或 size 为 0 时返回 false。
    if (data == nullptr || size == 0) {
        return false;
    }
    return Send(true, data, size);
}

bool DataChannelImpl::Send(bool binary, const std::uint8_t* data, std::uint32_t size) {
    if (size > 0 && data == nullptr) {
        return false;
    }
    PacketSendCallback send;
    std::uint16_t sid = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (state_ != DataChannelState::kOpen || packet_send_callback_ == nullptr) {
            return false;
        }
        send = packet_send_callback_;
        sid = id_;
    }
    if (!send(sid, binary, ordered_, data, size)) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        ++messages_sent_;
        bytes_sent_ += size;
    }
    return true;
}

void DataChannelImpl::Close() {
    CloseCallback close_cb;
    OnCloseCallback on_close;
    std::uint16_t sid = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (state_ == DataChannelState::kClosed) {
            return;
        }
        state_ = DataChannelState::kClosed;
        sid = id_;
        packet_send_callback_ = nullptr;
        close_cb = std::move(close_callback_);
        if (!close_cb && !close_notified_) {
            close_notified_ = true;
            on_close = on_close_;
        }
    }
    if (close_cb) {
        close_cb(sid);
    } else if (on_close) {
        on_close();
    }
}

void DataChannelImpl::SetPacketSendCallback(PacketSendCallback fn) {
    std::lock_guard<std::mutex> lk(mu_);
    packet_send_callback_ = std::move(fn);
}

void DataChannelImpl::SetCloseCallback(CloseCallback fn) {
    std::lock_guard<std::mutex> lk(mu_);
    close_callback_ = std::move(fn);
}

void DataChannelImpl::DetachManager() {
    std::lock_guard<std::mutex> lk(mu_);
    packet_send_callback_ = nullptr;
    close_callback_ = nullptr;
}

void DataChannelImpl::SetIdForTransport(std::uint16_t new_id) {
    std::lock_guard<std::mutex> lk(mu_);
    if (state_ == DataChannelState::kConnecting) {
        id_ = new_id;
    }
}

void DataChannelImpl::MarkOpen() {
    OnOpenCallback cb;
    {
        std::lock_guard<std::mutex> lk(mu_);
        // 状态单向迁移：仅 Connecting → Open。关闭与迟到的 DCEP ACK 并发时
        // 不允许 Closed 通道“复活”。
        if (state_ != DataChannelState::kConnecting) return;
        state_ = DataChannelState::kOpen;
        cb = on_open_;
    }
    if (cb) cb();
}

void DataChannelImpl::MarkClosed() {
    OnCloseCallback cb;
    {
        std::lock_guard<std::mutex> lk(mu_);
        state_ = DataChannelState::kClosed;
        packet_send_callback_ = nullptr;
        close_callback_ = nullptr;
        if (close_notified_) return;
        close_notified_ = true;
        cb = on_close_;
    }
    if (cb) cb();
}

void DataChannelImpl::DeliverMessage(const std::uint8_t* data, std::uint32_t size,
                                     bool binary) {
    OnMessageCallback cb;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ++messages_received_;
        bytes_received_ += size;
        cb = on_message_;
    }
    if (!cb) return;
    DataChannelMessage msg;
    msg.data = data;
    msg.size = size;
    msg.binary = binary;
    cb(msg);
}

}  // namespace xrtc
