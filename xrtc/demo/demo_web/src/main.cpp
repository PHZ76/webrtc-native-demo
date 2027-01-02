#include "demo_log.h"

#include <cstdio>
#include <chrono>
#include <cstring>
#include <ctime>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include "rtc/xrtc_api.h"

#include "media/media_capture.h"
#include "signaling/xrtc_signaling_server.h"
#include "transport/xrtc_manager.h"

namespace {

// 每次运行把日志保存到 exe 同目录的新文件：xrtc 库日志经 SetLogSink 汇入，
// demo 自身的 stderr 输出经 freopen 汇入，单文件单流便于事后分析。
// 运行中可用 `Get-Content -Wait <log>` 实时跟踪。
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
                  "\\xrtc_demo_%04d%02d%02d_%02d%02d%02d.log",
                  tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
                  tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);
    const std::string log_path = dir + filename;

    if (std::freopen(log_path.c_str(), "w", stderr) == nullptr) {
        std::fprintf(stderr, "[demo] open log file failed: %s\n", log_path.c_str());
        return;
    }
    // 行缓冲：保证运行中日志及时落盘。
    std::setvbuf(stderr, nullptr, _IOLBF, 4096);

    xrtc::Library::SetLogSink([](xrtc::XrtcLogLevel, std::string_view line) {
        std::fwrite(line.data(), 1, line.size(), stderr);
    });

    // 重定向后控制台只剩 stdout；提示日志位置与入口。
    std::printf("[demo] logging to %s\n[demo] open http://<this-host>:28080/\n",
                log_path.c_str());
#endif
}

}  // namespace

int main()
{
    SetupFileLogging();

    if (!xrtc::Library::Init()) {
        demo::Logf("[demo] xrtc::Library::Init failed\n");
        return 1;
    }
    // 必须在 Init 之后：Init 内部会把级别重置为默认 INFO。
    xrtc::Library::SetLogLevel(xrtc::XrtcLogLevel::kDebug);
    demo::Logf("[demo] xrtc version=%s\n", xrtc::Library::GetVersion());

    demo::MediaCapture capture;
    demo::XRtcManager manager(capture);
    demo::XRtcSignalingServer signaling(manager);

    capture.Start(
        [&manager](std::shared_ptr<std::vector<std::uint8_t>> annexB, bool key, std::uint64_t ts) {
            manager.PushVideoFrame(std::move(annexB), key, ts);
        },
        [&manager](std::shared_ptr<std::vector<std::uint8_t>> pkt, std::uint64_t ts, std::uint64_t dur) {
            manager.PushAudioFrame(std::move(pkt), ts, dur);
        });

    // Wait for media threads to finish initialization (camera open, encoder setup, etc.)
    // Give both video and audio time to initialize. dshow probing can be slow.
    for (int i = 0; i < 100; ++i) {
        bool v = capture.HasVideo();
        bool a = capture.HasAudio();
        // Once audio is ready, give video a bit more time (up to 5s extra)
        if (a && (v || i >= 25)) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    demo::Logf("[demo] video=%d audio=%d - open http://<this-host>:28080/\n",
               static_cast<int>(capture.HasVideo()), static_cast<int>(capture.HasAudio()));

    signaling.RunBlocking();

    capture.Stop();
    xrtc::Library::Deinit();
    return 0;
}
