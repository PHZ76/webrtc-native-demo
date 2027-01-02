// 会议控制器（ImGui 会议 App 的业务编排层，P0）。
//
// 职责：把 main.cpp CLI 路径里 join → publish → subscribe 的阻塞式编排搬到
// 独立 worker 线程，UI 线程只下发命令、读快照，绝不直接调用会阻塞的
// SignalingClient::Request()（否则窗口卡死）。
//
// 线程模型：
//   - UI 线程：Post* 命令（仅入队+notify）、UiSnapshot()（加锁拷贝 POD/string）、
//     媒体宿主 MediaGrid 的 PumpHost()/纹理读取。
//   - worker 线程：顺序执行命令队列，所有信令 Request / 采集启停 / 订阅管理都在这里。
//   - 信令读线程：SignalingClient 内部，newProducer 等通知回调到 SubscriberManager。
//
// 生命周期：Start() 启 worker；Shutdown() 入队退出并 join，随后释放信令/会话。
// 控制器拥有 SignalingClient、PublishSession、SubscriberManager、MediaGrid。
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "media/media_grid.h"
#include "ms_publish_session.h"
#include "ms_signaling.h"
#include "ms_subscriber.h"

namespace ui {

// UI 发起一次入房的参数（对应 CLI 的 CliArgs 子集）。
struct JoinConfig {
    std::string server = "ws://127.0.0.1:28000/ws";
    std::string room = "test";
    std::string name = "cpp-ui";
    // 信令鉴权 token（服务端启用 SFU_TOKEN_SECRET 时必填；空 = 不带）。
    std::string token;
    bool publish = true;       // role both：本地推流
    bool subscribe = true;     // role both：订阅远端
    bool send_video = true;
    bool send_audio = true;
    bool simulcast = false;
    std::string input_file;    // 可选 mp4 推流；空走摄像头/测试源
    // 桌面屏幕共享推流（Windows gdigrab 抓全屏）；勾选后忽略 input_file。
    bool screen_capture = false;
    bool camera_and_screen = false;
};

// 发布侧只读状态（供 UI 顶部状态条）。
struct PublishStatus {
    bool active = false;
    int conn_state = 0;       // xrtc::PeerConnectionState
    bool capturing = false;
    std::uint64_t packets = 0;
    std::uint64_t bytes = 0;
};

// UI 线程每帧读取的整窗只读快照。
struct UiSnapshot {
    // 连接生命周期：idle → connecting → joined → leaving → idle；error 非空表示失败。
    std::string phase = "idle";
    std::string last_error;
    std::string self_peer_id;
    std::string room;
    std::string name;
    bool sig_open = false;
    PublishStatus publish;
    ms::SubscriberManager::Snapshot sub;
    bool muted = true;
    // 一次性操作反馈（toast）：toast_seq 每次新消息递增，UI 检测到序号变化即
    // 弹出 toast_text 并按本地计时自动隐藏；toast_ok 决定成功/失败配色。
    std::uint64_t toast_seq = 0;
    std::string toast_text;
    bool toast_ok = true;
};

class ConferenceController {
public:
    ConferenceController();
    ~ConferenceController();

    ConferenceController(const ConferenceController&) = delete;
    ConferenceController& operator=(const ConferenceController&) = delete;

    // 启动 worker 线程（不连信令）。幂等。
    void Start();
    // 入队退出命令并 join worker，释放全部会话与信令。幂等。
    void Shutdown();

    // ---- UI 线程调用的命令（仅入队，不阻塞）----
    void PostJoin(JoinConfig cfg);
    void PostLeave();
    void PostWatch(const std::string& name);
    void PostUnwatch(const std::string& name);
    void PostSetMemberStreamType(const std::string& name, const std::string& type);
    void PostSetMuted(bool muted);
    void PostRecoverPublish();

    // 只读快照（UI 线程，加锁）。
    UiSnapshot Snapshot() const;
    // 媒体宿主（UI 线程用它 AttachHost/PumpHost/SnapshotVideoCells）。
    // 控制器全程持有，返回裸指针不转移所有权；Shutdown 前有效。
    demo::MediaGrid* Grid() const { return grid_.get(); }

    // ---- UI 线程每帧轮询的媒体回收握手 ----
    // worker 在 DoLeave 销毁订阅/发布会话之前请求 UI 线程脱离媒体宿主
    //（停止 PumpHost、释放该 renderer 上的纹理/音频设备）。UI 线程完成后
    // 调 AcknowledgeMediaDetached() 放行，保证会话析构期间没有任何线程在
    // 解码/渲染/触碰 SDL 资源，杜绝跨线程媒体/渲染竞争导致的快速失败崩溃。
    bool MediaDetachRequested() const;
    void AcknowledgeMediaDetached();

private:
    enum class CmdType {
        kJoin,
        kLeave,
        kWatch,
        kUnwatch,
        kSetMemberStream,
        kSetMuted,
        kRecoverPublish,
        kQuit,
    };
    struct Command {
        CmdType type;
        JoinConfig join;     // kJoin
        std::string text;    // watch/unwatch/stream 的参数
        std::string text2;   // kSetMemberStream 的选档（text=成员名）
        bool flag = false;   // kSetMuted
    };

    void WorkerLoop();
    void DoJoin(const JoinConfig& cfg);
    bool StartPublishing();
    void DoRecoverPublish();
    void DoLeave();
    void SetError(const std::string& msg);
    void SetToast(const std::string& text, bool ok);
    void RefreshPublishLocked();

    // 命令队列（mu_ 保护）。
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Command> queue_;
    bool stop_ = false;
    std::thread worker_;

    // 仅 worker 线程访问的信令连接（UI 线程不直接读，无需 state_mu_）。
    std::unique_ptr<ms::SignalingClient> sig_;
    // 会话对象会被 UI 线程经 Snapshot() 读取：其指针的赋值/摘除/reset 必须
    // 持有 state_mu_，与 Snapshot() 互斥。worker 侧的阻塞慢操作（Stop/Request
    // /Close）一律先在锁内把 unique_ptr move 到局部变量，再到锁外执行。
    std::unique_ptr<ms::PublishSession> publisher_;
    std::unique_ptr<ms::SubscriberManager> submgr_;
    // 媒体宿主在 Start() 创建一次、整个控制器生命周期常驻，不随 join/leave
    // 重建；UI 线程经 Grid() 读裸指针在 Run() 期间始终有效（Shutdown 在 UI
    // 线程退出帧循环后才执行）。Attach/Detach 由 UI 线程管理。
    std::unique_ptr<demo::MediaGrid> grid_;
    std::vector<std::pair<std::string, std::string>> producers_;  // (id, kind)
    JoinConfig cfg_;
    std::atomic<bool> publish_recovering_{false};
    bool in_room_ = false;
    std::string self_peer_id_;

    // 对外状态 + 会话指针发布（state_mu_ 保护）。
    mutable std::mutex state_mu_;
    UiSnapshot state_;

    // 媒体回收握手：worker 置 detach_requested_ 后阻塞等待 UI 线程
    // AcknowledgeMediaDetached()，确保会话析构与 PumpHost 不并发。
    mutable std::mutex detach_mu_;
    std::condition_variable detach_cv_;
    bool detach_requested_ = false;
    bool detach_acknowledged_ = false;
    // 进程/窗口关闭中：此时 UI 帧循环已退出、不会再响应握手，DoLeave 跳过
    // 等待，避免关窗时白等 3 秒超时造成的卡顿。
    bool closing_ = false;
};

}  // namespace ui
