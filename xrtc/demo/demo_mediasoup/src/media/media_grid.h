#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

// 前置声明，避免在头文件里强制包含 SDL.h（宿主模式的接口形参用 void* 传递，
// 实现内部再 cast 回 SDL_Window*/SDL_Renderer*）。
struct SDL_Window;
struct SDL_Renderer;

namespace demo {

// 宿主模式下一路视频源的当前纹理槽位（只读快照）。纹理由 MediaGrid 在宿主
// 的 SDL_Renderer 上创建/更新/销毁，UI 仅用 tex 做 ImGui::Image，不取得所有权。
struct VideoCell {
    std::string id;     // 渲染源 id（当前等于对端 peerId）
    std::string title;  // 叠加标题（成员名，可能含当前档位）
    void* tex = nullptr;  // SDL_Texture*；尚无解码帧时为空
    int width = 0;      // 纹理宽（0 表示暂无帧）
    int height = 0;
};

// 多路上行媒体网格播放器：所有对端回传的 H.264 视频合并渲染到同一个 SDL
// 窗口（网格布局，源进出自动重排），Opus 音频统一混音后输出到一个声卡设备。
// 窗口内空格键为全局静音总开关（默认静音，避免本机开浏览器自测时回环啸叫）。
//
// 两种运行模式：
//   1) 内置窗口模式（默认，CLI/headless 路径）：Start() 自开 SDL 窗口/渲染器
//      与渲染线程，自管 Present。
//   2) 宿主模式（ImGui 会议 App）：AttachHost() 注入外部窗口/渲染器，不开线程、
//      不自 Present；宿主每帧调 PumpHost() 推进解码/纹理更新，再用
//      SnapshotVideoCells() 取纹理自行 ImGui::Image。音频混音设备两种模式共用。
//
// 渲染模型：解码与渲染解耦。每路源只保留最新一帧（latest-wins），唯一渲染
// 线程（或宿主线程）按固定节拍合成整窗；多路流帧率不一致不需要流间同步。
//
// AddSource/RemoveSource/Push*Frame 可在任意线程调用（内部只做拷贝入队，
// 持锁极短）—— xrtc 的 OnFrame 回调线程严禁阻塞。
class MediaGrid {
public:
    MediaGrid();
    ~MediaGrid();
    MediaGrid(const MediaGrid&) = delete;
    MediaGrid& operator=(const MediaGrid&) = delete;

    // 启动渲染线程。重复调用幂等；未链接 SDL2 时返回 false 并打印提示。
    bool Start();
    // 停止并释放窗口/解码器；析构自动调用。幂等。
    void Stop();

    // title 用于窗口标题栏的 [序号] 对照；重复 AddSource 同 id 会被忽略。
    void AddSource(const std::string& id, const std::string& title);
    void RemoveSource(const std::string& id);
    // 更新格子标题（如叠加当前档位 "name [360p]"），渲染线程下一帧生效。
    void SetSourceTitle(const std::string& id, const std::string& title);
    // 最近一帧渲染的格子尺寸；未启动/尚无渲染时返回 false。
    bool CellSize(std::uint32_t* width, std::uint32_t* height) const;

    void PushVideoFrame(const std::string& id, const std::uint8_t* data, std::size_t size,
                        std::int64_t pts_ms);
    void PushAudioFrame(const std::string& id, const std::uint8_t* data, std::size_t size,
                        std::int64_t pts_ms);

    // 用户点窗口右上角 X 时回调（渲染线程内触发，回调必须轻量、不得阻塞
    // 渲染线程）。用于通知主循环退出进程；未设置时维持旧行为：
    // 只停视频渲染、音频混音继续。
    void SetOnWindowClosed(std::function<void()> cb);

    // ---- 宿主模式（ImGui 会议 App）----
    // 注入外部 SDL_Window/Renderer（void* 以避免头文件强依赖 SDL.h）。
    // 成功后：不开内部渲染线程、不自建窗口/渲染器、不自 Present；仅初始化
    // 音频混音设备。宿主每帧调 PumpHost() 推进解码与纹理更新。
    // 与内置 Start()/Stop() 互斥；未链接 SDL2 时返回 false。
    bool AttachHost(void* sdl_window, void* sdl_renderer);
    // 宿主每帧调用：同步源集合、drain 解码队列、把最新帧更新进各源纹理。
    // 仅在宿主（UI）线程调用；内部不做 SDL_RenderPresent。
    void PumpHost();
    // 取当前全部视频源的纹理槽位快照（加锁，UI 线程调用）。
    std::vector<VideoCell> SnapshotVideoCells() const;
    // 宿主模式音频静音开关（默认静音）。
    void SetMuted(bool muted);
    bool Muted() const;
    // 释放宿主模式占用（音频设备/纹理），不触碰外部 window/renderer。幂等。
    void DetachHost();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace demo
