#include "ui/app_ui.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#define SDL_MAIN_HANDLED
#include <SDL.h>

#include "imgui.h"
#include "imgui_impl_sdl2.h"
#include "imgui_impl_sdlrenderer2.h"

#include "rtc/xrtc_api.h"

namespace ui {
namespace {

// 保持宽高比的图像显示尺寸（letterbox 到给定边界内）。
void FitKeepRatio(int tex_w, int tex_h, float max_w, float max_h,
                  float* out_w, float* out_h) {
    if (tex_w <= 0 || tex_h <= 0 || max_w <= 0 || max_h <= 0) {
        *out_w = max_w;
        *out_h = max_h;
        return;
    }
    const float scale = std::min(max_w / static_cast<float>(tex_w),
                                 max_h / static_cast<float>(tex_h));
    *out_w = std::max(1.0f, static_cast<float>(tex_w) * scale);
    *out_h = std::max(1.0f, static_cast<float>(tex_h) * scale);
}

}  // namespace

AppUI::AppUI() {
    std::snprintf(server_buf_, kBuf, "ws://127.0.0.1:28000/ws");
    std::snprintf(room_buf_, kBuf, "test");
    std::snprintf(name_buf_, kBuf, "cpp-ui");
    std::snprintf(file_buf_, kBuf, "");
    std::snprintf(token_buf_, kBuf, "xrtc"); // 通用调试 token（生产改正式 token）
}

AppUI::~AppUI() {
    ShutdownSdl();
}

bool AppUI::InitSdl() {
    SDL_SetMainReady();
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS) != 0) {
        std::fprintf(stderr, "[ui] SDL_Init failed: %s\n", SDL_GetError());
        return false;
    }
    auto* win = SDL_CreateWindow(
        "xrtc Conference (ImGui)", SDL_WINDOWPOS_CENTERED,
        SDL_WINDOWPOS_CENTERED,
        1280, 800, SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    if (!win) {
        std::fprintf(stderr, "[ui] SDL_CreateWindow failed: %s\n",
                     SDL_GetError());
        return false;
    }
    // Linux（VM 软渲染 llvmpipe）下 PRESENTVSYNC 的交换缓冲在窗口被关闭/
    // 解除映射后会永久阻塞，主线程回不到事件循环，关窗事件与 Ctrl+C
    // （SDL 将 SIGINT 转为 SDL_QUIT 事件）都得不到处理，进程无法退出。
    // 非 Windows 平台不启用 vsync，改为循环末尾手动限帧。
    Uint32 ren_flags = SDL_RENDERER_ACCELERATED;
#ifdef _WIN32
    ren_flags |= SDL_RENDERER_PRESENTVSYNC;
#endif
    SDL_Renderer* ren = SDL_CreateRenderer(win, -1, ren_flags);
    if (!ren) {
        ren = SDL_CreateRenderer(win, -1, 0);
    }
    if (!ren) {
        std::fprintf(stderr, "[ui] SDL_CreateRenderer failed: %s\n",
                     SDL_GetError());
        SDL_DestroyWindow(win);
        return false;
    }
    window_ = win;
    renderer_ = ren;

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    ImGui::StyleColorsDark();
    if (!ImGui_ImplSDL2_InitForSDLRenderer(win, ren) ||
        !ImGui_ImplSDLRenderer2_Init(ren)) {
        std::fprintf(stderr, "[ui] ImGui backend init failed\n");
        return false;
    }
    imgui_ready_ = true;
    running_ = true;
    return true;
}

void AppUI::ShutdownSdl() {
    if (imgui_ready_) {
        ImGui_ImplSDLRenderer2_Shutdown();
        ImGui_ImplSDL2_Shutdown();
        ImGui::DestroyContext();
        imgui_ready_ = false;
    }
    if (renderer_) {
        SDL_DestroyRenderer(static_cast<SDL_Renderer*>(renderer_));
        renderer_ = nullptr;
    }
    if (window_) {
        SDL_DestroyWindow(static_cast<SDL_Window*>(window_));
        window_ = nullptr;
    }
    SDL_Quit();
}

int AppUI::Run() {
    if (!xrtc::Library::Init()) {
        std::fprintf(stderr, "[ui] xrtc init failed\n");
        return 1;
    }
    controller_.Start();

    int rc = 0;
    if (!InitSdl()) {
        rc = 2;
    } else {
        while (running_) {
            SDL_Event ev;
            while (SDL_PollEvent(&ev)) {
                ImGui_ImplSDL2_ProcessEvent(&ev);
                if (ev.type == SDL_QUIT) {
                    running_ = false;
                }
                if (ev.type == SDL_WINDOWEVENT &&
                    ev.window.event == SDL_WINDOWEVENT_CLOSE &&
                    window_ &&
                    ev.window.windowID ==
                        SDL_GetWindowID(static_cast<SDL_Window*>(window_))) {
                    running_ = false;
                }
            }

            // 入房后把媒体宿主挂到本窗口渲染器（仅一次）。
            UiSnapshot snap = controller_.Snapshot();
            const bool in_room =
                snap.phase.rfind("joined", 0) == 0 ||
                snap.phase == "leaving";

            // worker 的 DoLeave 在销毁会话前请求脱离媒体宿主：UI 线程先
            // DetachHost（停 PumpHost、释放本 renderer 上的纹理/音频），再
            // 确认放行，保证会话析构与渲染解码不并发（修 Leave 崩溃）。
            if (controller_.MediaDetachRequested()) {
                if (host_attached_ && controller_.Grid()) {
                    controller_.Grid()->DetachHost();
                }
                host_attached_ = false;
                controller_.AcknowledgeMediaDetached();
            }

            if (in_room && !host_attached_ && controller_.Grid() &&
                !controller_.MediaDetachRequested()) {
                host_attached_ = controller_.Grid()->AttachHost(window_,
                                                                 renderer_);
            }
            if (!in_room && host_attached_ && controller_.Grid()) {
                controller_.Grid()->DetachHost();
                host_attached_ = false;
            }
            if (host_attached_ && controller_.Grid()) {
                controller_.Grid()->PumpHost();
            }

#ifndef _WIN32
            // 窗口不可见（最小化/已解除映射）时跳过渲染：此时交换缓冲可能
            // 阻塞或毫无意义，保留事件处理以便关窗退出。
            if (window_ &&
                (SDL_GetWindowFlags(static_cast<SDL_Window*>(window_)) &
                 (SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN))) {
                SDL_Delay(100);
                continue;
            }
#endif

            ImGui_ImplSDLRenderer2_NewFrame();
            ImGui_ImplSDL2_NewFrame();
            ImGui::NewFrame();
            RenderFrame();
            ImGui::Render();

            auto* ren = static_cast<SDL_Renderer*>(renderer_);
            SDL_SetRenderDrawColor(ren, 18, 18, 20, 255);
            SDL_RenderClear(ren);
            ImGui_ImplSDLRenderer2_RenderDrawData(ImGui::GetDrawData(), ren);
            SDL_RenderPresent(ren);

#ifndef _WIN32
            // 无 vsync 时手动限帧（约 60fps），避免空转占满 CPU。
            SDL_Delay(15);
#endif
        }
    }

    if (host_attached_ && controller_.Grid()) {
        controller_.Grid()->DetachHost();
        host_attached_ = false;
    }
    controller_.Shutdown();
    xrtc::Library::Deinit();
    ShutdownSdl();
    return rc;
}

void AppUI::RenderFrame() {
    const UiSnapshot snap = controller_.Snapshot();
    const bool connected = snap.phase.rfind("joined", 0) == 0;

    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowSize(io.DisplaySize, ImGuiCond_Always);
    ImGui::Begin("##root", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
    if (connected) {
        DrawConference();
    } else {
        DrawConnectForm();
    }
    ImGui::End();
}

void AppUI::DrawConnectForm() {
    const UiSnapshot snap = controller_.Snapshot();
    const bool busy = snap.phase == "connecting";

    ImGui::SetCursorPosX((ImGui::GetWindowWidth() - 420) * 0.5f);
    // 固定尺寸子窗口：v1.91.5 的 BeginChild 第 3 参是 ImGuiChildFlags，
    // 禁止再传 ImGuiWindowFlags_AlwaysAutoResize（会触发断言 abort）。
    ImGui::BeginChild("login", ImVec2(420, 545), ImGuiChildFlags_Borders);
    ImGui::TextColored(ImVec4(0.4f, 0.8f, 1.0f, 1.0f), "xrtc Conference - Join Room");
    ImGui::Separator();

    ImGui::TextDisabled("Signaling server");
    ImGui::InputText("##server", server_buf_, kBuf);
    ImGui::TextDisabled("Room ID");
    ImGui::InputText("##room", room_buf_, kBuf);
    ImGui::TextDisabled("Display name");
    ImGui::InputText("##name", name_buf_, kBuf);
    ImGui::BeginDisabled(want_screen_);
    ImGui::TextDisabled("Local file source (optional; blank = camera/testsrc; ignored when screen share on)");
    ImGui::InputText("##file", file_buf_, kBuf);
    ImGui::EndDisabled();
    ImGui::TextDisabled("Auth token (optional; required when server enables SFU_TOKEN_SECRET)");
    ImGui::InputText("##token", token_buf_, kBuf, ImGuiInputTextFlags_Password);

    ImGui::Spacing();
    ImGui::Checkbox("Publish local A/V (publish)", &want_pub_);
    ImGui::Checkbox("Subscribe remote (subscribe)", &want_sub_);
    ImGui::BeginDisabled(!want_pub_);
    ImGui::Checkbox("Send video", &want_video_);
    ImGui::Checkbox("Send audio", &want_audio_);
    ImGui::Checkbox("Simulcast (3 layers)", &want_simulcast_);
    // 屏幕共享：勾选后视频源切换为 gdigrab 桌面抓屏（全屏 30fps），
    // 不勾选保持默认（无摄像头时的虚拟 testsrc 测试图）。
    ImGui::BeginDisabled(!want_video_);
    ImGui::Checkbox("Share screen (desktop capture)", &want_screen_);
    ImGui::EndDisabled();
    ImGui::EndDisabled();

    ImGui::Spacing();
    ImGui::BeginDisabled(busy);
    if (ImGui::Button(busy ? "Joining..." : "Join Room", ImVec2(380, 36))) {
        JoinConfig cfg;
        cfg.server = server_buf_;
        cfg.room = room_buf_;
        cfg.name = name_buf_;
        cfg.input_file = file_buf_;
        cfg.token = token_buf_;
        cfg.publish = want_pub_;
        cfg.subscribe = want_sub_;
        cfg.send_video = want_video_;
        cfg.send_audio = want_audio_;
        cfg.simulcast = want_simulcast_;
        cfg.screen_capture = want_screen_ && want_video_;
        controller_.PostJoin(std::move(cfg));
    }
    ImGui::EndDisabled();

    if (!snap.last_error.empty()) {
        ImGui::Spacing();
        ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "Error: %s",
                           snap.last_error.c_str());
    }
    ImGui::Spacing();
    ImGui::TextDisabled("Status: %s", snap.phase.c_str());
    ImGui::EndChild();
}

void AppUI::DrawMemberPanel() {
    const UiSnapshot snap = controller_.Snapshot();
    ImGui::BeginChild("members", ImVec2(300, 0), true);
    ImGui::Text("Members / Streams (%zu)", snap.sub.producers.size());
    ImGui::Separator();

    // 本端信息。
    ImGui::TextColored(ImVec4(0.5f, 1.0f, 0.5f, 1.0f), "Me: %s",
                       snap.name.c_str());
    ImGui::TextDisabled("  room=%s peer=%s", snap.room.c_str(),
                        snap.self_peer_id.c_str());
    if (snap.publish.active) {
        ImGui::TextDisabled("  publish: %s, pkts=%llu",
                            snap.publish.capturing ? "capturing" : "idle",
                            static_cast<unsigned long long>(
                                snap.publish.packets));
    }
    ImGui::Separator();

    // 按需订阅：UI 进房默认不订阅任何人（subscribe_all=false），watch 集
    // 即"已订阅成员名单"。每个成员一行 Subscribe/Unsubscribe 切换。
    ImGui::TextDisabled("Subscribe on demand:");
    std::vector<std::string> members;  // 去重后的成员名（保持出现顺序）
    for (const auto& p : snap.sub.producers) {
        if (std::find(members.begin(), members.end(), p.name) ==
            members.end()) {
            members.push_back(p.name);
        }
    }
    if (members.empty()) {
        ImGui::TextDisabled("(no remote streams yet)");
    }
    for (const auto& n : members) {
        const auto wit = std::find(snap.sub.watch.begin(),
                                   snap.sub.watch.end(), n);
        const bool watching = wit != snap.sub.watch.end();
        std::string label =
            watching ? ("Unsubscribe##" + n) : ("Subscribe##" + n);
        if (ImGui::SmallButton(label.c_str())) {
            if (watching) {
                controller_.PostUnwatch(n);
            } else {
                controller_.PostWatch(n);
            }
        }
        ImGui::SameLine();
        ImGui::Text("%s", n.c_str());
        // 每成员选档：可选项 = auto + 0..层数-1，由服务端上报的该成员视频
        // 空间层数决定（单流发布只有 auto，不显示不存在的档位）。成员有
        // 选档覆盖用覆盖值，否则 auto。
        int max_layers = 1;
        for (const auto& p : snap.sub.producers) {
            if (p.name == n && p.kind == "video" && p.spatial_layers > max_layers) {
                max_layers = p.spatial_layers;
            }
        }
        if (max_layers > 3) {
            max_layers = 3;  // setStreamType 目前最多 0/1/2 三档
        }
        std::string cur = "auto";
        const auto mit = snap.sub.member_stream_types.find(n);
        if (mit != snap.sub.member_stream_types.end()) {
            cur = mit->second;
        }
        int sel = 0;  // 0=auto，其余=层号+1
        if (cur != "auto") {
            sel = std::atoi(cur.c_str()) + 1;
        }
        if (sel < 0 || sel > max_layers) {
            sel = 0;
        }
        // 档位号显示为分辨率（0/1/2 → 180p/360p/720p），与格子标题一致。
        static const char* kLayerLabels[] = {"180p", "360p", "720p"};
        std::string items = "auto";
        for (int i = 0; i < max_layers; ++i) {
            items += '\0';
            items += kLayerLabels[i];
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(55);
        std::string cid = "##mstream" + n;
        if (ImGui::Combo(cid.c_str(), &sel, items.c_str())) {
            if (sel == 0) {
                controller_.PostSetMemberStreamType(n, "auto");
            } else {
                controller_.PostSetMemberStreamType(n,
                                                    std::to_string(sel - 1));
            }
        }
    }
    ImGui::Separator();

    // producer 列表。
    for (const auto& p : snap.sub.producers) {
        const char* kind_color =
            p.kind == "video" ? "[V]" : "[A]";
        ImGui::Text("%s %s", kind_color, p.name.c_str());
        ImGui::SameLine(220);
        ImGui::TextDisabled(p.active ? "active" : "pending");
        ImGui::TextDisabled("    %s frames=%llu", p.kind.c_str(),
                            static_cast<unsigned long long>(p.frames));
    }
    ImGui::EndChild();
}

void AppUI::DrawVideoGrid() {
    ImGui::BeginChild("video", ImVec2(0, 0), true);
    auto* grid = controller_.Grid();
    std::vector<demo::VideoCell> cells =
        (grid && host_attached_) ? grid->SnapshotVideoCells()
                                 : std::vector<demo::VideoCell>{};

    const ImVec2 avail = ImGui::GetContentRegionAvail();
    if (cells.empty()) {
        ImGui::SetCursorPos(ImVec2(avail.x * 0.5f - 100, avail.y * 0.5f));
        ImGui::TextDisabled("Waiting for remote video streams...");
        ImGui::EndChild();
        return;
    }

    const std::size_t n = cells.size();
    const int cols = static_cast<int>(std::ceil(std::sqrt(
        static_cast<double>(n == 0 ? 1 : n))));
    const int rows = static_cast<int>((n + cols - 1) / cols);
    const float cell_w = avail.x / static_cast<float>(cols);
    const float cell_h = avail.y / static_cast<float>(rows);

    for (std::size_t i = 0; i < n; ++i) {
        const auto& c = cells[i];
        ImGui::BeginChild(("cell" + std::to_string(i)).c_str(),
                          ImVec2(cell_w - 6, cell_h - 6), true);
        const ImVec2 inner = ImGui::GetContentRegionAvail();
        if (c.tex && c.width > 0) {
            float fw, fh;
            FitKeepRatio(c.width, c.height, inner.x, inner.y - 24, &fw, &fh);
            ImGui::SetCursorPosX((inner.x - fw) * 0.5f);
            ImGui::Image(reinterpret_cast<ImTextureID>(c.tex),
                         ImVec2(fw, fh));
        } else {
            ImGui::SetCursorPosY(inner.y * 0.5f);
            ImGui::TextDisabled("   (no video frame)");
        }
        ImGui::Text("%s", c.title.c_str());
        ImGui::EndChild();
        if ((i + 1) % static_cast<std::size_t>(cols) != 0) {
            ImGui::SameLine();
        }
    }
    ImGui::EndChild();
}

void AppUI::DrawControlBar() {
    const UiSnapshot snap = controller_.Snapshot();
    auto* grid = controller_.Grid();

    // 静音开关（媒体宿主）。
    bool muted = grid ? grid->Muted() : true;
    if (ImGui::Button(muted ? "Unmute" : "Mute")) {
        controller_.PostSetMuted(!muted);
    }
    ImGui::SameLine();

    // 屏幕共享：roadmap #14 未落地，置灰占位。
    ImGui::BeginDisabled(true);
    ImGui::Button("Share Screen (N/A)");
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("Blocked on roadmap #14 desktop capture (WGC/DDA); unavailable in P0");
    }
    ImGui::SameLine();

    ImGui::TextDisabled("  sessions=%zu frames=%llu", snap.sub.active_sessions,
                        static_cast<unsigned long long>(
                            snap.sub.total_frames));
    ImGui::SameLine(ImGui::GetWindowWidth() - 130);
    if (ImGui::Button("Leave Room", ImVec2(110, 0))) {
        controller_.PostLeave();
    }
}

void AppUI::DrawConference() {
    const UiSnapshot snap = controller_.Snapshot();
    // 顶部状态条。
    ImGui::Text("Room: %s   Name: %s   Status: %s", snap.room.c_str(),
                snap.name.c_str(), snap.phase.c_str());

    // toast：worker 每发一条反馈 toast_seq 递增，此处检测变化即重置计时，
    // 3.5 秒后自动隐藏；成功绿、失败红。
    if (snap.toast_seq != last_toast_seq_) {
        last_toast_seq_ = snap.toast_seq;
        toast_hide_at_ = ImGui::GetTime() + 3.5;
    }
    if (ImGui::GetTime() < toast_hide_at_ && !snap.toast_text.empty()) {
        ImGui::TextColored(snap.toast_ok ? ImVec4(0.3f, 0.85f, 0.3f, 1.0f)
                                         : ImVec4(0.9f, 0.35f, 0.3f, 1.0f),
                           "%s", snap.toast_text.c_str());
    }
    ImGui::Separator();

    // 主体：左成员面板 + 右视频网格。
    const float panel_h = ImGui::GetContentRegionAvail().y - 44;
    ImGui::BeginChild("body", ImVec2(0, panel_h), false);
    DrawMemberPanel();
    ImGui::SameLine();
    DrawVideoGrid();
    ImGui::EndChild();

    ImGui::Separator();
    DrawControlBar();
}

}  // namespace ui
