// ImGui 会议 App 顶层窗口（P0）。
//
// 负责：SDL2 窗口/渲染器 + ImGui(SDL2 + SDLRenderer) 帧循环；连接表单；
// 会议主界面（左侧成员/Producer 列表、右侧 ImGui::Image 视频网格、底部
// watch/选档/静音/离开控制）；屏幕共享按钮按 roadmap #14 未落地而置灰。
//
// 不直接做信令：所有动作经 ConferenceController 投到 worker 线程；本类只在
// UI 线程读 UiSnapshot() 与 MediaGrid 的纹理快照。
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "media/media_grid.h"
#include "ui/conference_controller.h"

namespace ui {

class AppUI {
public:
    AppUI();
    ~AppUI();

    AppUI(const AppUI&) = delete;
    AppUI& operator=(const AppUI&) = delete;

    // 初始化 SDL/ImGui 并进入帧循环，直到关窗或点离开退出。返回进程退出码。
    int Run();

private:
    bool InitSdl();
    void ShutdownSdl();
    void RenderFrame();
    void DrawConnectForm();
    void DrawConference();
    void DrawVideoGrid();
    void DrawMemberPanel();
    void DrawControlBar();

    ConferenceController controller_;

    // SDL/ImGui 句柄（void* 避免头文件强依赖；cpp 内 cast）。
    void* window_ = nullptr;    // SDL_Window*
    void* renderer_ = nullptr;  // SDL_Renderer*
    bool imgui_ready_ = false;
    bool running_ = false;
    bool host_attached_ = false;

    // 连接表单缓冲（char 数组供 ImGui::InputText）。
    static constexpr int kBuf = 256;
    char server_buf_[kBuf];
    char room_buf_[kBuf];
    char name_buf_[kBuf];
    char file_buf_[kBuf];
    char token_buf_[kBuf];  // 信令鉴权 token（可空；密码样式输入）
    bool want_pub_ = true;
    bool want_sub_ = true;
    bool want_video_ = true;
    bool want_audio_ = true;
    bool want_simulcast_ = false;
    // 桌面屏幕共享（gdigrab 抓全屏）作为视频源；勾选后忽略文件源。
    bool want_screen_ = false;

    // 弹错/状态缓存。
    std::string last_phase_;

    // toast：记录已显示的 toast 序号与隐藏时刻（ImGui 时间基准），检测到
    // 快照序号变化即重新开始计时显示。
    std::uint64_t last_toast_seq_ = 0;
    double toast_hide_at_ = 0.0;
};

}  // namespace ui
