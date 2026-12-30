// main.c — xrtc_device 浏览器直连互通 demo。
//
// 内置 HTTP/WebSocket 信令服务（默认 28080 端口），浏览器打开页面即可拉流；
// 支持虚拟测试源、本地 mp4 循环回放（--file）、真实摄像头（--camera）及
// 无浏览器端到端自检（--self-test）。
//
// 用法：
//   ./demo_web [--port 28080] [--file x.mp4] [--camera]
//              [--duration 60] [--self-test]

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "xrtc.h"

#include "platform/plat_thread.h"
#include "platform/plat_time.h"
#include "util/log.h"

#include "rtc_capture.h"
#include "rtc_json_util.h"
#include "rtc_manager.h"
#include "rtc_ws_http.h"

static volatile sig_atomic_t g_quit = 0;

static void on_signal(int sig) {
    (void)sig;
    g_quit = 1;
}

// ---- 命令行 ----

typedef struct DemoArgs {
    uint16_t port;
    const char *file;
    bool camera;
    bool self_test;
    uint32_t duration_s;
} DemoArgs;

static void print_usage(const char *prog) {
    printf("usage: %s [options]\n"
           "  --port <n>       HTTP/WS 监听端口（默认 28080）\n"
           "  --file <path>    本地媒体文件源（mp4 等，循环回放）\n"
           "  --camera         尝试真实摄像头/麦克风（失败回退虚拟源）\n"
           "  --duration <s>   运行秒数，0 = 直到 Ctrl+C（默认 0）\n"
           "  --self-test      内置假浏览器端到端自检（无需浏览器）\n"
           "  --help           打印本说明\n",
           prog);
}

static bool parse_args(int argc, char **argv, DemoArgs *args) {
    args->port = 28080;
    args->file = NULL;
    args->camera = false;
    args->self_test = false;
    args->duration_s = 0;
    for (int i = 1; i < argc; ++i) {
        const char *key = argv[i];
        if (strcmp(key, "--help") == 0 || strcmp(key, "-h") == 0) {
            print_usage(argv[0]);
            exit(0);
        }
        if (strcmp(key, "--camera") == 0) {
            args->camera = true;
            continue;
        }
        if (strcmp(key, "--self-test") == 0) {
            args->self_test = true;
            continue;
        }
        if (i + 1 >= argc) {
            fprintf(stderr, "arg %s missing value\n", key);
            return false;
        }
        const char *val = argv[++i];
        if (strcmp(key, "--port") == 0)
            args->port = (uint16_t)atoi(val);
        else if (strcmp(key, "--file") == 0)
            args->file = val;
        else if (strcmp(key, "--duration") == 0)
            args->duration_s = (uint32_t)atoi(val);
        else {
            fprintf(stderr, "unknown arg: %s\n", key);
            return false;
        }
    }
    return true;
}

// ---- 可执行文件目录与前端页面读取 ----

static void exe_dir(char *out, uint32_t cap) {
#ifdef _WIN32
    char buf[MAX_PATH];
    const DWORD n = GetModuleFileNameA(NULL, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        snprintf(out, cap, ".");
        return;
    }
    char *sep = strrchr(buf, '\\');
    if (sep == NULL)
        sep = strrchr(buf, '/');
    if (sep == NULL) {
        snprintf(out, cap, ".");
        return;
    }
    *sep = '\0';
    snprintf(out, cap, "%s", buf);
#else
    char buf[4096];
    const ssize_t sz = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (sz < 0) {
        snprintf(out, cap, ".");
        return;
    }
    buf[sz] = '\0';
    char *sep = strrchr(buf, '/');
    if (sep == NULL) {
        snprintf(out, cap, ".");
        return;
    }
    *sep = '\0';
    snprintf(out, cap, "%s", buf);
#endif
}

// 读取 exe 同目录 web/index.html；失败返回 NULL（调用方用占位页）。
static char *read_index_html(void) {
    char dir[1024];
    exe_dir(dir, sizeof(dir));
    char path[1100];
    snprintf(path, sizeof(path), "%s/web/index.html", dir);
    FILE *fp = fopen(path, "rb");
    if (fp == NULL)
        return NULL;
    fseek(fp, 0, SEEK_END);
    const long size = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (size <= 0 || size > 4 * 1024 * 1024) {
        fclose(fp);
        return NULL;
    }
    char *buf = (char *)malloc((size_t)size + 1);
    if (buf == NULL) {
        fclose(fp);
        return NULL;
    }
    const size_t got = fread(buf, 1, (size_t)size, fp);
    fclose(fp);
    buf[got] = '\0';
    return buf;
}

// ---- WebSocket 发送桥接（防关闭与异步 ICE 发送并发竞争） ----

typedef struct SendLink {
    RtcWsConn *conn;   // NULL = 连接已关闭（send 拒绝）
    XrtcPlatMutex mu;
    uint32_t senders;  // 在途发送计数（conn 访问保护）
} SendLink;

static SendLink *send_link_create(RtcWsConn *conn) {
    SendLink *link = (SendLink *)calloc(1, sizeof(*link));
    if (link == NULL)
        return NULL;
    link->conn = conn;
    xrtc_plat_mutex_init(&link->mu);
    return link;
}

// 向 WebSocket 发送文本，在途期间持计数防止 conn 被关闭释放
static void send_link_send(const char *json, void *user) {
    SendLink *link = (SendLink *)user;
    xrtc_plat_mutex_lock(&link->mu);
    RtcWsConn *conn = link->conn;
    if (conn != NULL)
        ++link->senders;
    xrtc_plat_mutex_unlock(&link->mu);
    if (conn != NULL) {
        (void)rtc_ws_conn_send_text(conn, json, (uint32_t)strlen(json));
        xrtc_plat_mutex_lock(&link->mu);
        --link->senders;
        xrtc_plat_mutex_unlock(&link->mu);
    }
}

// 关闭发送通道：置空 conn 并等待在途发送结束（最多 2s）
static void send_link_close(SendLink *link) {
    xrtc_plat_mutex_lock(&link->mu);
    link->conn = NULL;
    xrtc_plat_mutex_unlock(&link->mu);
    const uint64_t deadline = xrtc_plat_time_ms() + 2000;
    for (;;) {
        xrtc_plat_mutex_lock(&link->mu);
        const uint32_t senders = link->senders;
        xrtc_plat_mutex_unlock(&link->mu);
        if (senders == 0)
            break;
        if (xrtc_plat_time_ms() > deadline) {
            XRTC_LOGW("[signaling] close with %u in-flight sends, force",
                      senders);
            break;
        }
        xrtc_plat_sleep_ms(1);
    }
    xrtc_plat_mutex_deinit(&link->mu);
    free(link);
}

// ---- 信令胶水：ws 回调 → manager 调用 ----

#define WS_VIEWER_MAP_CAP 16

typedef struct ViewerEntry {
    bool used;
    SendLink *link;   // owned（ws 侧引用）
    char vid[16];
} ViewerEntry;

typedef struct Signaling {
    RtcManager *manager;      // borrowed
    RtcCapture *capture;      // borrowed
    XrtcPlatMutex mu;
    ViewerEntry viewers[WS_VIEWER_MAP_CAP];
} Signaling;

static void signaling_on_open(RtcWsConn *conn, void *user) {
    (void)conn;
    (void)user;
    XRTC_LOGI("[signaling] ws connected");
}

// 远端 PLI/FIR → 采集侧强制 IDR（RtcManagerKeyframeFn 形态）。
static void capture_keyframe(XrtcMediaKind kind, void *user) {
    RtcCapture *capture = (RtcCapture *)user;
    if (kind == XRTC_MEDIA_VIDEO)
        rtc_capture_request_keyframe(capture);
}

static void signaling_on_close(RtcWsConn *conn, void *user) {
    Signaling *sig = (Signaling *)user;
    // 找 conn 对应的 viewer 移除（浏览器关页/刷新时 RTC 侧清理）。
    xrtc_plat_mutex_lock(&sig->mu);
    for (int i = 0; i < WS_VIEWER_MAP_CAP; ++i) {
        ViewerEntry *e = &sig->viewers[i];
        if (e->used && e->link->conn == conn) {
            e->used = false;
            xrtc_plat_mutex_unlock(&sig->mu);
            rtc_manager_remove_viewer(sig->manager, e->vid);
            send_link_close(e->link);
            XRTC_LOGI("[signaling] ws closed, viewer %s removed", e->vid);
            return;
        }
    }
    xrtc_plat_mutex_unlock(&sig->mu);
    XRTC_LOGI("[signaling] ws closed (non-viewer connection)");
}

static void signaling_send_error(RtcWsConn *conn, const char *message) {
    char esc[256];
    rtc_json_escape(message, esc, sizeof(esc));
    char msg[384];
    snprintf(msg, sizeof(msg), "{\"type\":\"error\",\"message\":\"%s\"}", esc);
    (void)rtc_ws_conn_send_text(conn, msg, (uint32_t)strlen(msg));
}

static void signaling_on_text(RtcWsConn *conn, const char *text, uint32_t len,
                              void *user) {
    (void)len;
    Signaling *sig = (Signaling *)user;
    char type[32];
    if (!rtc_json_get_string(text, "type", type, sizeof(type)))
        return;
    if (strcmp(type, "watch") == 0) {
        // 建 viewer：媒体开关取采集侧就绪状态。
        RtcSessionOpts opts;
        memset(&opts, 0, sizeof(opts));
        opts.send_video = rtc_capture_has_video(sig->capture);
        opts.send_audio = rtc_capture_has_audio(sig->capture);
        opts.enable_data_channel = true;
        XRTC_LOGI("[signaling] watch received (video=%d audio=%d)",
                  opts.send_video ? 1 : 0, opts.send_audio ? 1 : 0);
        SendLink *link = send_link_create(conn);
        if (link == NULL) {
            signaling_send_error(conn, "out of memory");
            return;
        }
        char vid[16];
        char offer[16384];
        if (!rtc_manager_add_viewer(sig->manager, send_link_send, link, &opts,
                                    capture_keyframe, sig->capture, vid,
                                    sizeof(vid), offer, sizeof(offer))) {
            send_link_close(link);
            signaling_send_error(conn, "no media or viewer table full");
            return;
        }
        // 登记映射（on_close 时按 conn 找回 vid 移除）。
        bool registered = false;
        xrtc_plat_mutex_lock(&sig->mu);
        for (int i = 0; i < WS_VIEWER_MAP_CAP; ++i) {
            if (!sig->viewers[i].used) {
                sig->viewers[i].used = true;
                sig->viewers[i].link = link;
                snprintf(sig->viewers[i].vid,
                         sizeof(sig->viewers[i].vid), "%s", vid);
                registered = true;
                break;
            }
        }
        xrtc_plat_mutex_unlock(&sig->mu);
        if (!registered) {
            rtc_manager_remove_viewer(sig->manager, vid);
            send_link_close(link);
            signaling_send_error(conn, "viewer map full");
            return;
        }
        // 回 offer：sdp 需 JSON 转义。
        char *esc = (char *)malloc(strlen(offer) * 2 + 1);
        if (esc == NULL) {
            rtc_manager_remove_viewer(sig->manager, vid);
            send_link_close(link);
            signaling_send_error(conn, "out of memory");
            return;
        }
        rtc_json_escape(offer, esc, (uint32_t)(strlen(offer) * 2 + 1));
        char *msg = (char *)malloc(strlen(esc) + 128);
        if (msg == NULL) {
            free(esc);
            rtc_manager_remove_viewer(sig->manager, vid);
            send_link_close(link);
            signaling_send_error(conn, "out of memory");
            return;
        }
        snprintf(msg, strlen(esc) + 128,
                 "{\"type\":\"offer\",\"sessionId\":\"%s\",\"sdp\":\"%s\"}",
                 vid, esc);
        (void)rtc_ws_conn_send_text(conn, msg, (uint32_t)strlen(msg));
        free(esc);
        free(msg);
        XRTC_LOGI("[signaling] viewer %s offer sent", vid);
    } else if (strcmp(type, "answer") == 0) {
        char vid[16];
        char sdp[16384];
        rtc_json_get_string(text, "sessionId", vid, sizeof(vid));
        if (!rtc_json_get_string(text, "sdp", sdp, sizeof(sdp)))
            return;
        XRTC_LOGI("[signaling] answer received for viewer %s", vid);
        if (!rtc_manager_set_answer(sig->manager, vid, sdp))
            signaling_send_error(conn, "set answer failed");
    } else if (strcmp(type, "ice") == 0) {
        char vid[16];
        char cand[512];
        rtc_json_get_string(text, "sessionId", vid, sizeof(vid));
        if (!rtc_json_get_string(text, "candidate", cand, sizeof(cand)))
            return;
        rtc_manager_add_ice(sig->manager, vid, cand);
    } else if (strcmp(type, "stats") == 0) {
        // 网页端定期回传的 getStats 摘要
        XRTC_LOGI("[WebStats] %s", text);
    }
}

// ---- 采集回调 → manager 广播 ----

static void on_encoded_video(const uint8_t *data, uint32_t size, bool keyframe,
                             uint64_t pts_ms, void *user) {
    (void)pts_ms;
    rtc_manager_push_video((RtcManager *)user, data, size, keyframe);
}

static void on_encoded_audio(const uint8_t *data, uint32_t size,
                             uint64_t pts_ms, uint64_t duration_ms,
                             void *user) {
    (void)pts_ms;
    rtc_manager_push_audio((RtcManager *)user, data, size, duration_ms);
}

// ---- self-test：内置假浏览器 ----

typedef struct FakeBrowser {
    RtcWsClient *ws;          // owned
    XrtcPeerConnection *pc;   // owned
    char vid[16];
    volatile int got_offer;
    char offer_sdp[16384];
    volatile int connected;
    volatile uint64_t v_frames;
    volatile uint64_t a_frames;
} FakeBrowser;

static void fb_on_frame(const XrtcFrame *frame, void *user) {
    FakeBrowser *fb = (FakeBrowser *)user;
    if (frame->kind == XRTC_MEDIA_VIDEO)
        ++fb->v_frames;
    else
        ++fb->a_frames;
}

static void fb_on_track(XrtcRtpTransceiver *tx, void *user) {
    FakeBrowser *fb = (FakeBrowser *)user;
    XrtcMediaTrack *remote = xrtc_transceiver_remote_track(tx);
    if (remote != NULL)
        xrtc_track_on_frame(remote, fb_on_frame, fb);
}

static void fb_on_state(XrtcPeerConnectionState state, void *user) {
    FakeBrowser *fb = (FakeBrowser *)user;
    if (state == XRTC_PC_CONNECTED)
        fb->connected = 1;
}

static void fb_on_ice(const XrtcIceCandidate *c, void *user) {
    FakeBrowser *fb = (FakeBrowser *)user;
    char line[256];
    snprintf(line, sizeof(line), "candidate:%s %u UDP %u %s %u typ %s",
             c->foundation, c->component, c->priority, c->address,
             (unsigned)c->port, c->type);
    char esc[640];
    rtc_json_escape(line, esc, sizeof(esc));
    char msg[768];
    snprintf(msg, sizeof(msg),
             "{\"type\":\"ice\",\"sessionId\":\"%s\",\"candidate\":\"%s\"}",
             fb->vid, esc);
    (void)rtc_ws_client_send_text(fb->ws, msg, (uint32_t)strlen(msg));
}

static void fb_ws_on_open(void *user) {
    FakeBrowser *fb = (FakeBrowser *)user;
    static const char kWatch[] = "{\"type\":\"watch\"}";
    (void)rtc_ws_client_send_text(fb->ws, kWatch,
                                  (uint32_t)strlen(kWatch));
}

static void fb_ws_on_text(const char *text, uint32_t len, void *user) {
    (void)len;
    FakeBrowser *fb = (FakeBrowser *)user;
    char type[32];
    if (!rtc_json_get_string(text, "type", type, sizeof(type)))
        return;
    if (strcmp(type, "offer") == 0) {
        rtc_json_get_string(text, "sessionId", fb->vid, sizeof(fb->vid));
        rtc_json_get_string(text, "sdp", fb->offer_sdp,
                            sizeof(fb->offer_sdp));
        fb->got_offer = 1;
        XRTC_LOGI("[self-test] offer received (viewer %s)", fb->vid);
    } else if (strcmp(type, "ice") == 0) {
        char cand[512];
        if (rtc_json_get_string(text, "candidate", cand, sizeof(cand)) &&
            fb->pc != NULL) {
            (void)xrtc_pc_add_ice_candidate(fb->pc, cand);
        }
    } else if (strcmp(type, "error") == 0) {
        XRTC_LOGE("[self-test] server error: %s", text);
    }
}

static void fb_ws_on_close(void *user) {
    (void)user;
    XRTC_LOGI("[self-test] ws closed");
}

// 假浏览器端到端自检：watch → offer → answer → trickle → 帧计数断言。
// 返回 0 = 通过。
static int run_self_test(uint16_t port) {
    FakeBrowser fb;
    memset(&fb, 0, sizeof(fb));
    RtcWsClientCbs cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.on_open = fb_ws_on_open;
    cbs.on_text = fb_ws_on_text;
    cbs.on_close = fb_ws_on_close;
    fb.ws = rtc_ws_client_connect("127.0.0.1", port, "/ws", &cbs, &fb);
    if (fb.ws == NULL) {
        fprintf(stderr, "[self-test] FAIL: ws client connect failed\n");
        return 1;
    }
    // 等 offer（最多 10s）。
    const uint64_t offer_deadline = xrtc_plat_time_ms() + 10000;
    while (!fb.got_offer && xrtc_plat_time_ms() < offer_deadline && !g_quit)
        xrtc_plat_sleep_ms(10);
    if (!fb.got_offer) {
        fprintf(stderr, "[self-test] FAIL: no offer within 10s\n");
        rtc_ws_client_close(fb.ws);
        return 1;
    }
    // 建 PC：recvonly 双 transceiver（m-line 顺序与 demo offer 对齐：
    // 视频 v0 在前、音频 a0 在后）。
    fb.pc = xrtc_pc_create(NULL);
    if (fb.pc == NULL) {
        rtc_ws_client_close(fb.ws);
        return 1;
    }
    xrtc_pc_on_connection_state(fb.pc, fb_on_state, &fb);
    xrtc_pc_on_ice_candidate(fb.pc, fb_on_ice, &fb);
    xrtc_pc_on_track(fb.pc, fb_on_track, &fb);
    XrtcRtpTransceiver *tx_v =
        xrtc_pc_add_transceiver(fb.pc, XRTC_MEDIA_VIDEO, XRTC_DIRECTION_RECVONLY);
    XrtcRtpTransceiver *tx_a =
        xrtc_pc_add_transceiver(fb.pc, XRTC_MEDIA_AUDIO, XRTC_DIRECTION_RECVONLY);
    if (tx_v == NULL || tx_a == NULL) {
        fprintf(stderr, "[self-test] FAIL: add_transceiver failed\n");
        rtc_ws_client_close(fb.ws);
        xrtc_pc_destroy(fb.pc);
        return 1;
    }
    char answer[16384];
    if (!xrtc_pc_set_remote_description(fb.pc, XRTC_SDP_OFFER, fb.offer_sdp) ||
        !xrtc_pc_create_answer(fb.pc, answer, sizeof(answer)) ||
        !xrtc_pc_set_local_description(fb.pc, XRTC_SDP_ANSWER, answer)) {
        fprintf(stderr, "[self-test] FAIL: sdp negotiation failed\n");
        rtc_ws_client_close(fb.ws);
        xrtc_transceiver_unref(tx_v);
        xrtc_transceiver_unref(tx_a);
        xrtc_pc_destroy(fb.pc);
        return 1;
    }
    // 发 answer。
    {
        char *esc = (char *)malloc(strlen(answer) * 2 + 1);
        rtc_json_escape(answer, esc, (uint32_t)(strlen(answer) * 2 + 1));
        char *msg = (char *)malloc(strlen(esc) + 128);
        snprintf(msg, strlen(esc) + 128,
                 "{\"type\":\"answer\",\"sessionId\":\"%s\",\"sdp\":\"%s\"}",
                 fb.vid, esc);
        (void)rtc_ws_client_send_text(fb.ws, msg, (uint32_t)strlen(msg));
        free(esc);
        free(msg);
        XRTC_LOGI("[self-test] answer sent");
    }
    // 等帧：连接建立 + 音视频各 ≥5 帧（最多 20s）。
    const uint64_t deadline = xrtc_plat_time_ms() + 20000;
    while ((!fb.connected || fb.v_frames < 5 || fb.a_frames < 5) &&
           xrtc_plat_time_ms() < deadline && !g_quit)
        xrtc_plat_sleep_ms(20);
    const bool pass =
        fb.connected && fb.v_frames >= 5 && fb.a_frames >= 5;
    printf("[self-test] %s: connected=%d video_frames=%llu audio_frames=%llu\n",
           pass ? "PASS" : "FAIL", fb.connected,
           (unsigned long long)fb.v_frames,
           (unsigned long long)fb.a_frames);

    rtc_ws_client_close(fb.ws);
    xrtc_transceiver_unref(tx_v);
    xrtc_transceiver_unref(tx_a);
    xrtc_pc_destroy(fb.pc);
    return pass ? 0 : 1;
}

// ---- 主流程 ----

int main(int argc, char **argv) {
    DemoArgs args;
    if (!parse_args(argc, argv, &args))
        return 1;

#ifdef _WIN32
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
#else
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
#endif

    setvbuf(stdout, NULL, _IONBF, 0);
    if (!xrtc_init()) {
        fprintf(stderr, "xrtc_init failed\n");
        return 1;
    }
    printf("[main] xrtc_device %s; port=%u file=%s camera=%d self_test=%d\n",
           xrtc_version(), (unsigned)args.port,
           args.file != NULL ? args.file : "(none)", args.camera ? 1 : 0,
           args.self_test ? 1 : 0);

    // 创建采集器。
    RtcCaptureOpts cap_opts;
    memset(&cap_opts, 0, sizeof(cap_opts));
    cap_opts.input_file = args.file;
    cap_opts.use_real_devices = args.camera;
    RtcCapture *capture = rtc_capture_create(&cap_opts);
    if (capture == NULL) {
        fprintf(stderr, "capture create failed\n");
        xrtc_deinit();
        return 1;
    }

    // 创建会话管理器。
    RtcManager *manager = rtc_manager_create();
    if (manager == NULL) {
        fprintf(stderr, "manager create failed\n");
        rtc_capture_destroy(capture);
        xrtc_deinit();
        return 1;
    }

    if (!rtc_capture_start(capture, on_encoded_video, manager,
                           on_encoded_audio, manager)) {
        fprintf(stderr, "capture start failed\n");
        rtc_manager_destroy(manager);
        rtc_capture_destroy(capture);
        xrtc_deinit();
        return 1;
    }

    // 等待采集线程就绪（音频就绪后再给视频最多 5s）
    for (int i = 0; i < 50; ++i) {
        const bool v = rtc_capture_has_video(capture);
        const bool a = rtc_capture_has_audio(capture);
        if (a && (v || i >= 25))
            break;
        xrtc_plat_sleep_ms(200);
    }
    printf("[main] video=%d audio=%d - open http://<this-host>:%u/\n",
           rtc_capture_has_video(capture) ? 1 : 0,
           rtc_capture_has_audio(capture) ? 1 : 0, (unsigned)args.port);

    // 启动信令服务器。
    Signaling sig;
    memset(&sig, 0, sizeof(sig));
    sig.manager = manager;
    sig.capture = capture;
    xrtc_plat_mutex_init(&sig.mu);
    RtcWsServerCbs cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.on_open = signaling_on_open;
    cbs.on_text = signaling_on_text;
    cbs.on_close = signaling_on_close;
    RtcWsServer *server = rtc_ws_server_create(&cbs, &sig);
    if (server == NULL) {
        fprintf(stderr, "ws server create failed\n");
        xrtc_plat_mutex_deinit(&sig.mu);
        rtc_manager_destroy(manager);
        rtc_capture_destroy(capture);
        xrtc_deinit();
        return 1;
    }
    char *page = read_index_html();
    if (page != NULL) {
        (void)rtc_ws_server_set_page(server, "/", page,
                                     "text/html; charset=utf-8");
        free(page);
    } else {
        (void)rtc_ws_server_set_page(
            server, "/",
            "<html><body>missing web/index.html (expected next to "
            "executable)</body></html>\n",
            "text/html; charset=utf-8");
    }
    if (!rtc_ws_server_start(server, args.port)) {
        fprintf(stderr, "ws server start failed (port %u in use?)\n",
                (unsigned)args.port);
        rtc_ws_server_destroy(server);
        xrtc_plat_mutex_deinit(&sig.mu);
        rtc_manager_destroy(manager);
        rtc_capture_destroy(capture);
        xrtc_deinit();
        return 1;
    }

    int exit_code = 0;
    if (args.self_test) {
        // 自检模式：跑完即退出（时长参数不生效）。
        exit_code = run_self_test(args.port);
    } else {
        // 主等待循环：每 10s 打印统计，按 duration 或 Ctrl+C 退出。
        const uint64_t start = xrtc_plat_time_ms();
        uint64_t next_stats = start + 10000;
        while (!g_quit) {
            const uint64_t now = xrtc_plat_time_ms();
            if (args.duration_s > 0 &&
                now - start >= (uint64_t)args.duration_s * 1000)
                break;
            if (now >= next_stats) {
                RtcSessionStats st;
                rtc_manager_stats_snapshot(manager, &st);
                XrtcMemStats m = xrtc_get_mem_stats();
                printf("[stats] viewers=%u inbound v=%llu f/%llu B "
                       "a=%llu f/%llu B | mem enabled=%d live=%llu peak=%llu\n",
                       rtc_manager_viewer_count(manager),
                       (unsigned long long)st.inbound_video_frames,
                       (unsigned long long)st.inbound_video_bytes,
                       (unsigned long long)st.inbound_audio_frames,
                       (unsigned long long)st.inbound_audio_bytes,
                       m.enabled ? 1 : 0, (unsigned long long)m.c_live,
                       (unsigned long long)m.c_peak);
                next_stats = now + 10000;
            }
            xrtc_plat_sleep_ms(100);
        }
    }

    // 逆序释放：信令 → 会话管理 → 采集 → 核心库
    rtc_ws_server_destroy(server);
    rtc_manager_destroy(manager);
    rtc_capture_destroy(capture);
    xrtc_plat_mutex_deinit(&sig.mu);
    xrtc_deinit();
    printf("[main] bye\n");
    return exit_code;
}
