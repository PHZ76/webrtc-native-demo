#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace demo {

// 多路上行媒体网格播放器：所有对端回传的 H.264 视频合并渲染到同一个 SDL
// 窗口（网格布局，源进出自动重排），Opus 音频统一混音后输出到一个声卡设备。
// 窗口内空格键为全局静音总开关（默认静音，避免本机开浏览器自测时回环啸叫）。
//
// 渲染模型：解码与渲染解耦。每路源只保留最新一帧（latest-wins），唯一渲染
// 线程按固定节拍合成整窗；多路流帧率不一致不需要流间同步。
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

    void PushVideoFrame(const std::string& id, const std::uint8_t* data, std::size_t size,
                        std::int64_t pts_ms);
    void PushAudioFrame(const std::string& id, const std::uint8_t* data, std::size_t size,
                        std::int64_t pts_ms);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace demo
