#include "ms_signaling.h"

#include <chrono>
#include <utility>

#include "httplib.h"
#include "cjson_util.h"

namespace ms {
namespace {

std::string Stringify(const cJSON* value) {
    return xrtc_json::Print(value);
}

}  // namespace

SignalingClient::SignalingClient(std::string url) : url_(std::move(url)) {}

SignalingClient::~SignalingClient() {
    Close();
}

bool SignalingClient::Connect(std::string* error) {
    if (connected_.load()) {
        return true;
    }
    ws_ = std::make_unique<httplib::ws::WebSocketClient>(url_);
    // 信令连接在媒体建立后会长期空闲。httplib 的读超时会被 read_websocket_frame
    // 当作致命错误（设置 closed_=true），因此绝不能用短超时；用 600s 长超时，
    // 关闭时由 Close() 关 socket 唤醒读循环。
    ws_->set_read_timeout(600, 0);
    ws_->set_tcp_nodelay(true);
    if (!ws_->is_valid()) {
        if (error) {
            *error = "invalid websocket url: " + url_;
        }
        ws_.reset();
        return false;
    }
    if (!ws_->connect()) {
        if (error) {
            *error = "websocket connect failed: " + url_;
        }
        ws_.reset();
        return false;
    }

    running_.store(true);
    connected_.store(true);
    read_thread_ = std::thread([this] { ReadLoop(); });
    return true;
}

bool SignalingClient::IsOpen() const {
    return connected_.load() && ws_ && ws_->is_open();
}

void SignalingClient::Close() {
    if (!running_.exchange(false)) {
        // 已停止：确保线程回收（可能由读线程自身触发的关闭路径）。
        if (read_thread_.joinable()) {
            read_thread_.join();
        }
        return;
    }
    connected_.store(false);
    // httplib 的 close() 会读 socket 等待对端 Close 回显，与读线程的 read()
    // 并发读同一流会争抢字节导致帧错位、join 挂死。先发一条轻量请求让
    // 服务端回 Text 帧唤醒读线程，待其退出后再以唯一读者身份关闭。
    if (ws_ && ws_->is_open()) {
        std::lock_guard<std::mutex> slock(send_mu_);
        (void)ws_->send("{\"id\":0,\"method\":\"listPeers\",\"data\":{}}");
    }
    if (read_thread_.joinable()) {
        read_thread_.join();
    }
    if (ws_) {
        ws_->close();
    }
    FailAllPending("signaling closed");
    ws_.reset();
}

bool SignalingClient::Request(const std::string& method,
                              const std::string& data_json,
                              std::string* out_data,
                              std::string* error,
                              int timeout_ms) {
    if (!IsOpen()) {
        if (error) {
            *error = "signaling not connected";
        }
        return false;
    }

    std::int32_t id;
    auto pending = std::make_shared<Pending>();
    {
        std::lock_guard<std::mutex> lock(mu_);
        id = next_id_++;
        pending_.emplace(id, pending);
    }

    // data_json 由调用方保证是合法 JSON 对象；拼进信封。
    const std::string envelope =
        "{\"id\":" + std::to_string(id) +
        ",\"method\":\"" + method + "\",\"data\":" + data_json + "}";
    // 多线程并发 Request（订阅 worker / stdin / 主线程）共用一条 WS 连接，
    // send 必须串行，否则两个线程的帧字节会交错成坏包。
    {
        std::lock_guard<std::mutex> slock(send_mu_);
        if (!ws_->send(envelope)) {
            std::lock_guard<std::mutex> lock(mu_);
            pending_.erase(id);
            if (error) {
                *error = "websocket send failed";
            }
            return false;
        }
    }

    bool in_time;
    {
        std::unique_lock<std::mutex> plock(pending->mtx);
        in_time = pending->cv.wait_for(
            plock, std::chrono::milliseconds(timeout_ms),
            [&pending] { return pending->done; });
    }
    {
        std::lock_guard<std::mutex> lock(mu_);
        pending_.erase(id);
    }

    if (!in_time) {
        if (error) {
            *error = "request timeout: " + method;
        }
        return false;
    }
    if (!pending->ok) {
        if (error) {
            *error = pending->error;
        }
        return false;
    }
    if (out_data) {
        *out_data = pending->data_json;
    }
    return true;
}

bool SignalingClient::PublishData(const std::string& label,
                                  const std::string& protocol,
                                  bool ordered,
                                  PublishDataResult* out,
                                  std::string* error,
                                  int timeout_ms) {
    auto req = xrtc_json::CreateObject();
    cJSON_AddStringToObject(req.get(), "label", label.c_str());
    if (!protocol.empty()) {
        cJSON_AddStringToObject(req.get(), "protocol", protocol.c_str());
    }
    cJSON_AddBoolToObject(req.get(), "ordered", ordered ? 1 : 0);

    std::string resp;
    if (!Request("publishData", xrtc_json::Print(req.get()), &resp, error, timeout_ms)) {
        return false;
    }
    auto d = xrtc_json::Parse(resp);
    std::string data_producer_id;
    std::uint32_t stream_id = 0;
    if (!d || !cJSON_IsObject(d.get()) ||
        !xrtc_json::GetString(d.get(), "dataProducerId", &data_producer_id) ||
        !xrtc_json::GetUint(d.get(), "streamId", &stream_id)) {
        if (error) *error = "publishData response malformed";
        return false;
    }
    if (out) {
        out->data_producer_id = std::move(data_producer_id);
        out->stream_id = static_cast<std::uint16_t>(stream_id);
        out->sctp_port = static_cast<std::uint16_t>(
            xrtc_json::GetUintOr(d.get(), "sctpPort", 5000u));
        out->max_message_size =
            xrtc_json::GetUintOr(d.get(), "maxMessageSize", 262144u);
    }
    return true;
}

bool SignalingClient::CloseDataProducer(const std::string& data_producer_id,
                                        std::string* error,
                                        int timeout_ms) {
    auto req = xrtc_json::CreateObject();
    cJSON_AddStringToObject(req.get(), "dataProducerId", data_producer_id.c_str());
    return Request("closeDataProducer", xrtc_json::Print(req.get()), nullptr, error, timeout_ms);
}

bool SignalingClient::SubscribeData(const std::string& data_producer_id,
                                    SubscribeDataResult* out,
                                    std::string* error,
                                    int timeout_ms) {
    auto req = xrtc_json::CreateObject();
    cJSON_AddStringToObject(req.get(), "dataProducerId", data_producer_id.c_str());

    std::string resp;
    if (!Request("subscribeData", xrtc_json::Print(req.get()), &resp, error, timeout_ms)) {
        return false;
    }
    auto d = xrtc_json::Parse(resp);
    std::string data_consumer_id;
    std::uint32_t stream_id = 0;
    if (!d || !cJSON_IsObject(d.get()) ||
        !xrtc_json::GetString(d.get(), "dataConsumerId", &data_consumer_id) ||
        !xrtc_json::GetUint(d.get(), "streamId", &stream_id)) {
        if (error) *error = "subscribeData response malformed";
        return false;
    }
    if (out) {
        out->data_consumer_id = std::move(data_consumer_id);
        out->stream_id = static_cast<std::uint16_t>(stream_id);
        out->label = xrtc_json::GetStringOr(d.get(), "label");
        out->protocol = xrtc_json::GetStringOr(d.get(), "protocol");
        out->ordered = xrtc_json::GetBoolOr(d.get(), "ordered", true);
        out->session_id = xrtc_json::GetStringOr(d.get(), "sessionId");
        out->sdp_offer = xrtc_json::GetStringOr(d.get(), "sdpOffer");
    }
    return true;
}

bool SignalingClient::CloseDataConsumer(const std::string& data_consumer_id,
                                        bool* out_reset_receive,
                                        std::string* error,
                                        int timeout_ms) {
    auto req = xrtc_json::CreateObject();
    cJSON_AddStringToObject(req.get(), "dataConsumerId", data_consumer_id.c_str());

    std::string resp;
    if (!Request("closeDataConsumer", xrtc_json::Print(req.get()), &resp, error, timeout_ms)) {
        return false;
    }
    if (out_reset_receive) {
        *out_reset_receive = false;
        auto d = xrtc_json::Parse(resp);
        if (d && cJSON_IsObject(d.get())) {
            *out_reset_receive = xrtc_json::GetBoolOr(d.get(), "resetReceive", false);
        }
    }
    return true;
}

void SignalingClient::SetNotificationHandler(NotificationHandler handler) {
    std::lock_guard<std::mutex> lock(mu_);
    notification_handler_ = std::move(handler);
}

void SignalingClient::ClearNotificationHandler() {
    std::unique_lock<std::mutex> lock(mu_);
    notification_handler_ = nullptr;
    // 等待 ReadLoop 已取出副本、正在执行的在途回调返回，调用方随后才能
    // 安全销毁回调目标对象。OnNotification 不回调本类发请求，无死锁。
    notif_cv_.wait(lock, [this] { return notif_inflight_ == 0; });
}

void SignalingClient::SetPublishNotificationHandler(NotificationHandler handler) {
    std::lock_guard<std::mutex> lock(mu_);
    publish_notification_handler_ = std::move(handler);
}

void SignalingClient::ClearPublishNotificationHandler() {
    std::unique_lock<std::mutex> lock(mu_);
    publish_notification_handler_ = nullptr;
    notif_cv_.wait(lock, [this] { return notif_inflight_ == 0; });
}

void SignalingClient::ReadLoop() {
    std::string message;
    while (running_.load()) {
        message.clear();
        httplib::ws::ReadResult rr = httplib::ws::Fail;
        if (ws_) {
            rr = ws_->read(message);
        }
        // 读超时现为 600s（见 Connect），Fail 基本意味着连接真正关闭或出错。
        if (rr == httplib::ws::Fail) {
            break;
        }
        HandleMessage(message);
    }

    connected_.store(false);
    FailAllPending("signaling connection lost");
}

bool SignalingClient::HandleMessage(const std::string& payload) {
    auto doc = xrtc_json::Parse(payload);
    if (!doc || !cJSON_IsObject(doc.get())) {
        return false;
    }

    // 通知形态：含 event 字段（无 id）。
    std::string event_name;
    if (xrtc_json::GetString(doc.get(), "event", &event_name)) {
        Notification n;
        n.event = std::move(event_name);
        const cJSON* data_node = cJSON_GetObjectItemCaseSensitive(doc.get(), "data");
        if (data_node != nullptr) {
            n.raw_data = Stringify(data_node);
        }
        NotificationHandler handler;
        NotificationHandler pub_handler;
        {
            std::lock_guard<std::mutex> lock(mu_);
            handler = notification_handler_;
            pub_handler = publish_notification_handler_;
            if (handler || pub_handler) {
                ++notif_inflight_;
            }
        }
        if (handler || pub_handler) {
            if (handler) {
                handler(n);
            }
            if (pub_handler) {
                pub_handler(n);
            }
            {
                std::lock_guard<std::mutex> lock(mu_);
                --notif_inflight_;
            }
            notif_cv_.notify_all();
        }
        return true;
    }

    // 响应形态：含 id 与 ok。
    int id = 0;
    if (!xrtc_json::GetInt(doc.get(), "id", &id)) {
        return false;
    }

    std::shared_ptr<Pending> pending;
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = pending_.find(id);
        if (it == pending_.end()) {
            return false;  // 未知请求 id（可能已超时删除）
        }
        pending = it->second;
    }

    {
        std::lock_guard<std::mutex> plock(pending->mtx);
        pending->ok = xrtc_json::GetBoolOr(doc.get(), "ok", false);
        if (pending->ok) {
            const cJSON* data_node = cJSON_GetObjectItemCaseSensitive(doc.get(), "data");
            pending->data_json = data_node != nullptr ? Stringify(data_node) : "{}";
        } else {
            pending->error = xrtc_json::GetStringOr(doc.get(), "error", "unknown server error");
        }
        pending->done = true;
    }
    pending->cv.notify_one();
    return true;
}

void SignalingClient::FailAllPending(const std::string& reason) {
    std::vector<std::shared_ptr<Pending>> to_notify;
    {
        std::lock_guard<std::mutex> lock(mu_);
        to_notify.reserve(pending_.size());
        for (auto& [id, p] : pending_) {
            to_notify.push_back(p);
        }
        pending_.clear();
    }
    for (auto& p : to_notify) {
        {
            std::lock_guard<std::mutex> plock(p->mtx);
            p->ok = false;
            p->error = reason;
            p->done = true;
        }
        p->cv.notify_one();
    }
}

}  // namespace ms
