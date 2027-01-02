#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace httplib {
namespace ws {
class WebSocketClient;
}  // namespace ws
}  // namespace httplib

namespace ms {

// 服务端主动通知（无请求 id）：event 为事件名，raw_data 为 data 字段的原始 JSON，
// 由业务层用 cJSON 自行解析。
struct Notification {
    std::string event;
    std::string raw_data;
};

struct PublishDataResult {
    std::string data_producer_id;
    std::uint16_t stream_id = 0;
    std::uint16_t sctp_port = 5000;
    std::uint32_t max_message_size = 262144;
};

struct SubscribeDataResult {
    std::string data_consumer_id;
    std::uint16_t stream_id = 0;
    std::string label;
    std::string protocol;
    bool ordered = true;
    // 仅当接收 PC 首次加入 m=application 时非空，需要走 subscribeAnswer 重协商。
    std::string session_id;
    std::string sdp_offer;
};

using NotificationHandler = std::function<void(const Notification&)>;

// 基于 cpp-httplib WebSocketClient 的信令连接。
//
// 线程模型：Connect 后启动独立读线程跑阻塞 read()，不占媒体线程；
// Request() 在调用线程阻塞等待响应（带超时），读线程负责投递结果或通知。
// Request() 可被多个线程并发调用（主线程/stdin 线程/订阅 worker 线程）：
// 待响应表按 id 分发天然安全，WS 文本帧发送经 send_mu_ 串行化，避免两线程
// 并发 send 把各自的帧字节交错成坏包。
// 仓库约束禁止异常：全部错误经返回值 + error 字符串表达，内部不抛异常。
class SignalingClient {
public:
    // url 形如 "ws://127.0.0.1:28000/ws"。
    explicit SignalingClient(std::string url);
    ~SignalingClient();

    SignalingClient(const SignalingClient&) = delete;
    SignalingClient& operator=(const SignalingClient&) = delete;

    // 建立 TCP+WS 握手并启动读线程。
    bool Connect(std::string* error);
    // 幂等关闭：停读线程并关闭 socket，释放全部等待中的请求。
    void Close();
    bool IsOpen() const;

    // 同步请求-响应。
    //   method    : 信令方法名（如 join/publish/listPeers）
    //   data_json : data 字段的已序列化 JSON（"{}" 表示空对象）
    //   out_data  : 成功时写出响应 data 字段的原始 JSON
    // 超时或连接失败返回 false 并写 error。
    bool Request(const std::string& method,
                 const std::string& data_json,
                 std::string* out_data,
                 std::string* error,
                 int timeout_ms = 15000);

    // ---- DataChannel 信令封装（DC_FORWARD §3.1）----
    bool PublishData(const std::string& label,
                     const std::string& protocol,
                     bool ordered,
                     PublishDataResult* out,
                     std::string* error,
                     int timeout_ms = 15000);
    bool CloseDataProducer(const std::string& data_producer_id,
                           std::string* error,
                           int timeout_ms = 10000);
    bool SubscribeData(const std::string& data_producer_id,
                       SubscribeDataResult* out,
                       std::string* error,
                       int timeout_ms = 30000);
    bool CloseDataConsumer(const std::string& data_consumer_id,
                           bool* out_reset_receive,
                           std::string* error,
                           int timeout_ms = 10000);

    void SetNotificationHandler(NotificationHandler handler);
    // 置空通知回调并等待"已取出回调副本、正在执行"的在途回调全部返回。
    // 销毁回调目标对象（如 SubscriberManager）前必须先调本方法，否则
    // ReadLoop 可能持着副本调用到已释放的对象上（UAF）。
    void ClearNotificationHandler();

    // 发布侧专用通知回调（如 producerDemand），与订阅侧回调互不覆盖。
    void SetPublishNotificationHandler(NotificationHandler handler);
    void ClearPublishNotificationHandler();

private:
    struct Pending {
        std::mutex mtx;
        std::condition_variable cv;
        bool done = false;
        bool ok = false;
        std::string data_json;
        std::string error;
    };

    void ReadLoop();
    void FailAllPending(const std::string& reason);
    // 解析并分发一条 WS 文本消息；返回 false 表示消息格式无法识别。
    // 避开 Windows <winuser.h> 的 DispatchMessage 宏，命名为 HandleMessage。
    bool HandleMessage(const std::string& payload);

    std::string url_;
    std::unique_ptr<httplib::ws::WebSocketClient> ws_;
    std::thread read_thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> connected_{false};

    mutable std::mutex mu_;
    std::int32_t next_id_ = 1;
    std::map<std::int32_t, std::shared_ptr<Pending>> pending_;
    NotificationHandler notification_handler_;
    NotificationHandler publish_notification_handler_;
    // 在途通知回调计数（mu_ 保护）：HandleMessage 取到非空回调副本时 +1，
    // 回调返回后 -1 并唤醒 notif_cv_；ClearNotificationHandler 据此等待归零。
    int notif_inflight_ = 0;
    std::condition_variable notif_cv_;
    // 串行化 ws_->send：多线程并发 Request 时防止 WS 帧字节交错。
    std::mutex send_mu_;
};

}  // namespace ms
