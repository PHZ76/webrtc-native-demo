// xrtc_sfu C++ 客户端入口（方案 §7）。
//
// 角色：
//   --role pub   仅发布：xrtc_ms_client --role pub --server ws://127.0.0.1:28000 --room test --name cpp1
//   --role sub   仅订阅：拉取房间内全部（或 --watch 过滤的）producer 并接收
//   --role both  同进程发布 + 订阅
//
// 通用可选：
//   --no-video / --no-audio   仅 pub 生效
//   --file <mp4>              本地文件推流（循环回放），无摄像头时用
//   --screen                  桌面屏幕共享推流（Windows gdigrab 抓全屏 30fps），
//                             优先于 --file；仅 pub/both 生效
//   --headless                不开 SDL 网格窗口，仅统计收发帧
//   --watch <name>            可重复；只订阅这些成员的 producer（缺省订阅全部）
//   --stream <auto|0|1|2>     订阅档位（上限语义，缺省 auto=最高档自动升降）
//   --duration <秒>           运行指定时长后优雅退出（自动化验收用）
//   --token <str>             信令鉴权 token（服务端启用 SFU_TOKEN_SECRET 时
//                             必填，由 xrtc_sfu/server/sign_token.js 签发）
//   单流编码实验参数（仅 pub/both，验证关键帧突发/服务器下行带宽假设）：
//   --vbitrate <kbps>         视频目标码率（默认 800；同步收紧 GCC 总上限）
//   --gop <秒>                关键帧间隔（默认 5；越小关键帧越频繁）
//   --vbv-buf <毫秒>          VBV 缓冲时长（默认 1000；决定关键帧最大突发：
//                             突发上限 ≈ 码率×毫秒/8 字节。调大模拟海思平台
//                             150~200KB 超大关键帧，调小强制码流平滑）
//   --intra-refresh           x264 帧内刷新：无大 IDR 突发（对照组）
//   --ratetol <百分数>        x264 平均码率容差（默认 1 = 0.01 严格 CBR；
//                             复现大关键帧需 100 = 1.0，否则关键帧被码控
//                             压到 ~3 倍平均帧）
//   --crf <0-51>              CRF 质量优先模式（模拟海思硬编：关键帧按画质
//                             产出大尺寸，突发上限 = VBV 缓冲，平均码率被
//                             --vbitrate 钳制）；建议 16，配合噪点素材
//   --ipratio <x10>           x264 I/P 帧 QP 比（0 = x264 默认 1.4）；
//                             复现海思式大关键帧建议 30~50（3.0~5.0），
//                             同时关闭 scenecut，关键帧严格按 GOP 出现
//   --no-gcc                  固定码率：忽略 GCC 下发的编码目标调整
//   --ui                      启动 ImGui 会议 App（窗口/成员列表/视频网格），
//                             忽略其余 CLI 运行参数，表单内填写入房信息。
//                             需编译期启用 XRTC_DEMO_HAVE_IMGUI，否则报错退出。
//
// 运行期 stdin 命令：list（成员及其 producer）、watch <name>、unwatch <name>、
// stream <auto|0|1|2>（改订阅档位）。
//
// 退出码：0=正常；1=xrtc init 失败；2=WS 连接失败；3=join 失败；
//         4~8=publish 各阶段错误；9=订阅管理器启动失败；
//         10=--duration 模式下媒体断言失败（pub/both 未发出包；sub 未收到帧）。
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include "rtc/xrtc_api.h"

#include "cjson_util.h"

#include "media/media_capture.h"
#include "media/media_grid.h"
#include "ms_publish_session.h"
#include "ms_signaling.h"
#include "ms_subscriber.h"
#ifdef XRTC_DEMO_HAVE_IMGUI
#include "ui/app_ui.h"
#endif

namespace {
std::atomic<bool> g_stop{false};
void OnSignal(int) { g_stop.store(true); }

struct CliArgs {
    std::string server = "ws://127.0.0.1:28000/ws";
    std::string room = "test";
    std::string name = "cpp1";
    std::string role = "pub";  // pub | sub | both
    bool send_video = true;
    bool send_audio = true;
    bool headless = false;
    std::string input_file;            // --file：本地 mp4 推流
    bool screen = false;               // --screen：桌面抓屏推流（优先于 --file）
    bool camera_and_screen = false;    // --camera-screen：摄像头与抓屏同时推流
    bool simulcast = false;            // --simulcast：视频三档推流（pub）
    std::vector<std::string> watch;    // --watch 可重复
    std::string stream = "auto";       // --stream：订阅档位 auto|0|1|2
    // --token：信令鉴权 token。默认 "xrtc" = 通用调试 token（服务端默认
    // 调试密钥下直接放行）；生产部署传入 sign_token.js 签发的正式 token。
    std::string token = "xrtc";
    int duration_sec = 0;  // >0 时运行指定秒数后优雅退出；0 表示直到 Ctrl+C
    // 单流编码实验参数（验证关键帧突发/服务器下行带宽假设）。
    int video_bitrate_kbps = 800;  // --vbitrate
    int gop_seconds = 5;           // --gop
    int vbv_buffer_ms = 1000;      // --vbv-buf
    bool intra_refresh = false;    // --intra-refresh
    int ratetol_x100 = 1;          // --ratetol（百分数，1 = 0.01）
    int crf = -1;                  // --crf（-1 = ABR 码控）
    int ipratio_x10 = 0;           // --ipratio（x10；0 = x264 默认 1.4）
    bool gcc_adapt = true;         // --no-gcc 置 false
    // DataChannel 参数（DC_FORWARD P1）：
    std::vector<std::string> data_labels;  // --data <label>（可重复；连通后建立发布 DC）
    int data_send_count = 0;               // --data-send <N>：向每条已发布 DC 发送 N 条测试消息
    int data_expect_count = 0;             // --data-expect <N>：--duration 退出断言至少收到 N 条 DC 消息
};

bool StartsWith(const std::string& s, const char* p) {
    return s.compare(0, std::strlen(p), p) == 0;
}
std::string ArgValue(int argc, char** argv, const char* key,
                     const std::string& def) {
    const size_t klen = std::strlen(key);
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == key && i + 1 < argc) {
            return argv[i + 1];
        }
        if (StartsWith(a, key) && a.size() > klen && a[klen] == '=') {
            return a.substr(klen + 1);
        }
    }
    return def;
}
// 可重复参数（--watch a --watch b），收集全部出现。
std::vector<std::string> ArgValues(int argc, char** argv, const char* key) {
    std::vector<std::string> out;
    const size_t klen = std::strlen(key);
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == key && i + 1 < argc) {
            out.emplace_back(argv[i + 1]);
        } else if (StartsWith(a, key) && a.size() > klen && a[klen] == '=') {
            out.emplace_back(a.substr(klen + 1));
        }
    }
    return out;
}
bool HasFlag(int argc, char** argv, const char* flag) {
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], flag) == 0) {
            return true;
        }
    }
    return false;
}

bool JsonGetString(const std::string& json, const char* key, std::string* out) {
    auto d = xrtc_json::Parse(json);
    return d && xrtc_json::GetString(d.get(), key, out);
}

// ---- 发布（pub/both）----

struct Publisher {
    std::unique_ptr<ms::PublishSession> session;
    std::vector<std::pair<std::string, std::string>> producers;  // (id, kind)
};

// 返回值：0 成功；4~8 为原 RunPublisher 的阶段错误码。
int StartPublisher(const CliArgs& args, ms::SignalingClient& sig, Publisher* pub) {
    std::string err;
    ms::PublishSession::Options popt;
    popt.send_video = args.send_video;
    popt.send_audio = args.send_audio;
    popt.input_file = args.input_file;
    popt.screen_capture = args.screen;
    popt.camera_and_screen = args.camera_and_screen;
    popt.simulcast = args.simulcast;
    popt.video_bitrate_kbps = static_cast<std::uint32_t>(args.video_bitrate_kbps);
    popt.gop_seconds = args.gop_seconds;
    popt.vbv_buffer_ms = static_cast<std::uint32_t>(args.vbv_buffer_ms);
    popt.intra_refresh = args.intra_refresh;
    popt.ratetol_x100 = args.ratetol_x100;
    popt.crf = args.crf;
    popt.ipratio_x10 = args.ipratio_x10;
    popt.gcc_adapt = args.gcc_adapt;
    pub->session = std::make_unique<ms::PublishSession>(popt);
    auto* session = pub->session.get();
    sig.SetPublishNotificationHandler([session](const ms::Notification& n) {
        if (n.event != "producerDemand") {
            return;
        }
        auto d = xrtc_json::Parse(n.raw_data);
        std::string producer_id;
        bool active = false;
        if (!d || !xrtc_json::GetString(d.get(), "producerId", &producer_id) ||
            !xrtc_json::GetBool(d.get(), "active", &active)) {
            return;
        }
        session->OnProducerDemand(producer_id, active);
    });

    std::string offer;
    if (!pub->session->CreateOffer(&offer, &err)) {
        std::fprintf(stderr, "create offer failed: %s\n", err.c_str());
        return 4;
    }
    std::printf("[client] offer created (%zu bytes)\n", offer.size());

    auto req = xrtc_json::CreateObject();
    cJSON_AddStringToObject(req.get(), "sdpOffer", offer.c_str());
    // 视频档位标签随发布上报（其他端选档 UI 用）；空=未提供。
    const std::string labels = pub->session->VideoLayerLabelsJson();
    if (!labels.empty()) {
        cJSON_AddRawToObject(req.get(), "videoLayers", labels.c_str());
        std::printf("[client] video layer labels: %s\n", labels.c_str());
    }
    // 按 mid 上报流语义类型（camera/screen/file/mic），供 Web 前端自动识别屏幕共享。
    const std::string track_meta = pub->session->TrackMetaJson();
    if (!track_meta.empty()) {
        cJSON_AddRawToObject(req.get(), "trackMeta", track_meta.c_str());
        std::printf("[client] track meta: %s\n", track_meta.c_str());
    }

    std::string pub_resp;
    if (!sig.Request("publish", xrtc_json::Print(req.get()), &pub_resp, &err, 30000)) {
        std::fprintf(stderr, "publish failed: %s\n", err.c_str());
        return 5;
    }
    std::string answer;
    if (!JsonGetString(pub_resp, "sdpAnswer", &answer)) {
        std::fprintf(stderr, "publish response missing sdpAnswer\n");
        return 6;
    }
    std::printf("[client] got answer (%zu bytes)\n", answer.size());

    if (!pub->session->SetAnswer(answer, &err)) {
        std::fprintf(stderr, "set answer failed: %s\n", err.c_str());
        return 7;
    }
    // 保存 publish 响应的 producerId，退出时主动 closeProducer（P3 关流回收），
    // 并绑定到 PublishSession 用于按需推流（producerDemand）路由。
    {
        std::vector<ms::PublishSession::ProducerBinding> bindings;
        auto d = xrtc_json::Parse(pub_resp);
        const cJSON* producers = xrtc_json::GetArray(d.get(), "producers");
        if (producers != nullptr) {
            const cJSON* p = nullptr;
            cJSON_ArrayForEach(p, producers) {
                std::string id, kind;
                if (xrtc_json::GetString(p, "id", &id) &&
                    xrtc_json::GetString(p, "kind", &kind)) {
                    const std::string mid = xrtc_json::GetStringOr(p, "mid");
                    pub->producers.emplace_back(id, kind);
                    bindings.push_back({id, mid, kind});
                    std::printf("[client] producer kind=%s id=%s mid=%s\n",
                                kind.c_str(), id.c_str(), mid.c_str());
                }
            }
        }
        session->BindProducers(bindings);
        if (pub->producers.empty()) {
            std::fprintf(stderr, "[client] WARN: publish response has no producers\n");
        }
    }
    session->SetKeyFrameHandler([session] { session->RequestKeyFrame(); });

    if (!session->StartCapture(&err)) {
        std::fprintf(stderr, "start capture failed: %s\n", err.c_str());
        return 8;
    }
    std::printf("[client] publishing%s...\n",
                args.screen ? " (screen source)"
                            : (args.input_file.empty() ? "" : " (file source)"));
    return 0;
}

int Republish(const CliArgs& args, ms::SignalingClient& sig, Publisher* pub) {
    std::string offer, err;
    if (!pub->session->CreateOffer(&offer, &err)) {
        std::fprintf(stderr, "[client] renegotiate offer failed: %s\n", err.c_str());
        return 4;
    }
    auto req = xrtc_json::CreateObject();
    cJSON_AddStringToObject(req.get(), "sdpOffer", offer.c_str());
    const std::string labels = pub->session->VideoLayerLabelsJson();
    if (!labels.empty()) {
        cJSON_AddRawToObject(req.get(), "videoLayers", labels.c_str());
    }
    const std::string track_meta = pub->session->TrackMetaJson();
    if (!track_meta.empty()) {
        cJSON_AddRawToObject(req.get(), "trackMeta", track_meta.c_str());
    }
    std::string response;
    if (!sig.Request("publish", xrtc_json::Print(req.get()), &response, &err, 30000)) {
        std::fprintf(stderr, "[client] republish failed: %s\n", err.c_str());
        return 5;
    }
    std::string answer;
    if (!JsonGetString(response, "sdpAnswer", &answer)) {
        return 6;
    }
    if (!pub->session->SetAnswer(answer, &err)) {
        std::fprintf(stderr, "[client] republish answer failed: %s\n", err.c_str());
        return 7;
    }
    pub->producers.clear();
    auto d = xrtc_json::Parse(response);
    const cJSON* producers = xrtc_json::GetArray(d.get(), "producers");
    if (producers != nullptr) {
        const cJSON* p = nullptr;
        cJSON_ArrayForEach(p, producers) {
            std::string id, kind;
            if (xrtc_json::GetString(p, "id", &id) &&
                xrtc_json::GetString(p, "kind", &kind)) {
                pub->producers.emplace_back(std::move(id), std::move(kind));
            }
        }
    }
    return 0;
}

// 发布一条 DataChannel：publishData → CreateDataChannel(negotiated, streamId)
// → 若尚未协商 m=application 则二次 publish 重协商。
bool PublishDataChannel(const CliArgs& args,
                        ms::SignalingClient& sig,
                        Publisher* pub,
                        const std::string& label,
                        bool ordered = true) {
    if (!pub || !pub->session) {
        std::fprintf(stderr, "[pub-dc] no active publish session\n");
        return false;
    }
    ms::PublishDataResult res;
    std::string err;
    if (!sig.PublishData(label, "", ordered, &res, &err)) {
        std::fprintf(stderr, "[pub-dc] publishData(%s) failed: %s\n",
                     label.c_str(), err.c_str());
        return false;
    }
    const bool need_sdp = !pub->session->HasDataChannelSdp();
    auto dc = pub->session->CreateDataChannel(
        res.data_producer_id, label, res.stream_id, ordered);
    if (!dc) {
        sig.CloseDataProducer(res.data_producer_id, nullptr);
        return false;
    }
    if (need_sdp) {
        const int rc = Republish(args, sig, pub);
        if (rc != 0) {
            std::fprintf(stderr, "[pub-dc] second publish for DC failed: %d\n", rc);
            pub->session->CloseDataChannelByLabel(label);
            return false;
        }
        pub->session->MarkDataChannelSdpNegotiated();
    }
    std::printf("[pub-dc] published label=%s id=%s sid=%u sdp=%s\n",
                label.c_str(), res.data_producer_id.c_str(),
                static_cast<unsigned>(res.stream_id),
                need_sdp ? "renegotiated" : "reused");
    std::fflush(stdout);
    return true;
}

int RecoverPublisher(const CliArgs& args, ms::SignalingClient& sig, Publisher* pub) {
    std::string err;
    if (!sig.Request("resetPublish", "{}", nullptr, &err)) {
        std::fprintf(stderr, "[client] resetPublish failed: %s\n", err.c_str());
        return 5;
    }
    if (pub->session) {
        pub->session->StopCapture();
    }
    pub->producers.clear();
    return StartPublisher(args, sig, pub);
}

int HandlePublishCommand(const std::string& cmd, const CliArgs& args,
                         ms::SignalingClient& sig, Publisher* pub) {
    const bool add = StartsWith(cmd, "add");
    const bool video = cmd.find("video") != std::string::npos;
    if (!pub || !pub->session) return 0;
    const auto kind = video ? xrtc::MediaTrackKind::kVideo
                            : xrtc::MediaTrackKind::kAudio;
    if (add) {
        if (video ? pub->session->HasVideo() : pub->session->HasAudio()) return 0;
        if (!pub->session->HasVideo() && !pub->session->HasAudio()) {
            CliArgs next = args;
            next.send_video = video;
            next.send_audio = !video;
            return StartPublisher(next, sig, pub);
        }
        if (!pub->session->AddTrack(kind, "s1")) return 4;
        return Republish(args, sig, pub);
    }
    if (!(video ? pub->session->HasVideo() : pub->session->HasAudio())) return 0;
    if (!pub->session->RemoveTrack(kind)) return 4;
    if (!pub->session->HasVideo() && !pub->session->HasAudio()) {
        std::string err;
        if (!sig.Request("resetPublish", "{}", nullptr, &err)) return 5;
        pub->producers.clear();
        pub->session->StopCapture();
        return 0;
    }
    return Republish(args, sig, pub);
}

void PrintPublisherStats(Publisher& pub) {
    if (!pub.session) {
        return;
    }
    const auto stats = pub.session->NativePeer()->GetStats();
    std::uint64_t pkts = 0, bytes = 0;
    for (const auto& s : stats) {
        pkts += s.packets_sent;
        bytes += s.bytes_sent;
    }
    std::printf(
        "[pub] state=%d packets=%llu bytes=%llu\n",
        static_cast<int>(pub.session->ConnectionState()),
        static_cast<unsigned long long>(pkts),
        static_cast<unsigned long long>(bytes));
}

// 关流回收（P3）：先注销发布通知并停本地采集，再逐个显式 closeProducer，最后析构关 PC。
void StopPublisher(const CliArgs& args, Publisher& pub, ms::SignalingClient& sig) {
    sig.ClearPublishNotificationHandler();
    pub.session->StopCapture();

    std::uint64_t pkts = 0, bytes = 0;
    const auto stats = pub.session->NativePeer()->GetStats();
    for (const auto& s : stats) {
        pkts += s.packets_sent;
        bytes += s.bytes_sent;
    }
    std::printf("[client] final stats packets=%llu bytes=%llu\n",
                static_cast<unsigned long long>(pkts),
                static_cast<unsigned long long>(bytes));

    std::string err;
    for (const auto& dc : pub.session->DataChannels()) {
        if (sig.CloseDataProducer(dc.data_producer_id, &err)) {
            std::printf("[client] closed dataProducer label=%s id=%s\n",
                        dc.label.c_str(), dc.data_producer_id.c_str());
        }
    }
    pub.session->CloseAllDataChannels();
    for (const auto& [id, kind] : pub.producers) {
        const std::string close_data = "{\"producerId\":\"" + id + "\"}";
        std::string close_resp;
        if (sig.Request("closeProducer", close_data, &close_resp, &err)) {
            std::printf("[client] closed producer kind=%s id=%s\n",
                        kind.c_str(), id.c_str());
        } else {
            std::fprintf(stderr,
                         "[client] closeProducer failed for %s: %s\n",
                         id.c_str(), err.c_str());
        }
    }
    (void)args;
}

// listPeers 响应打印（stdin list 命令）。
void PrintPeerList(const std::string& data_json) {
    auto d = xrtc_json::Parse(data_json);
    const cJSON* peers = xrtc_json::GetArray(d.get(), "peers");
    if (peers == nullptr) {
        std::printf("[cmd] listPeers response malformed\n");
        return;
    }
    std::printf("[cmd] peers:\n");
    const cJSON* p = nullptr;
    cJSON_ArrayForEach(p, peers) {
        std::string line = "  ";
        line += xrtc_json::GetStringOr(p, "name", "?");
        line += " (";
        line += xrtc_json::GetStringOr(p, "peerId", "?");
        line += ") streams:";
        bool any = false;
        const cJSON* producers = xrtc_json::GetArray(p, "producers");
        if (producers != nullptr) {
            const cJSON* pr = nullptr;
            cJSON_ArrayForEach(pr, producers) {
                std::string kind;
                if (xrtc_json::GetString(pr, "kind", &kind)) {
                    line += " ";
                    line += kind;
                    any = true;
                }
            }
        }
        const cJSON* data_producers = xrtc_json::GetArray(p, "dataProducers");
        if (data_producers != nullptr) {
            const cJSON* dp = nullptr;
            cJSON_ArrayForEach(dp, data_producers) {
                std::string label;
                if (xrtc_json::GetString(dp, "label", &label)) {
                    line += " dc:";
                    line += label;
                    any = true;
                }
            }
        }
        if (!any) {
            line += " -";
        }
        std::printf("%s\n", line.c_str());
    }
    std::fflush(stdout);
}

// stdin 命令循环（独立线程）：list / watch <name> / unwatch <name>。
// 进程退出时该线程可能仍阻塞在 getline，故 detach；g_stop 置位后不再触碰 sig。
void StdinLoop(ms::SignalingClient* sig, ms::SubscriberManager* submgr,
               Publisher* pub, const CliArgs& args) {
    std::string line;
    while (!g_stop.load() && std::getline(std::cin, line)) {
        if (g_stop.load()) {
            break;
        }
        // 去首尾空白
        const auto b = line.find_first_not_of(" \t\r\n");
        if (b == std::string::npos) {
            continue;
        }
        const auto e = line.find_last_not_of(" \t\r\n");
        const std::string cmd = line.substr(b, e - b + 1);
        if (cmd == "list") {
            std::string resp, err;
            if (sig->Request("listPeers", "{}", &resp, &err)) {
                PrintPeerList(resp);
            } else {
                std::printf("[cmd] listPeers failed: %s\n", err.c_str());
            }
        } else if (StartsWith(cmd, "watch ") && submgr) {
            submgr->Watch(cmd.substr(6));
            std::printf("[cmd] watch added: %s\n", cmd.substr(6).c_str());
        } else if (StartsWith(cmd, "unwatch ") && submgr) {
            submgr->Unwatch(cmd.substr(8));
            std::printf("[cmd] watch removed: %s\n", cmd.substr(8).c_str());
        } else if (StartsWith(cmd, "stream ") && submgr) {
            const std::string type = cmd.substr(7);
            if (type == "auto" || type == "0" || type == "1" || type == "2") {
                submgr->SetStreamType(type);
                std::printf("[cmd] streamType set: %s\n", type.c_str());
            } else {
                std::printf("[cmd] streamType must be auto|0|1|2, got: %s\n",
                            type.c_str());
            }
        } else if (StartsWith(cmd, "data ") && pub && pub->session) {
            const std::string label = cmd.substr(5);
            if (!label.empty()) {
                PublishDataChannel(args, *sig, pub, label, true);
            }
        } else if (StartsWith(cmd, "send ") && pub && pub->session) {
            const std::string rest = cmd.substr(5);
            const auto sp = rest.find(' ');
            if (sp == std::string::npos) {
                std::printf("[cmd] usage: send <label> <message>\n");
            } else {
                const std::string label = rest.substr(0, sp);
                const std::string text = rest.substr(sp + 1);
                if (pub->session->SendDataText(label, text)) {
                    std::printf("[pub-dc] sent label=%s text=%s\n",
                                label.c_str(), text.c_str());
                } else {
                    std::printf("[pub-dc] send failed (channel %s not found or not open)\n",
                                label.c_str());
                }
            }
        } else if (StartsWith(cmd, "closedata ") && pub && pub->session) {
            const std::string label = cmd.substr(10);
            const std::string dpid = pub->session->CloseDataChannelByLabel(label);
            if (dpid.empty()) {
                std::printf("[pub-dc] channel not found: %s\n", label.c_str());
            } else {
                std::string err;
                if (sig->CloseDataProducer(dpid, &err)) {
                    std::printf("[pub-dc] closed label=%s id=%s\n",
                                label.c_str(), dpid.c_str());
                } else {
                    std::printf("[pub-dc] closeDataProducer failed: %s\n", err.c_str());
                }
            }
        } else if ((cmd == "addvideo" || cmd == "removevideo" ||
                    cmd == "addaudio" || cmd == "removeaudio") && pub) {
            const int rc = HandlePublishCommand(cmd, args, *sig, pub);
            if (rc != 0) {
                std::printf("[cmd] %s failed: %d\n", cmd.c_str(), rc);
            }
        } else {
            std::printf("[cmd] unknown: %s (commands: list | watch <name> | unwatch <name> | stream <auto|0|1|2> | data <label> | send <label> <msg> | closedata <label> | addvideo | removevideo | addaudio | removeaudio)\n",
                        cmd.c_str());
        }
        std::fflush(stdout);
    }
}

}  // namespace

// 每次运行把日志保存到 exe 同目录的新文件：xrtc 库日志经 SetLogSink 汇入，
// demo 自身的 stderr 输出经 freopen 汇入，单文件单流便于事后分析。
// 运行中可用 `Get-Content -Wait <log>` 实时跟踪。与 demo_web 的 SetupFileLogging 同构。
void SetupFileLogging() {
#ifdef _WIN32
    char exe_path[MAX_PATH] = {0};
    if (::GetModuleFileNameA(nullptr, exe_path, MAX_PATH) == 0) {
        return;
    }
    std::string dir(exe_path);
    const std::string::size_type pos = dir.find_last_of("\\/");
    dir = (pos == std::string::npos) ? "." : dir.substr(0, pos);

    std::time_t now = std::time(nullptr);
    std::tm tm_now{};
    localtime_s(&tm_now, &now);
    char filename[96];
    std::snprintf(filename, sizeof(filename),
                  "\\xrtc_ms_%04d%02d%02d_%02d%02d%02d.log",
                  tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
                  tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);
    const std::string log_path = dir + filename;

    if (std::freopen(log_path.c_str(), "w", stderr) == nullptr) {
        std::fprintf(stderr, "[demo] open log file failed: %s\n", log_path.c_str());
        return;
    }
    // 无缓冲：MSVCRT 对文件流把 _IOLBF 当全缓冲处理，行缓冲实际不落盘，
    // 进程被强杀时缓冲内容全丢；无缓冲保证每条日志实时落盘。
    std::setvbuf(stderr, nullptr, _IONBF, 0);

    xrtc::Library::SetLogSink([](xrtc::XrtcLogLevel, std::string_view line) {
        std::fwrite(line.data(), 1, line.size(), stderr);
    });

    // 重定向后控制台只剩 stdout；提示日志位置。
    std::printf("[demo] logging to %s\n", log_path.c_str());
#endif
}

int main(int argc, char** argv) {
    std::signal(SIGINT, OnSignal);
#ifdef SIGTERM
    std::signal(SIGTERM, OnSignal);
#endif

    SetupFileLogging();

    // --ui：ImGui 会议 App。独立窗口/帧循环，复用同一套信令/会话/媒体组件，
    // 不走下面的 CLI/headless 编排。需编译期启用 ImGui（XRTC_DEMO_HAVE_IMGUI）。
    if (HasFlag(argc, argv, "--ui")) {
#ifdef XRTC_DEMO_HAVE_IMGUI
        ui::AppUI app;
        return app.Run();
#else
        std::fprintf(stderr,
                     "--ui unavailable: this build has no ImGui support "
                     "(ImGui/SDL2 missing at configure time).\n");
        return 1;
#endif
    }

    CliArgs args;
    std::string server = ArgValue(argc, argv, "--server", args.server);
    if (server.find("/ws") == std::string::npos) {
        if (server.rfind("http://", 0) == 0) {
            server = "ws://" + server.substr(7);
        }
        server += "/ws";
    }
    args.server = server;
    args.room = ArgValue(argc, argv, "--room", args.room);
    args.name = ArgValue(argc, argv, "--name", args.name);
    args.role = ArgValue(argc, argv, "--role", args.role);
    args.send_video = !HasFlag(argc, argv, "--no-video");
    args.send_audio = !HasFlag(argc, argv, "--no-audio");
    args.headless = HasFlag(argc, argv, "--headless");
    args.input_file = ArgValue(argc, argv, "--file", "");
    args.screen = HasFlag(argc, argv, "--screen");
    args.camera_and_screen = HasFlag(argc, argv, "--camera-screen");
    args.simulcast = HasFlag(argc, argv, "--simulcast");
    args.watch = ArgValues(argc, argv, "--watch");
    args.stream = ArgValue(argc, argv, "--stream", "auto");
    args.token = ArgValue(argc, argv, "--token", args.token);
    args.duration_sec = std::atoi(ArgValue(argc, argv, "--duration", "0").c_str());
    args.video_bitrate_kbps =
        std::atoi(ArgValue(argc, argv, "--vbitrate", "800").c_str());
    args.gop_seconds = std::atoi(ArgValue(argc, argv, "--gop", "5").c_str());
    args.vbv_buffer_ms =
        std::atoi(ArgValue(argc, argv, "--vbv-buf", "1000").c_str());
    args.intra_refresh = HasFlag(argc, argv, "--intra-refresh");
    args.ratetol_x100 = std::atoi(ArgValue(argc, argv, "--ratetol", "1").c_str());
    args.crf = std::atoi(ArgValue(argc, argv, "--crf", "-1").c_str());
    args.ipratio_x10 = std::atoi(ArgValue(argc, argv, "--ipratio", "0").c_str());
    args.gcc_adapt = !HasFlag(argc, argv, "--no-gcc");
    args.data_labels = ArgValues(argc, argv, "--data");
    args.data_send_count =
        std::atoi(ArgValue(argc, argv, "--data-send", "0").c_str());
    args.data_expect_count =
        std::atoi(ArgValue(argc, argv, "--data-expect", "0").c_str());
    if (args.video_bitrate_kbps < 50 || args.video_bitrate_kbps > 8000) {
        std::fprintf(stderr, "--vbitrate must be in [50, 8000] kbps, got: %d\n",
                     args.video_bitrate_kbps);
        return 1;
    }
    if (args.gop_seconds < 1 || args.gop_seconds > 60) {
        std::fprintf(stderr, "--gop must be in [1, 60] sec, got: %d\n",
                     args.gop_seconds);
        return 1;
    }
    if (args.vbv_buffer_ms < 50 || args.vbv_buffer_ms > 10000) {
        std::fprintf(stderr, "--vbv-buf must be in [50, 10000] ms, got: %d\n",
                     args.vbv_buffer_ms);
        return 1;
    }
    if (args.ratetol_x100 < 1 || args.ratetol_x100 > 1000) {
        std::fprintf(stderr, "--ratetol must be in [1, 1000] (percent), got: %d\n",
                     args.ratetol_x100);
        return 1;
    }
    if (args.crf > 51) {
        std::fprintf(stderr, "--crf must be in [0, 51], got: %d\n", args.crf);
        return 1;
    }
    if (args.ipratio_x10 < 0 || args.ipratio_x10 > 100) {
        std::fprintf(stderr, "--ipratio must be in [0, 100] (x10), got: %d\n",
                     args.ipratio_x10);
        return 1;
    }

    const bool want_pub = args.role == "pub" || args.role == "both";
    const bool want_sub = args.role == "sub" || args.role == "both";
    if (!want_sub) {
        // 纯 pub：--watch/--stream 无意义
        args.watch.clear();
    }
    if (args.stream != "auto" && args.stream != "0" &&
        args.stream != "1" && args.stream != "2") {
        std::fprintf(stderr, "--stream must be auto|0|1|2, got: %s\n",
                     args.stream.c_str());
        return 1;
    }

    if (!xrtc::Library::Init()) {
        std::fprintf(stderr, "xrtc init failed\n");
        return 1;
    }

    int exit_code = 0;
    {
        ms::SignalingClient sig(args.server);
        std::string err;
        if (!sig.Connect(&err)) {
            std::fprintf(stderr, "connect failed: %s\n", err.c_str());
            xrtc::Library::Deinit();
            return 2;
        }
        std::printf("[client] connected to %s as role=%s\n",
                    args.server.c_str(), args.role.c_str());

        // join 携带鉴权 token（服务端启用鉴权时必填；未启用时服务端忽略）。
        // token 为 base64url 字符集 + '.'，不含引号/反斜杠，直接拼 JSON 安全。
        std::string join_data =
            "{\"roomId\":\"" + args.room +
            "\",\"displayName\":\"" + args.name + "\"";
        if (!args.token.empty()) {
            join_data += ",\"token\":\"" + args.token + "\"";
        }
        join_data += "}";
        std::string join_resp;
        if (!sig.Request("join", join_data, &join_resp, &err)) {
            std::fprintf(stderr, "join failed: %s\n", err.c_str());
            xrtc::Library::Deinit();
            return 3;
        }
        std::string self_peer_id;
        JsonGetString(join_resp, "peerId", &self_peer_id);
        std::printf("[client] joined room=%s peerId=%s\n",
                    args.room.c_str(), self_peer_id.c_str());

        // SDL 网格（方案 §8）：仅订阅角色且非 headless 时开启；
        // 未编译 SDL2 或窗口创建失败时回退 headless 统计。
        std::unique_ptr<demo::MediaGrid> grid;
        if (want_sub && !args.headless) {
            grid = std::make_unique<demo::MediaGrid>();
            // 用户点窗口 X：置退出标志，主循环随即走统一退出清理（订阅→发布→信令→网格）。
            grid->SetOnWindowClosed([] {
                std::printf("[client] window closed, exiting\n");
                g_stop.store(true);
            });
            if (!grid->Start()) {
                std::fprintf(stderr,
                             "[client] SDL grid unavailable, fallback to headless\n");
                grid.reset();
            }
        }

        // 发布（pub/both）
        Publisher pub;
        if (want_pub) {
            const int rc = StartPublisher(args, sig, &pub);
            if (rc != 0) {
                exit_code = rc;
            }
        }

        // 订阅（sub/both）
        std::unique_ptr<ms::SubscriberManager> submgr;
        if (exit_code == 0 && want_sub) {
            ms::SubscriberManager::Options sopt;
            sopt.self_peer_id = self_peer_id;
            sopt.self_name = args.name;
            submgr = std::make_unique<ms::SubscriberManager>(sig, sopt, grid.get());
            // watch 过滤必须在 Start 之前生效，否则 Start 拉取存量 producer 时
            // 空 watch 集 = 订阅全部，会把被过滤的成员也订上。同理订阅档位。
            submgr->SetStreamType(args.stream);
            for (const auto& w : args.watch) {
                submgr->Watch(w);
            }
            if (!submgr->Start(&err)) {
                std::fprintf(stderr, "subscriber start failed: %s\n", err.c_str());
                exit_code = 9;
                // Start 内部已注册通知回调，失败也必须先注销再销毁（防 UAF）。
                submgr->Stop();
                submgr.reset();
            } else if (!args.watch.empty()) {
                std::printf("[client] watch filter: ");
                for (const auto& w : submgr->WatchList()) {
                    std::printf("%s ", w.c_str());
                }
                std::printf("\n");
            }
        }

        if (exit_code == 0) {
            std::printf("[client] running. stdin commands: list | watch <name> | unwatch <name> | stream <auto|0|1|2>\n");
            std::thread stdin_thread(StdinLoop, &sig, submgr.get(), &pub, args);
            stdin_thread.detach();

            // 发布侧等待连通（最多 20s，超时不阻断，仅告警）。
            if (want_pub && pub.session) {
                const auto deadline =
                    std::chrono::steady_clock::now() + std::chrono::seconds(20);
                while (!g_stop.load() && std::chrono::steady_clock::now() < deadline) {
                    if (pub.session->ConnectionState() ==
                        xrtc::PeerConnectionState::kConnected) {
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                }
                if (pub.session->ConnectionState() ==
                    xrtc::PeerConnectionState::kConnected) {
                    std::printf("[client] peer connected, media flowing\n");
                } else {
                    std::fprintf(stderr,
                                 "[client] WARN: not connected within 20s (state=%d)\n",
                                 static_cast<int>(pub.session->ConnectionState()));
                }

                // --data：在音视频连通之后再建 DataChannel（验证先 av 后 DC 时序）。
                for (const auto& label : args.data_labels) {
                    PublishDataChannel(args, sig, &pub, label, true);
                }
            }

            // --data-send：后台线程等待发布的 DC 全部 Open 后逐条发送测试消息。
            std::thread data_sender_thread;
            if (want_pub && pub.session && !args.data_labels.empty() &&
                args.data_send_count > 0) {
                data_sender_thread = std::thread([&pub, &args]() {
                    // 等通道 Open（最多 15s），并留 1s 让订阅端通道就绪。
                    const auto wait_end =
                        std::chrono::steady_clock::now() + std::chrono::seconds(15);
                    while (!g_stop.load() &&
                           std::chrono::steady_clock::now() < wait_end) {
                        bool all_open = true;
                        for (const auto& dc : pub.session->DataChannels()) {
                            if (!dc.channel ||
                                dc.channel->State() != xrtc::DataChannelState::kOpen) {
                                all_open = false;
                                break;
                            }
                        }
                        if (all_open && !pub.session->DataChannels().empty()) {
                            break;
                        }
                        std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    }
                    // 等订阅端就绪，再分批发送（兼容互测启动错峰）。
                    for (int i = 0; i < 15 && !g_stop.load(); ++i) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    }
                    for (int seq = 1; seq <= args.data_send_count && !g_stop.load(); ++seq) {
                        for (const auto& label : args.data_labels) {
                            const std::string payload =
                                args.name + ":" + label + ":" + std::to_string(seq);
                            if (pub.session->SendDataText(label, payload)) {
                                std::printf("[pub-dc] auto-sent label=%s text=%s\n",
                                            label.c_str(), payload.c_str());
                            } else {
                                std::fprintf(stderr,
                                             "[pub-dc] auto-send failed label=%s seq=%d\n",
                                             label.c_str(), seq);
                            }
                        }
                        std::fflush(stdout);
                        std::this_thread::sleep_for(std::chrono::milliseconds(300));
                    }
                });
            }

            const auto run_start = std::chrono::steady_clock::now();
            auto last_stats = std::chrono::steady_clock::now();
            while (exit_code == 0 && !g_stop.load()) {
                // 短周期轮询退出标志（关窗口/Ctrl+C 后尽快退出），统计仍按 5s 节拍打。
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                const auto now = std::chrono::steady_clock::now();
                if (now - last_stats >= std::chrono::seconds(5)) {
                    last_stats = now;
                    if (want_pub && pub.session) {
                        PrintPublisherStats(pub);
                    }
                    if (submgr) {
                        submgr->PrintStats();
                    }
                    std::fflush(stdout);
                }
                if (want_pub && pub.session &&
                    pub.session->ConnectionState() == xrtc::PeerConnectionState::kFailed) {
                    std::fprintf(stderr, "[client] publish failed, rebuilding publisher\n");
                    const int rc = RecoverPublisher(args, sig, &pub);
                    if (rc != 0) {
                        exit_code = rc;
                        break;
                    }
                }
                if (args.duration_sec > 0 &&
                    now - run_start >= std::chrono::seconds(args.duration_sec)) {
                    std::printf("[client] duration %ds reached, stopping\n",
                                args.duration_sec);
                    break;
                }
            }
            if (data_sender_thread.joinable()) {
                g_stop.store(true);
                data_sender_thread.join();
            }
        }

        // 退出顺序：先停订阅（会话 PC Close，服务端按 consumer→transport 回收），
        // 再停发布（采集→closeProducer→PC），最后关信令与网格。
        g_stop.store(true);
        const std::uint64_t sub_frames =
            submgr ? submgr->TotalFramesReceived() : 0;
        const std::uint64_t sub_dc_msgs =
            submgr ? submgr->TotalDataMessagesReceived() : 0;
        if (submgr) {
            std::printf("[sub] total frames received=%llu data_messages=%llu\n",
                        static_cast<unsigned long long>(sub_frames),
                        static_cast<unsigned long long>(sub_dc_msgs));
            submgr->Stop();
        }
        std::uint64_t pub_pkts = 0;
        std::uint64_t pub_dc_msgs = 0;
        if (want_pub && pub.session) {
            pub_dc_msgs = pub.session->TotalDataMessagesSent();
            StopPublisher(args, pub, sig);
            for (const auto& s : pub.session->NativePeer()->GetStats()) {
                pub_pkts += s.packets_sent;
            }
        }
        sig.Close();
        if (grid) {
            grid->Stop();
        }

        // --duration 自动化断言（退出码 10）：pub/both 必须发出过包；
        // 纯 sub 必须收到过帧（both 下房间内可能本就无远端流，不断言收帧）；
        // 若指定 --data-expect，校验收到的 DC 消息数达标。
        if (exit_code == 0 && args.duration_sec > 0) {
            if (want_pub && pub_pkts == 0) {
                std::fprintf(stderr,
                             "[client] ASSERT FAIL: no media packets sent in %ds\n",
                             args.duration_sec);
                exit_code = 10;
            } else if (args.role == "sub" && sub_frames == 0 && args.data_expect_count == 0) {
                std::fprintf(stderr,
                             "[sub] ASSERT FAIL: no frames received in %ds\n",
                             args.duration_sec);
                exit_code = 10;
            } else if (args.data_expect_count > 0 &&
                       sub_dc_msgs < static_cast<std::uint64_t>(args.data_expect_count)) {
                std::fprintf(stderr,
                             "[sub-dc] ASSERT FAIL: received %llu data msgs, expected >= %d (sent=%llu)\n",
                             static_cast<unsigned long long>(sub_dc_msgs),
                             args.data_expect_count,
                             static_cast<unsigned long long>(pub_dc_msgs));
                exit_code = 10;
            }
        }
    }

    xrtc::Library::Deinit();
    std::printf("[client] exited code=%d\n", exit_code);
    return exit_code;
}
