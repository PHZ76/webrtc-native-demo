#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "demo_log.h"
#include "signaling/xrtc_signaling_server.h"

#include "transport/xrtc_manager.h"

#include <cstdio>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>

#include <httplib.h>

namespace demo {
namespace {

struct WsTx {
    std::mutex mu;
    httplib::ws::WebSocket* w = nullptr;
    void Set(httplib::ws::WebSocket* p)
    {
        std::lock_guard<std::mutex> lk(mu);
        w = p;
    }
    void Clear()
    {
        std::lock_guard<std::mutex> lk(mu);
        w = nullptr;
    }
    void Send(const std::string& s)
    {
        std::lock_guard<std::mutex> lk(mu);
        if (w) {
            w->send(s);
        }
    }
};

std::string exe_dir()
{
#ifdef _WIN32
    char buf[MAX_PATH];
    DWORD n = GetModuleFileNameA(nullptr, buf, MAX_PATH);
    if (!n || n >= MAX_PATH) {
        return ".";
    }
    std::string p(buf, buf + n);
    size_t ls = p.find_last_of("\\/");
    return ls == std::string::npos ? "." : p.substr(0, ls);
#else
    char buf[4096];
    ssize_t sz = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (sz < 0) {
        return ".";
    }
    std::string p(buf, buf + sz);
    size_t ls = p.find_last_of('/');
    return ls == std::string::npos ? "." : p.substr(0, ls);
#endif
}

std::string read_index_html()
{
    std::string path = exe_dir() + "/web/index.html";
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return "<html><body>missing web/index.html (expected next to executable)</body></html>\n";
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::string json_escape(const std::string& s)
{
    std::string o;
    o.reserve(s.size() + 16);
    for (char c : s) {
        switch (c) {
        case '\\':
            o += "\\\\";
            break;
        case '"':
            o += "\\\"";
            break;
        case '\r':
            o += "\\r";
            break;
        case '\n':
            o += "\\n";
            break;
        case '\t':
            o += "\\t";
            break;
        default:
            o += c;
        }
    }
    return o;
}

std::string json_unescape_quoted(const std::string& j, size_t start_quote)
{
    std::string out;
    size_t p = start_quote + 1;
    while (p < j.size()) {
        if (j[p] == '\\') {
            if (++p >= j.size()) {
                break;
            }
            switch (j[p]) {
            case 'n':
                out += '\n';
                break;
            case 'r':
                out += '\r';
                break;
            case 't':
                out += '\t';
                break;
            case '\\':
                out += '\\';
                break;
            case '"':
                out += '"';
                break;
            default:
                out += j[p];
            }
            ++p;
            continue;
        }
        if (j[p] == '"') {
            break;
        }
        out += j[p++];
    }
    return out;
}

std::string json_get_string_value(const std::string& j, const char* key)
{
    std::string pat = std::string("\"") + key + "\"";
    size_t p = j.find(pat);
    if (p == std::string::npos) {
        return "";
    }
    p = j.find(':', p);
    if (p == std::string::npos) {
        return "";
    }
    ++p;
    while (p < j.size() && (j[p] == ' ' || j[p] == '\t')) {
        ++p;
    }
    if (p >= j.size() || j[p] != '"') {
        return "";
    }
    return json_unescape_quoted(j, p);
}

std::string json_type(const std::string& j)
{
    return json_get_string_value(j, "type");
}

void log_text_block(const char* tag, const std::string& value)
{
    demo::Logf( "[XRtcSignalingServer] %s (%zu bytes)\n%s\n", tag, value.size(), value.c_str());
}

} // namespace

struct XRtcSignalingServer::Impl {
    XRtcManager& manager;
    std::uint16_t port = 28080;
    std::unique_ptr<httplib::Server> server;

    explicit Impl(XRtcManager& m) : manager(m) {}

    void Run()
    {
        server = std::make_unique<httplib::Server>();
        server->new_task_queue = [] { return new httplib::ThreadPool(12); };
        // httplib 默认给监听 socket 设 SO_REUSEADDR：Windows 下残留进程持有
        // 端口时新进程仍能 bind 成功，连接被静默分到旧进程，日志"消失"。
        // Windows 改用 SO_EXCLUSIVEADDRUSE，端口占用时直接 bind 失败。
        server->set_socket_options([](socket_t sock) {
#ifdef _WIN32
            BOOL exclusive = TRUE;
            setsockopt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                       reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
#else
            httplib::default_socket_options(sock);
#endif
        });
        RegisterRoutes();
        // 先绑定再打印成功日志：避免端口被残留进程占用时误报 listening。
        if (!server->is_valid()) {
            demo::Logf( "[XRtcSignalingServer] server init failed\n");
            return;
        }
        if (!server->bind_to_port("0.0.0.0", static_cast<int>(port))) {
            demo::Logf(
                         "[XRtcSignalingServer] bind port %u failed (another xrtc_demo still running?)\n",
                         static_cast<unsigned>(port));
            return;
        }
        demo::Logf( "[XRtcSignalingServer] HTTP/WebSocket listening on %u\n",
                     static_cast<unsigned>(port));
        if (!server->listen_after_bind()) {
            demo::Logf( "[XRtcSignalingServer] listen failed\n");
        }
    }

    void StopServer()
    {
        if (server) {
            server->stop();
        }
        server.reset();
    }

private:
    void RegisterRoutes()
    {
        server->Get("/", [](const httplib::Request&, httplib::Response& res) {
            res.set_content(read_index_html(), "text/html; charset=utf-8");
        });
        server->WebSocket("/ws", [this](const httplib::Request&, httplib::ws::WebSocket& ws) {
            HandleWsConnection(ws);
        });
    }

    void HandleWsConnection(httplib::ws::WebSocket& ws)
    {
        std::string viewer_id;
        auto wsink = std::make_shared<WsTx>();
        wsink->Set(&ws);

        while (ws.is_open()) {
            std::string msg;
            auto rr = ws.read(msg);
            if (rr != httplib::ws::ReadResult::Text) {
                break;
            }
            const std::string t = json_type(msg);
            if (t == "watch") {
                HandleWatch(wsink, &viewer_id);
            } else if (t == "answer") {
                HandleAnswer(wsink, msg);
            } else if (t == "ice") {
                HandleIce(msg);
            } else if (t == "stats") {
                // 网页每秒回传的 Chrome getStats 摘要（outbound-rtp/qualityLimitation 等），
                // 原样落 demo 日志，便于与本端日志按时间对齐分析。
                demo::Logf("[WebStats] %s\n", msg.c_str());
            }
        }

        wsink->Clear();
        if (!viewer_id.empty()) {
            manager.RemoveViewer(viewer_id);
        }
    }

    void HandleWatch(const std::shared_ptr<WsTx>& wsink, std::string* viewer_id_out)
    {
        demo::Logf( "[XRtcSignalingServer] ws watch received\n");
        std::string sdp;
        std::string err;
        std::string vid = manager.AddViewer(
            [wsink](const std::string& ice_vid, const char* cand_json) {
                if (cand_json == nullptr) {
                    wsink->Send(std::string("{\"type\":\"ice\",\"sessionId\":\"") + ice_vid + "\",\"init\":null}");
                } else {
                    wsink->Send(std::string("{\"type\":\"ice\",\"sessionId\":\"") + ice_vid +
                                "\",\"init\":" + cand_json + "}");
                }
            },
            &sdp, &err);
        if (vid.empty()) {
            wsink->Send(std::string("{\"type\":\"error\",\"message\":\"") + json_escape(err) + "\"}");
            return;
        }
        *viewer_id_out = vid;
        demo::Logf( "[XRtcSignalingServer] viewer %s created, sending offer\n", vid.c_str());
        log_text_block("offer sdp", sdp);
        wsink->Send(std::string("{\"type\":\"offer\",\"sessionId\":\"") + vid + "\",\"sdp\":\"" +
                    json_escape(sdp) + "\"}");
    }

    void HandleAnswer(const std::shared_ptr<WsTx>& wsink, const std::string& msg)
    {
        std::string vid = json_get_string_value(msg, "sessionId");
        std::string sdp = json_get_string_value(msg, "sdp");
        demo::Logf( "[XRtcSignalingServer] ws answer received for viewer %s\n", vid.c_str());
        log_text_block("answer sdp", sdp);
        std::string err;
        if (!manager.SetAnswer(vid, sdp, &err)) {
            demo::Logf( "[XRtcSignalingServer] SetAnswer: %s\n", err.c_str());
            wsink->Send(std::string("{\"type\":\"error\",\"message\":\"") + json_escape(err) + "\"}");
        }
    }

    void HandleIce(const std::string& msg)
    {
        std::string vid = json_get_string_value(msg, "sessionId");
        std::string cand = json_get_string_value(msg, "candidate");
        demo::Logf( "[XRtcSignalingServer] ws ice received for viewer %s: %s\n", vid.c_str(),
                     cand.c_str());
        manager.AddIceCandidate(vid, cand);
    }
};

XRtcSignalingServer::XRtcSignalingServer(XRtcManager& manager) : impl_(new Impl(manager)) {}

XRtcSignalingServer::~XRtcSignalingServer() = default;

void XRtcSignalingServer::SetListenPort(std::uint16_t port)
{
    impl_->port = port;
}

void XRtcSignalingServer::RunBlocking()
{
    impl_->Run();
}

void XRtcSignalingServer::Stop()
{
    impl_->StopServer();
}

} // namespace demo
