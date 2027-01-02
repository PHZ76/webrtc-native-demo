// 定义此宏跳过真实采集设备，直接使用 FFmpeg 虚拟音视频源（testsrc + anullsrc）
#define KVS_DEMO_USE_VIRTUAL_SOURCES

#include "demo_log.h"
#include "media/media_capture.h"

#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#endif

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavdevice/avdevice.h>
#include <libavformat/avformat.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libavutil/log.h>
#include <libavutil/mathematics.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#ifdef _WIN32
#include <debugapi.h>
#endif

namespace demo {
namespace {

// Log to both stderr and VS debug output (so messages appear in VS Output window)
static void vlog(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    char buf[1024];
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    demo::Logf("%s", buf);
#ifdef _WIN32
    OutputDebugStringA(buf);
#endif
}

/** H.264 默认目标码率见 MediaCapture::video_bitrate_bps_ 初始值（800kbps）；
 *  VBV + x264 nal-hrd=cbr 约束为近 CBR，降低单帧 RTP 包数便于验证 FEC。
 *  GCC 拥塞控制经 SetVideoBitrateBps 在关键帧边界重建编码器调整码率。 */

void pace_to_media_time(std::uint64_t pts_ms, bool& inited, std::uint64_t& first_pts_ms,
                        std::chrono::steady_clock::time_point& steady_t0)
{
    if (!inited) {
        inited = true;
        first_pts_ms = pts_ms;
        steady_t0 = std::chrono::steady_clock::now();
        return;
    }

    if (pts_ms < first_pts_ms) {
        return;
    }

    const auto offset = std::chrono::milliseconds(pts_ms - first_pts_ms);
    const auto target = steady_t0 + offset;
    const auto now = std::chrono::steady_clock::now();
    if (target > now) {
        std::this_thread::sleep_until(target);
    }
}

void free_format_input(AVFormatContext* p)
{
    AVFormatContext* t = p;
    if (t != nullptr) {
        avformat_close_input(&t);
    }
}

void free_codec_ctx(AVCodecContext* p)
{
    AVCodecContext* t = p;
    if (t != nullptr) {
        avcodec_free_context(&t);
    }
}

void free_frame(AVFrame* p)
{
    AVFrame* t = p;
    av_frame_free(&t);
}

void free_packet(AVPacket* p)
{
    AVPacket* t = p;
    av_packet_free(&t);
}

void free_swr(SwrContext* p)
{
    SwrContext* t = p;
    if (t != nullptr) {
        swr_free(&t);
    }
}

using FormatInputPtr = std::unique_ptr<AVFormatContext, decltype(&free_format_input)>;
using CodecCtxPtr = std::unique_ptr<AVCodecContext, decltype(&free_codec_ctx)>;
using FramePtr = std::unique_ptr<AVFrame, decltype(&free_frame)>;
using PacketPtr = std::unique_ptr<AVPacket, decltype(&free_packet)>;
using SwrPtr = std::unique_ptr<SwrContext, decltype(&free_swr)>;

struct SwsContextDeleter {
    void operator()(SwsContext* p) const
    {
        if (p != nullptr) {
            sws_freeContext(p);
        }
    }
};
using SwsPtr = std::unique_ptr<SwsContext, SwsContextDeleter>;

struct AudioFifoDeleter {
    void operator()(AVAudioFifo* p) const
    {
        if (p != nullptr) {
            av_audio_fifo_free(p);
        }
    }
};
using AudioFifoPtr = std::unique_ptr<AVAudioFifo, AudioFifoDeleter>;

#ifdef _WIN32
static bool dshow_description_suggests_video_camera(const char* desc)
{
    if (desc == nullptr || desc[0] == '\0') {
        return false;
    }
    std::string lowered;
    lowered.reserve(std::strlen(desc));
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(desc); *p != '\0'; ++p) {
        lowered.push_back(static_cast<char>(std::tolower(*p)));
    }
    return lowered.find("camera") != std::string::npos || lowered.find("webcam") != std::string::npos;
}

static void dshow_probe_options(AVDictionary** opts)
{
    // Default probes can be too small for virtual cameras (e.g. OBS Virtual Camera).
    av_dict_set(opts, "analyzeduration", "10000000", 0);
    av_dict_set(opts, "probesize", "10000000", 0);
}

static void ensure_win32_com_for_dshow_thread()
{
    thread_local bool once = false;
    if (once) {
        return;
    }
    once = true;
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    (void)(hr == S_OK || hr == S_FALSE || hr == RPC_E_CHANGED_MODE);
}

static bool dshow_try_candidate(const AVInputFormat* ifmt, bool want_video, const std::string& cand,
                                std::string* url_out)
{
    const int prev_av_log = av_log_get_level();
    av_log_set_level(AV_LOG_FATAL);
    AVFormatContext* probe = nullptr;
    AVDictionary* opts = nullptr;
    dshow_probe_options(&opts);
    const int open_err = avformat_open_input(&probe, cand.c_str(), ifmt, &opts);
    av_dict_free(&opts);
    if (open_err != 0) {
        av_log_set_level(prev_av_log);
        return false;
    }
    bool ok = false;
    if (avformat_find_stream_info(probe, nullptr) >= 0) {
        const AVMediaType need = want_video ? AVMEDIA_TYPE_VIDEO : AVMEDIA_TYPE_AUDIO;
        const int si = av_find_best_stream(probe, need, -1, -1, nullptr, 0);
        ok = (si >= 0);
        if (ok && url_out != nullptr) {
            *url_out = cand;
        }
    }
    avformat_close_input(&probe);
    av_log_set_level(prev_av_log);
    return ok;
}

bool first_dshow_url(bool want_video, std::string* url_out)
{
    static std::mutex probe_mu;
    std::lock_guard<std::mutex> lock(probe_mu);

    ensure_win32_com_for_dshow_thread();

    const AVInputFormat* ifmt = av_find_input_format("dshow");
    if (!ifmt) {
        vlog("[MediaCapture] dshow not available\n");
        return false;
    }

    if (want_video) {
        const char* env = std::getenv("KVS_DEMO_DSHOW_VIDEO");
        if (env != nullptr && env[0] != '\0') {
            const std::string cand = std::string("video=") + env;
            if (dshow_try_candidate(ifmt, true, cand, url_out)) {
                vlog( "[MediaCapture] dshow video opened via KVS_DEMO_DSHOW_VIDEO\n");
                return true;
            }
            vlog( "[MediaCapture] KVS_DEMO_DSHOW_VIDEO set but open failed; continuing probe\n");
        }
    }

    AVDeviceInfoList* list = nullptr;
    const int list_rc = avdevice_list_input_sources(ifmt, nullptr, nullptr, &list);
    const bool have_list = (list_rc >= 0 && list != nullptr && list->nb_devices > 0);

    if (have_list) {
        constexpr const char* kVideoKsCategoryGuid = "65e8773d-8f56-11d0-a3b9-00a0c9223196";
        for (int i = 0; i < list->nb_devices; ++i) {
            const char* name = list->devices[i]->device_name;
            if (name == nullptr || name[0] == '\0') {
                continue;
            }
            if (!want_video) {
                if (std::strstr(name, kVideoKsCategoryGuid) != nullptr) {
                    continue;
                }
                if (dshow_description_suggests_video_camera(list->devices[i]->device_description)) {
                    continue;
                }
            }
            const char* desc = list->devices[i]->device_description;
            const int pass_limit = want_video ? 2 : 1;
            for (int pass = 0; pass < pass_limit; ++pass) {
                const char* suffix = name;
                if (want_video && pass == 1) {
                    if (desc == nullptr || desc[0] == '\0' || std::strcmp(desc, name) == 0) {
                        continue;
                    }
                    suffix = desc;
                }
                const std::string cand = std::string(want_video ? "video=" : "audio=") + suffix;
                if (dshow_try_candidate(ifmt, want_video, cand, url_out)) {
                    avdevice_free_list_devices(&list);
                    return true;
                }
            }
        }
        avdevice_free_list_devices(&list);
        list = nullptr;
    } else {
        if (list != nullptr) {
            avdevice_free_list_devices(&list);
            list = nullptr;
        }
        vlog( "[MediaCapture] dshow device list failed or empty\n");
    }

    if (want_video) {
        static const char* kFallbackVideoSuffix[] = {"OBS Virtual Camera", nullptr};
        for (int fi = 0; kFallbackVideoSuffix[fi] != nullptr; ++fi) {
            const std::string cand = std::string("video=") + kFallbackVideoSuffix[fi];
            if (dshow_try_candidate(ifmt, true, cand, url_out)) {
                vlog( "[MediaCapture] dshow video opened via fallback \"%s\" (list API unavailable)\n",
                        kFallbackVideoSuffix[fi]);
                return true;
            }
        }
    }

    return false;
}
#endif

FramePtr make_frame()
{
    return FramePtr(av_frame_alloc(), free_frame);
}

PacketPtr make_packet()
{
    return PacketPtr(av_packet_alloc(), free_packet);
}

bool open_lavfi_anullsrc_48k_stereo(FormatInputPtr& ifmt)
{
    const AVInputFormat* lavfi = av_find_input_format("lavfi");
    if (lavfi == nullptr) {
        return false;
    }
    AVFormatContext* raw = nullptr;
    // Matches encoder: 48 kHz stereo Opus downstream.
    const char* graph = "anullsrc=r=48000:cl=stereo";
    if (avformat_open_input(&raw, graph, lavfi, nullptr) < 0) {
        return false;
    }
    ifmt.reset(raw);
    return true;
}

bool open_lavfi_testsrc_placeholder(FormatInputPtr& ifmt)
{
    const AVInputFormat* lavfi = av_find_input_format("lavfi");
    if (lavfi == nullptr) {
        return false;
    }
    AVFormatContext* raw = nullptr;
    // Aligns with RunVideoThread encoder defaults: 640x480 @ 15fps (YUV420P after swscale).
    const char* graph = "testsrc=s=640x480:r=15";
    if (avformat_open_input(&raw, graph, lavfi, nullptr) < 0) {
        return false;
    }
    ifmt.reset(raw);
    return true;
}

} // namespace

void MediaCapture::Start(EncodedVideoFn on_video, EncodedAudioFn on_audio)
{
    if (run_.exchange(true)) {
        return;
    }
    {
        std::lock_guard<std::mutex> lk(cb_mu_);
        on_video_ = std::move(on_video);
        on_audio_ = std::move(on_audio);
    }

    avdevice_register_all();
    avformat_network_init();
    av_log_set_level(AV_LOG_ERROR);

    has_video_ = false;
    has_audio_ = false;

    video_thread_ = std::thread(&MediaCapture::RunVideoThread, this);
    audio_thread_ = std::thread(&MediaCapture::RunAudioThread, this);
}

void MediaCapture::Stop()
{
    if (!run_.exchange(false)) {
        return;
    }
    if (video_thread_.joinable()) {
        video_thread_.join();
    }
    if (audio_thread_.joinable()) {
        audio_thread_.join();
    }
    {
        std::lock_guard<std::mutex> lk(cb_mu_);
        on_video_ = nullptr;
        on_audio_ = nullptr;
    }
}

void MediaCapture::SetVideoBitrateBps(std::uint32_t bps)
{
    const std::uint32_t clamped = std::clamp<std::uint32_t>(bps, 50 * 1000, 8 * 1000 * 1000);
    if (clamped != video_bitrate_bps_.load()) {
        pending_video_bitrate_bps_.store(clamped);
    }
}

void MediaCapture::RunVideoThread()
{
    has_video_ = false;

    FormatInputPtr ifmt(nullptr, free_format_input);
    CodecCtxPtr dec(nullptr, free_codec_ctx);
    CodecCtxPtr enc(nullptr, free_codec_ctx);
    SwsPtr sws(nullptr);
    FramePtr frame = make_frame();
    FramePtr encframe = make_frame();
    PacketPtr pkt = make_packet();
    const AVCodec* decoder = nullptr;
    int vi = -1;
    bool should_pace_video = false;

    // 本地文件源（xrtc_sfu --file）：解封装后走与摄像头相同的 解码→编码 路径；
    // 文件按媒体时钟回放（pace），读到 EOF 循环回卷。
    if (!input_file_.empty()) {
        AVFormatContext* raw = nullptr;
        if (avformat_open_input(&raw, input_file_.c_str(), nullptr, nullptr) < 0) {
            vlog("[MediaCapture] video: open input file '%s' failed\n", input_file_.c_str());
            return;
        }
        ifmt.reset(raw);
        should_pace_video = true;
        if (avformat_find_stream_info(ifmt.get(), nullptr) < 0) {
            vlog("[MediaCapture] video: input file find_stream_info failed\n");
            return;
        }
        if (av_find_best_stream(ifmt.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0) < 0) {
            vlog("[MediaCapture] video: input file has no video stream\n");
            return;
        }
        vlog("[MediaCapture] video: using input file '%s'\n", input_file_.c_str());
    }

#ifdef KVS_DEMO_USE_VIRTUAL_SOURCES
    // 强制使用虚拟视频源（已打开文件源时跳过）
    if (!ifmt) {
        if (!open_lavfi_testsrc_placeholder(ifmt)) {
            vlog("[MediaCapture] video: lavfi testsrc unavailable or failed\n");
            return;
        }
        vlog("[MediaCapture] video: using lavfi test pattern (KVS_DEMO_USE_VIRTUAL_SOURCES)\n");
        should_pace_video = true;
        if (avformat_find_stream_info(ifmt.get(), nullptr) < 0) {
            vlog("[MediaCapture] video: lavfi find_stream_info failed\n");
            return;
        }
    }
#else
    auto try_open_video_source = [&](FormatInputPtr& out) -> bool {
#ifdef _WIN32
        std::string url;
        if (first_dshow_url(true, &url)) {
            const AVInputFormat* dshow = av_find_input_format("dshow");
            if (dshow != nullptr) {
                AVFormatContext* raw = nullptr;
                AVDictionary* opts = nullptr;
                dshow_probe_options(&opts);
                if (avformat_open_input(&raw, url.c_str(), dshow, &opts) >= 0) {
                    out.reset(raw);
                }
                av_dict_free(&opts);
            }
        }
#else
        const AVInputFormat* v4l2 = av_find_input_format("v4l2");
        if (v4l2 != nullptr) {
            AVFormatContext* raw = nullptr;
            if (avformat_open_input(&raw, "/dev/video0", v4l2, nullptr) >= 0) {
                out.reset(raw);
            }
        }
#endif
        return out != nullptr;
    };

    // Try real camera first (file source already opened skips this)
    if (!ifmt) {
        try_open_video_source(ifmt);
    }

    // If we opened a device, verify it actually has a video stream
    if (ifmt) {
        if (avformat_find_stream_info(ifmt.get(), nullptr) < 0 ||
            av_find_best_stream(ifmt.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0) < 0) {
            vlog("[MediaCapture] video: dshow device has no video stream, falling back to lavfi\n");
            ifmt.reset(nullptr);
        }
    }

    // Fallback to lavfi test pattern if no usable camera
    if (!ifmt) {
        if (!open_lavfi_testsrc_placeholder(ifmt)) {
            vlog("[MediaCapture] video: lavfi testsrc unavailable or failed\n");
            return;
        }
        vlog("[MediaCapture] video: using lavfi test pattern (no camera; audio unaffected)\n");
        should_pace_video = true;
        if (avformat_find_stream_info(ifmt.get(), nullptr) < 0) {
            vlog("[MediaCapture] video: lavfi find_stream_info failed\n");
            return;
        }
    }
#endif

    vi = av_find_best_stream(ifmt.get(), AVMEDIA_TYPE_VIDEO, -1, -1, &decoder, 0);
    if (vi < 0 || decoder == nullptr) {
        vlog( "[MediaCapture] video: no video stream in source\n");
        return;
    }
    {
        AVCodecContext* raw = avcodec_alloc_context3(decoder);
        if (raw == nullptr) {
            return;
        }
        dec.reset(raw);
    }
    avcodec_parameters_to_context(dec.get(), ifmt.get()->streams[vi]->codecpar);
    if (avcodec_open2(dec.get(), decoder, nullptr) < 0) {
        return;
    }

    // 须与实际送到编码器的帧率一致，否则 x264 按错误 fps 做码控，目标 2Mbps 会变成约 2Mbps×(实际fps/假定fps)
    AVRational enc_fps = av_guess_frame_rate(ifmt.get(), ifmt.get()->streams[vi], nullptr);
    if (enc_fps.num <= 0 || enc_fps.den <= 0) {
        enc_fps = ifmt.get()->streams[vi]->avg_frame_rate;
    }
    if (enc_fps.num <= 0 || enc_fps.den <= 0) {
        enc_fps = AVRational{30, 1};
    }
    av_reduce(&enc_fps.num, &enc_fps.den, enc_fps.num, enc_fps.den, 65535);

    const AVCodec* enc_c = avcodec_find_encoder(AV_CODEC_ID_H264);
    if (enc_c == nullptr) {
        return;
    }
    // 编码器打开（初始与 GCC 码率联动重建共用）：FFmpeg 不支持运行时改
    // bit_rate，只能重建编码器上下文；重建后 x264 首帧必为 IDR。
    auto open_encoder = [&](std::uint32_t bitrate_bps) -> bool {
        CodecCtxPtr fresh(nullptr, free_codec_ctx);
        {
            AVCodecContext* raw = avcodec_alloc_context3(enc_c);
            if (raw == nullptr) {
                return false;
            }
            fresh.reset(raw);
        }
        fresh->width = dec->width > 0 ? dec->width : 640;
        fresh->height = dec->height > 0 ? dec->height : 480;
        if (fresh->width % 2 != 0) {
            fresh->width += 1;
        }
        if (fresh->height % 2 != 0) {
            fresh->height += 1;
        }
        fresh->time_base = AVRational{1, 90000};
        fresh->framerate = enc_fps;
        {
            const int fps_i = enc_fps.den > 0 ? static_cast<int>(
                                  (static_cast<std::int64_t>(enc_fps.num) + enc_fps.den / 2) / enc_fps.den)
                                              : 30;
            fresh->gop_size = 5 * fps_i;
        }
        fresh->max_b_frames = 0;
        fresh->pix_fmt = AV_PIX_FMT_YUV420P;
        fresh->bit_rate = static_cast<int64_t>(bitrate_bps);
        fresh->rc_max_rate = static_cast<int64_t>(bitrate_bps);
        // VBV 缓冲约 1s@目标码率，配合 x264 vbv-* 限制峰值
        fresh->rc_buffer_size = static_cast<int>(bitrate_bps);
        fresh->profile = FF_PROFILE_H264_CONSTRAINED_BASELINE;

        AVDictionary* x264opts = nullptr;
        av_dict_set(&x264opts, "preset", "veryfast", 0);
        av_dict_set(&x264opts, "tune", "zerolatency", 0);
        av_dict_set(&x264opts, "bf", "0", 0);
        av_dict_set(&x264opts, "nal-hrd", "cbr", 0);
        av_dict_set(&x264opts, "force-cfr", "1", 0);
        // x264 文档：ratetol 越小越接近严格 CBR（0.01 很严）
        av_dict_set(&x264opts, "ratetol", "0.01", 0);
        {
            char vbv_kbps[32];
            std::snprintf(vbv_kbps, sizeof(vbv_kbps), "%u", bitrate_bps / 1000);
            av_dict_set(&x264opts, "vbv-maxrate", vbv_kbps, 0);
            av_dict_set(&x264opts, "vbv-bufsize", vbv_kbps, 0);
        }

        if (avcodec_open2(fresh.get(), enc_c, &x264opts) < 0) {
            av_dict_free(&x264opts);
            return false;
        }
        av_dict_free(&x264opts);
        enc = std::move(fresh);
        video_bitrate_bps_.store(bitrate_bps);
        return true;
    };
    if (!open_encoder(video_bitrate_bps_.load())) {
        return;
    }

    {
        SwsContext* raw = sws_getContext(dec->width, dec->height, dec->pix_fmt, enc->width, enc->height, enc->pix_fmt,
                                         SWS_BICUBIC, nullptr, nullptr, nullptr);
        if (raw == nullptr) {
            return;
        }
        sws.reset(raw);
    }

    encframe->format = enc->pix_fmt;
    encframe->width = enc->width;
    encframe->height = enc->height;
    if (av_frame_get_buffer(encframe.get(), 0) < 0) {
        return;
    }

    has_video_ = true;

    bool video_ts_steady_inited = false;
    std::chrono::steady_clock::time_point video_ts_steady_t0{};
    bool video_pace_inited = false;
    std::uint64_t video_pace_first_ts_ms = 0;
    std::chrono::steady_clock::time_point video_pace_t0{};
    // 文件源循环回放：pts 偏移（流 time_base 单位）保证回卷后编码器 pts 单调。
    std::int64_t file_pts_offset_tb = 0;
    std::int64_t last_frame_pts_tb = -1;
    std::int64_t last_frame_duration_tb = 1;

    while (run_.load()) {
        const int r = av_read_frame(ifmt.get(), pkt.get());
        if (r < 0) {
            if (!input_file_.empty() && r == AVERROR_EOF) {
                // 文件源循环回放：回卷到开头并冲刷解码器。
                if (last_frame_pts_tb >= 0) {
                    file_pts_offset_tb = last_frame_pts_tb + last_frame_duration_tb;
                }
                av_seek_frame(ifmt.get(), -1, 0, AVSEEK_FLAG_BACKWARD);
                avcodec_flush_buffers(dec.get());
                continue;
            }
            break;
        }
        if (pkt->stream_index != vi) {
            av_packet_unref(pkt.get());
            continue;
        }
        if (avcodec_send_packet(dec.get(), pkt.get()) < 0) {
            av_packet_unref(pkt.get());
            continue;
        }
        av_packet_unref(pkt.get());
        while (avcodec_receive_frame(dec.get(), frame.get()) == 0) {
            // GCC 码率联动：编码前应用待生效的新码率（重建编码器）。
            const std::uint32_t pending_br = pending_video_bitrate_bps_.exchange(0);
            if (pending_br != 0 && pending_br != video_bitrate_bps_.load()) {
                vlog("[MediaCapture] video: apply GCC bitrate %u -> %u bps (encoder reopen)\n",
                     video_bitrate_bps_.load(), pending_br);
                if (!open_encoder(pending_br)) {
                    break;
                }
            }
            sws_scale(sws.get(), frame->data, frame->linesize, 0, frame->height, encframe->data, encframe->linesize);
            const std::int64_t bet = frame->best_effort_timestamp == AV_NOPTS_VALUE
                                         ? 0
                                         : frame->best_effort_timestamp;
            if (!input_file_.empty()) {
                last_frame_pts_tb = bet + file_pts_offset_tb;
                if (frame->duration > 0) {
                    last_frame_duration_tb = frame->duration;
                }
            }
            encframe->pts =
                av_rescale_q(bet + file_pts_offset_tb, ifmt.get()->streams[vi]->time_base, enc->time_base);
            // 响应远端 PLI/FIR：强制下一帧为 IDR。libx264 把输入帧的
            // AV_PICTURE_TYPE_I 映射为 X264_TYPE_KEYFRAME（IDR）；encframe
            // 跨循环复用，无请求时必须显式复位，避免后续帧被误标为 I 帧。
            // key_frame 字段在 FFmpeg 7 已弃用，改用 AV_FRAME_FLAG_KEY。
            if (key_frame_requested_.exchange(false)) {
                encframe->pict_type = AV_PICTURE_TYPE_I;
                encframe->flags |= AV_FRAME_FLAG_KEY;
                vlog("[MediaCapture] video: force IDR on remote keyframe request\n");
            } else {
                encframe->pict_type = AV_PICTURE_TYPE_NONE;
                encframe->flags &= ~AV_FRAME_FLAG_KEY;
            }
            if (avcodec_send_frame(enc.get(), encframe.get()) < 0) {
                continue;
            }
            while (avcodec_receive_packet(enc.get(), pkt.get()) == 0) {
                const bool key = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
                auto buf = std::make_shared<std::vector<std::uint8_t>>(pkt->data, pkt->data + pkt->size);
                std::uint64_t ts = 0;
                bool ts_ok = false;
                if (pkt->pts != AV_NOPTS_VALUE && enc->time_base.den > 0) {
                    const std::int64_t scaled = av_rescale_q(pkt->pts, enc->time_base, AVRational{1, 1000});
                    if (scaled >= 0) {
                        ts = static_cast<std::uint64_t>(scaled);
                        ts_ok = true;
                    }
                }
                if (!ts_ok) {
                    if (!video_ts_steady_inited) {
                        video_ts_steady_t0 = std::chrono::steady_clock::now();
                        video_ts_steady_inited = true;
                    }
                    ts = static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                              video_ts_steady_t0)
                            .count());
                }
                if (should_pace_video) {
                    pace_to_media_time(ts, video_pace_inited, video_pace_first_ts_ms, video_pace_t0);
                }
                EncodedVideoFn cb;
                {
                    std::lock_guard<std::mutex> lk(cb_mu_);
                    cb = on_video_;
                }
                if (cb) {
                    cb(buf, key, ts);
                }
                av_packet_unref(pkt.get());
            }
        }
    }
}

void MediaCapture::RunAudioThread()
{
    has_audio_ = false;

    FormatInputPtr ifmt(nullptr, free_format_input);
    CodecCtxPtr dec_ctx(nullptr, free_codec_ctx);
    CodecCtxPtr enc_ctx(nullptr, free_codec_ctx);
    SwrPtr swr(nullptr, free_swr);
    AudioFifoPtr fifo(nullptr);
    FramePtr frame = make_frame();
    FramePtr encfrm = make_frame();
    PacketPtr pkt = make_packet();
    const AVCodec* dec = nullptr;
    int ai = -1;
    bool should_pace_audio = false;

    // 本地文件源（xrtc_sfu --file）：与视频线程各自独立打开同一文件，取音频流。
    // 文件无音轨不算错误，仅无音频输出（不影响视频）。
    if (!input_file_.empty()) {
        AVFormatContext* raw = nullptr;
        if (avformat_open_input(&raw, input_file_.c_str(), nullptr, nullptr) < 0) {
            vlog("[MediaCapture] audio: open input file '%s' failed\n", input_file_.c_str());
            return;
        }
        ifmt.reset(raw);
        should_pace_audio = true;
        if (avformat_find_stream_info(ifmt.get(), nullptr) < 0) {
            vlog("[MediaCapture] audio: input file find_stream_info failed\n");
            return;
        }
        if (av_find_best_stream(ifmt.get(), AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0) < 0) {
            vlog("[MediaCapture] audio: input file has no audio stream\n");
            return;
        }
        vlog("[MediaCapture] audio: using input file '%s'\n", input_file_.c_str());
    }

#ifdef KVS_DEMO_USE_VIRTUAL_SOURCES
    // 强制使用虚拟音频源（已打开文件源时跳过）
    if (!ifmt) {
        if (!open_lavfi_anullsrc_48k_stereo(ifmt)) {
            vlog("[MediaCapture] audio: lavfi anullsrc unavailable or failed\n");
            return;
        }
        vlog("[MediaCapture] audio: using lavfi silence (KVS_DEMO_USE_VIRTUAL_SOURCES)\n");
        should_pace_audio = true;
    }
#else
#ifdef _WIN32
    std::string url;
    if (!ifmt && first_dshow_url(false, &url)) {
        const AVInputFormat* dshow = av_find_input_format("dshow");
        if (dshow != nullptr) {
            AVFormatContext* raw = nullptr;
            AVDictionary* opts = nullptr;
            dshow_probe_options(&opts);
            if (avformat_open_input(&raw, url.c_str(), dshow, &opts) >= 0) {
                ifmt.reset(raw);
            }
            av_dict_free(&opts);
        }
    }
    if (!ifmt) {
        if (!open_lavfi_anullsrc_48k_stereo(ifmt)) {
            vlog("[MediaCapture] audio: lavfi anullsrc unavailable or failed\n");
            return;
        }
        vlog("[MediaCapture] audio: using lavfi silence (no microphone capture; video unaffected)\n");
        should_pace_audio = true;
    }
#else
    const AVInputFormat* pulse = av_find_input_format("pulse");
    if (pulse == nullptr) {
        pulse = av_find_input_format("alsa");
    }
    if (!ifmt && pulse != nullptr) {
        AVFormatContext* raw = nullptr;
        if (avformat_open_input(&raw, "default", pulse, nullptr) >= 0) {
            ifmt.reset(raw);
        } else {
            vlog("[MediaCapture] pulse/alsa open failed\n");
        }
    }
    if (!ifmt) {
        if (!open_lavfi_anullsrc_48k_stereo(ifmt)) {
            vlog( "[MediaCapture] audio: lavfi anullsrc unavailable or failed\n");
            return;
        }
        vlog( "[MediaCapture] audio: using lavfi silence (no pulse/alsa; video unaffected)\n");
        should_pace_audio = true;
    }
#endif
#endif // !KVS_DEMO_USE_VIRTUAL_SOURCES

    if (avformat_find_stream_info(ifmt.get(), nullptr) < 0) {
        vlog( "[MediaCapture] audio find_stream_info failed\n");
        return;
    }
    ai = av_find_best_stream(ifmt.get(), AVMEDIA_TYPE_AUDIO, -1, -1, &dec, 0);
    if (ai < 0 || dec == nullptr) {
        return;
    }
    {
        AVCodecContext* raw = avcodec_alloc_context3(dec);
        if (raw == nullptr) {
            return;
        }
        dec_ctx.reset(raw);
    }
    avcodec_parameters_to_context(dec_ctx.get(), ifmt.get()->streams[ai]->codecpar);
    if (avcodec_open2(dec_ctx.get(), dec, nullptr) < 0) {
        return;
    }

    const AVCodec* enc = avcodec_find_encoder(AV_CODEC_ID_OPUS);
    if (enc == nullptr) {
        return;
    }
    {
        AVCodecContext* raw = avcodec_alloc_context3(enc);
        if (raw == nullptr) {
            return;
        }
        enc_ctx.reset(raw);
    }
    enc_ctx->sample_rate = 48000;
    enc_ctx->bit_rate = 64000;
    av_channel_layout_default(&enc_ctx->ch_layout, 2);
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
#if defined(__clang__) || (defined(__GNUC__) && !defined(_MSC_VER))
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
    enc_ctx->sample_fmt = enc->sample_fmts != nullptr ? enc->sample_fmts[0] : AV_SAMPLE_FMT_FLTP;
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
#if defined(__clang__) || (defined(__GNUC__) && !defined(_MSC_VER))
#pragma GCC diagnostic pop
#endif
    enc_ctx->time_base = AVRational{1, enc_ctx->sample_rate};

    AVDictionary* opus_opts = nullptr;
    av_dict_set(&opus_opts, "vbr", "off", 0);
    av_dict_set(&opus_opts, "application", "audio", 0);
    // SDP fmtp 已声明 useinbandfec=1，编码器须真正产出 FEC；
    // libopus 仅在预期丢包率非零时插入 FEC。
    av_dict_set(&opus_opts, "fec", "1", 0);
    av_dict_set(&opus_opts, "packet_loss", "10", 0);
    if (avcodec_open2(enc_ctx.get(), enc, &opus_opts) < 0) {
        av_dict_free(&opus_opts);
        return;
    }
    av_dict_free(&opus_opts);

    const int frame_size = enc_ctx->frame_size > 0 ? enc_ctx->frame_size : 960;
    {
        SwrContext* raw = swr_alloc();
        if (raw == nullptr) {
            return;
        }
        swr.reset(raw);
    }
    av_opt_set_chlayout(swr.get(), "in_chlayout", &dec_ctx->ch_layout, 0);
    av_opt_set_int(swr.get(), "in_sample_rate", dec_ctx->sample_rate, 0);
    av_opt_set_sample_fmt(swr.get(), "in_sample_fmt", dec_ctx->sample_fmt, 0);
    av_opt_set_chlayout(swr.get(), "out_chlayout", &enc_ctx->ch_layout, 0);
    av_opt_set_int(swr.get(), "out_sample_rate", enc_ctx->sample_rate, 0);
    av_opt_set_sample_fmt(swr.get(), "out_sample_fmt", enc_ctx->sample_fmt, 0);
    if (swr_init(swr.get()) < 0) {
        return;
    }

    {
        AVAudioFifo* raw = av_audio_fifo_alloc(enc_ctx->sample_fmt, enc_ctx->ch_layout.nb_channels, frame_size * 4);
        if (raw == nullptr) {
            return;
        }
        fifo.reset(raw);
    }

    encfrm->format = enc_ctx->sample_fmt;
    av_channel_layout_copy(&encfrm->ch_layout, &enc_ctx->ch_layout);
    encfrm->sample_rate = enc_ctx->sample_rate;
    encfrm->nb_samples = frame_size;
    if (av_frame_get_buffer(encfrm.get(), 0) < 0) {
        return;
    }

    has_audio_ = true;

    std::int64_t audio_pts = 0;
    std::uint64_t audio_pres_ts_ms = 0;
    bool audio_pace_inited = false;
    std::uint64_t audio_pace_first_ts_ms = 0;
    std::chrono::steady_clock::time_point audio_pace_t0{};

    while (run_.load()) {
        const int r = av_read_frame(ifmt.get(), pkt.get());
        if (r < 0) {
            if (!input_file_.empty() && r == AVERROR_EOF) {
                // 文件源循环回放；音频 pts 为自增计数，天然单调，无需偏移。
                av_seek_frame(ifmt.get(), -1, 0, AVSEEK_FLAG_BACKWARD);
                avcodec_flush_buffers(dec_ctx.get());
                continue;
            }
            break;
        }
        if (pkt->stream_index != ai) {
            av_packet_unref(pkt.get());
            continue;
        }
        if (avcodec_send_packet(dec_ctx.get(), pkt.get()) < 0) {
            av_packet_unref(pkt.get());
            continue;
        }
        av_packet_unref(pkt.get());
        while (avcodec_receive_frame(dec_ctx.get(), frame.get()) == 0) {
            const std::int64_t delay = swr_get_delay(swr.get(), dec_ctx->sample_rate);
            std::int64_t out_cap =
                av_rescale_rnd(delay + frame->nb_samples, enc_ctx->sample_rate, dec_ctx->sample_rate, AV_ROUND_UP);
            if (out_cap < 1) {
                out_cap = frame->nb_samples;
            }
            uint8_t** dst_data = nullptr;
            int dst_linesize = 0;
            const int out_samples = static_cast<int>(out_cap) + 256;
            if (av_samples_alloc_array_and_samples(&dst_data, &dst_linesize, enc_ctx->ch_layout.nb_channels, out_samples,
                                                   enc_ctx->sample_fmt, 0) < 0) {
                continue;
            }
            const int got =
                swr_convert(swr.get(), dst_data, out_samples, (const uint8_t**)frame->extended_data, frame->nb_samples);
            if (got > 0) {
                (void)av_audio_fifo_write(fifo.get(), reinterpret_cast<void**>(dst_data), got);
            }
            av_freep(&dst_data[0]);
            av_freep(&dst_data);

            while (av_audio_fifo_size(fifo.get()) >= frame_size) {
                av_audio_fifo_read(fifo.get(), reinterpret_cast<void**>(encfrm->data), frame_size);
                encfrm->pts = audio_pts;
                audio_pts += frame_size;

                if (avcodec_send_frame(enc_ctx.get(), encfrm.get()) < 0) {
                    break;
                }
                while (avcodec_receive_packet(enc_ctx.get(), pkt.get()) == 0) {
                    auto buf = std::make_shared<std::vector<std::uint8_t>>(pkt->data, pkt->data + pkt->size);
                    const std::uint64_t dur =
                        static_cast<std::uint64_t>(frame_size) * 1000ull /
                        static_cast<std::uint64_t>(enc_ctx->sample_rate);
                    const std::uint64_t pts = audio_pres_ts_ms;
                    audio_pres_ts_ms += dur;
                    if (should_pace_audio) {
                        pace_to_media_time(pts, audio_pace_inited, audio_pace_first_ts_ms, audio_pace_t0);
                    }
                    EncodedAudioFn cb;
                    {
                        std::lock_guard<std::mutex> lk(cb_mu_);
                        cb = on_audio_;
                    }
                    if (cb) {
                        cb(buf, pts, dur);
                    }
                    av_packet_unref(pkt.get());
                }
            }
        }
    }
}
} // namespace demo
