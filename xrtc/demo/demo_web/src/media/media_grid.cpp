#include "media/media_grid.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "demo_log.h"

#ifdef XRTC_DEMO_HAVE_SDL2

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#define SDL_MAIN_HANDLED
#include <SDL.h>

namespace demo {
namespace {

void plog(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    char buf[1024];
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    demo::Logf("%s", buf);
}

// SDL_Init/SDL_Quit 是全局的：引用计数管理（当前只有一个 MediaGrid 实例，
// 保留计数以便与未来其他 SDL 使用者共存）。
std::mutex g_sdl_mu;
int g_sdl_users = 0;

bool SdlRetain()
{
    std::lock_guard<std::mutex> lk(g_sdl_mu);
    if (g_sdl_users++ == 0) {
        SDL_SetMainReady();
        if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS) != 0) {
            plog("[MediaGrid] SDL_Init failed: %s\n", SDL_GetError());
            g_sdl_users = 0;
            return false;
        }
    }
    return true;
}

void SdlRelease()
{
    std::lock_guard<std::mutex> lk(g_sdl_mu);
    if (--g_sdl_users == 0) {
        SDL_Quit();
    }
}

struct Packet {
    std::vector<std::uint8_t> bytes;
    std::int64_t pts_ms = 0;
};

// 编码帧输入队列上限：超出时丢弃最旧帧，防止对端码率/解码耗时把内存顶爆。
constexpr std::size_t kMaxQueuedVideo = 30;
constexpr std::size_t kMaxQueuedAudio = 100;
// 每路源混音前 PCM 缓冲上限（约 1s 立体声 s16@48k），超出丢最旧。
constexpr std::size_t kMaxPcmBytes = 48000 * 2 * 2;

struct AvCodecDeleter {
    void operator()(AVCodecContext* p) const { avcodec_free_context(&p); }
};
struct AvFrameDeleter {
    void operator()(AVFrame* p) const { av_frame_free(&p); }
};
struct AvPacketDeleter {
    void operator()(AVPacket* p) const { av_packet_free(&p); }
};
using CodecPtr = std::unique_ptr<AVCodecContext, AvCodecDeleter>;
using FramePtr = std::unique_ptr<AVFrame, AvFrameDeleter>;
using PacketPtr = std::unique_ptr<AVPacket, AvPacketDeleter>;

CodecPtr OpenDecoder(AVCodecID id)
{
    const AVCodec* codec = avcodec_find_decoder(id);
    if (!codec) {
        return nullptr;
    }
    CodecPtr ctx(avcodec_alloc_context3(codec));
    if (!ctx) {
        return nullptr;
    }
    if (avcodec_open2(ctx.get(), codec, nullptr) < 0) {
        return nullptr;
    }
    return ctx;
}

// 一路上行源。编码帧队列由 Push 线程写、渲染线程读（q_mu 保护）；解码器、
// 最新帧槽位与 texture 仅渲染线程访问；PCM FIFO 由渲染线程写、SDL 音频回调
// 读（pcm_mu 保护）。
struct Source {
    std::string id;
    std::string title;

    std::mutex q_mu;
    std::deque<Packet> vq;
    std::deque<Packet> aq;

    // 以下仅渲染线程使用。
    CodecPtr vdec;
    CodecPtr adec;
    PacketPtr pkt;
    FramePtr frame;
    FramePtr conv;      // 非 I420 输出转换暂存
    FramePtr latest;    // 最新一帧 I420（latest-wins）
    bool dirty = false; // latest 自上次上传纹理后有更新
    SwsContext* sws = nullptr;
    int sws_w = 0, sws_h = 0, sws_fmt = -1;
    SwrContext* swr = nullptr;
    int swr_rate = 0, swr_fmt = -1;
    AVChannelLayout swr_layout{}; // 已适配的输入布局（nb_channels==0 表示未初始化）
    SDL_Texture* tex = nullptr;
    int tex_w = 0, tex_h = 0;

    // 混音前 PCM（s16 立体声 48k 交织）。
    std::mutex pcm_mu;
    std::deque<std::vector<std::int16_t>> pcm;
    std::size_t pcm_front_off = 0; // front chunk 已消费的样本数
    std::size_t pcm_bytes = 0;

    // 诊断计数：in=Push 收到的编码帧（任意线程写），dec=解码产出（渲染线程写）。
    std::atomic<std::uint64_t> in_v{0}, in_a{0}, dec_v{0}, dec_a{0};
    // 上一次统计快照（仅渲染线程）。
    std::uint64_t last_in_v = 0, last_in_a = 0, last_dec_v = 0, last_dec_a = 0;

    ~Source()
    {
        if (swr) {
            swr_free(&swr);
        }
        if (swr_layout.nb_channels) {
            av_channel_layout_uninit(&swr_layout);
        }
        if (sws) {
            sws_freeContext(sws);
        }
    }

    void Push(std::deque<Packet>& q, std::size_t cap, const std::uint8_t* data, std::size_t size,
              std::int64_t pts_ms)
    {
        std::lock_guard<std::mutex> lk(q_mu);
        if (q.size() >= cap) {
            q.pop_front();
        }
        Packet p;
        p.bytes.assign(data, data + size);
        p.pts_ms = pts_ms;
        q.push_back(std::move(p));
    }

    bool PopQueued(std::deque<Packet>& q, Packet* out)
    {
        std::lock_guard<std::mutex> lk(q_mu);
        if (q.empty()) {
            return false;
        }
        *out = std::move(q.front());
        q.pop_front();
        return true;
    }

    // 调用方须已持有 Impl::mu（锁序：mu → q_mu，单向）。
    bool HasQueuedLocked()
    {
        std::lock_guard<std::mutex> lk(q_mu);
        return !vq.empty() || !aq.empty();
    }

    // 渲染线程：解出所有待处理视频帧，只保留最新一帧。
    bool DecodeVideo()
    {
        bool any = false;
        Packet p;
        while (PopQueued(vq, &p)) {
            any = true;
            if (!vdec || !pkt) {
                continue;
            }
            av_packet_unref(pkt.get());
            pkt->data = p.bytes.data();
            pkt->size = static_cast<int>(p.bytes.size());
            if (avcodec_send_packet(vdec.get(), pkt.get()) != 0) {
                continue;
            }
            while (avcodec_receive_frame(vdec.get(), frame.get()) == 0) {
                StoreVideoFrame();
            }
        }
        return any;
    }

    void StoreVideoFrame()
    {
        AVFrame* src = frame.get();
        if (src->width <= 0 || src->height <= 0) {
            return;
        }
        if (src->format != AV_PIX_FMT_YUV420P) {
            // 非 I420 输出（如硬件解码或 10bit）先转一份。
            if (!sws || sws_w != src->width || sws_h != src->height || sws_fmt != src->format) {
                if (sws) {
                    sws_freeContext(sws);
                }
                sws = sws_getContext(src->width, src->height, static_cast<AVPixelFormat>(src->format),
                                     src->width, src->height, AV_PIX_FMT_YUV420P, SWS_BILINEAR,
                                     nullptr, nullptr, nullptr);
                sws_w = src->width;
                sws_h = src->height;
                sws_fmt = src->format;
                if (!sws) {
                    return;
                }
            }
            av_frame_unref(conv.get());
            conv->format = AV_PIX_FMT_YUV420P;
            conv->width = src->width;
            conv->height = src->height;
            if (av_frame_get_buffer(conv.get(), 32) < 0) {
                return;
            }
            sws_scale(sws, src->data, src->linesize, 0, src->height, conv->data, conv->linesize);
            src = conv.get();
        }
        av_frame_unref(latest.get());
        if (av_frame_ref(latest.get(), src) == 0) {
            dirty = true;
            dec_v.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // 渲染线程：解出所有待处理音频帧，重采样为 s16 立体声 48k 后入 PCM FIFO。
    bool DecodeAudio()
    {
        bool any = false;
        Packet p;
        while (PopQueued(aq, &p)) {
            any = true;
            if (!adec || !pkt) {
                continue;
            }
            av_packet_unref(pkt.get());
            pkt->data = p.bytes.data();
            pkt->size = static_cast<int>(p.bytes.size());
            if (avcodec_send_packet(adec.get(), pkt.get()) != 0) {
                continue;
            }
            while (avcodec_receive_frame(adec.get(), frame.get()) == 0) {
                ResampleToFifo();
            }
        }
        return any;
    }

    void ResampleToFifo()
    {
        // Opus 解码输出多为 fltp，统一重采样成交织 s16 48k 立体声。
        // 输入属性变化（声道布局/采样率/格式）时重建 swr。
        const bool layout_changed =
            swr_layout.nb_channels == 0 ||
            av_channel_layout_compare(&swr_layout, &frame->ch_layout) != 0;
        if (!swr || swr_rate != frame->sample_rate || swr_fmt != frame->format ||
            layout_changed) {
            if (swr) {
                swr_free(&swr);
                swr = nullptr;
            }
            if (swr_layout.nb_channels) {
                av_channel_layout_uninit(&swr_layout);
                swr_layout.nb_channels = 0;
            }
            AVChannelLayout out_layout = AV_CHANNEL_LAYOUT_STEREO;
            swr_alloc_set_opts2(&swr, &out_layout, AV_SAMPLE_FMT_S16, 48000, &frame->ch_layout,
                                static_cast<AVSampleFormat>(frame->format), frame->sample_rate, 0,
                                nullptr);
            swr_rate = frame->sample_rate;
            swr_fmt = frame->format;
            if (!swr || swr_init(swr) < 0) {
                swr_free(&swr);
                swr = nullptr;
                return;
            }
            av_channel_layout_copy(&swr_layout, &frame->ch_layout);
        }
        int out_samples = static_cast<int>(
            av_rescale_rnd(frame->nb_samples + 256, 48000, frame->sample_rate, AV_ROUND_UP));
        std::vector<std::int16_t> chunk(static_cast<std::size_t>(out_samples) * 2);
        std::uint8_t* out_buf = reinterpret_cast<std::uint8_t*>(chunk.data());
        int got = swr_convert(swr, &out_buf, out_samples,
                              const_cast<const std::uint8_t**>(frame->extended_data),
                              frame->nb_samples);
        if (got <= 0) {
            return;
        }
        chunk.resize(static_cast<std::size_t>(got) * 2);
        dec_a.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lk(pcm_mu);
        const std::size_t chunk_bytes = chunk.size() * sizeof(std::int16_t);
        while (!pcm.empty() && pcm_bytes + chunk_bytes > kMaxPcmBytes) {
            pcm_bytes -= (pcm.front().size() - pcm_front_off) * sizeof(std::int16_t);
            pcm.pop_front();
            pcm_front_off = 0;
        }
        pcm_bytes += chunk_bytes;
        pcm.push_back(std::move(chunk));
    }

    // SDL 音频回调线程：取 frames 帧交织立体声，不足补零。
    void ReadPcm(std::int16_t* dst, std::size_t frames)
    {
        std::lock_guard<std::mutex> lk(pcm_mu);
        std::size_t filled = 0;
        while (filled < frames && !pcm.empty()) {
            auto& front = pcm.front();
            std::size_t avail = (front.size() - pcm_front_off) / 2; // 帧数
            std::size_t take = std::min(avail, frames - filled);
            std::memcpy(dst + filled * 2, front.data() + pcm_front_off,
                        take * 2 * sizeof(std::int16_t));
            pcm_front_off += take * 2;
            pcm_bytes -= take * 2 * sizeof(std::int16_t);
            filled += take;
            if (pcm_front_off >= front.size()) {
                pcm.pop_front();
                pcm_front_off = 0;
            }
        }
        if (filled < frames) {
            std::memset(dst + filled * 2, 0, (frames - filled) * 2 * sizeof(std::int16_t));
        }
    }
};

} // namespace

struct MediaGrid::Impl {
    std::atomic<bool> running{false};
    std::thread th;
    std::mutex mu;
    std::condition_variable cv;
    std::vector<std::shared_ptr<Source>> sources;
    std::atomic<bool> muted{true}; // 默认静音，窗口内空格切换
    bool sdl_retained = false;

    std::shared_ptr<Source> Find(const std::string& id)
    {
        std::lock_guard<std::mutex> lk(mu);
        for (auto& s : sources) {
            if (s->id == id) {
                return s;
            }
        }
        return nullptr;
    }

    // 调用方须已持有 mu。
    bool AnyQueuedLocked()
    {
        for (auto& s : sources) {
            if (s->HasQueuedLocked()) {
                return true;
            }
        }
        return false;
    }

    // SDL 音频回调：逐路取 PCM 相加，int32 累加后限幅回 s16；静音时输出零。
    static void SDLCALL AudioCB(void* userdata, Uint8* stream, int len)
    {
        auto* impl = static_cast<Impl*>(userdata);
        const std::size_t frames = static_cast<std::size_t>(len) / (2 * sizeof(std::int16_t));
        auto* out = reinterpret_cast<std::int16_t*>(stream);

        std::vector<std::shared_ptr<Source>> snapshot;
        {
            std::lock_guard<std::mutex> lk(impl->mu);
            snapshot = impl->sources;
        }
        if (impl->muted.load() || snapshot.empty()) {
            std::memset(stream, 0, static_cast<std::size_t>(len));
            return;
        }

        std::vector<std::int32_t> acc(frames * 2, 0);
        std::vector<std::int16_t> buf(frames * 2);
        for (auto& s : snapshot) {
            s->ReadPcm(buf.data(), frames);
            for (std::size_t i = 0; i < frames * 2; ++i) {
                acc[i] += buf[i];
            }
        }
        for (std::size_t i = 0; i < frames * 2; ++i) {
            acc[i] = std::clamp<std::int32_t>(acc[i], -32768, 32767);
            out[i] = static_cast<std::int16_t>(acc[i]);
        }
    }

    void Run();
};

void MediaGrid::Impl::Run()
{
    SDL_Window* win = SDL_CreateWindow("xrtc inbound grid", SDL_WINDOWPOS_UNDEFINED,
                                       SDL_WINDOWPOS_UNDEFINED, 960, 540,
                                       SDL_WINDOW_RESIZABLE | SDL_WINDOW_SHOWN);
    SDL_Renderer* ren = nullptr;
    if (win) {
        // 非 Windows 不用 PRESENTVSYNC：VM 软渲染（llvmpipe）下窗口关闭/
        // 解除映射后交换缓冲可能永久阻塞，事件循环再也处理不到关窗事件。
        // 本循环已有 cv 15ms 等待做帧率调节，不依赖 vsync 限速。
        Uint32 ren_flags = SDL_RENDERER_ACCELERATED;
#ifdef _WIN32
        ren_flags |= SDL_RENDERER_PRESENTVSYNC;
#endif
        ren = SDL_CreateRenderer(win, -1, ren_flags);
        if (!ren) {
            ren = SDL_CreateRenderer(win, -1, 0);
        }
        if (!ren) {
            plog("[MediaGrid] SDL_CreateRenderer failed: %s\n", SDL_GetError());
            SDL_DestroyWindow(win);
            win = nullptr;
        }
    } else {
        plog("[MediaGrid] SDL_CreateWindow failed: %s\n", SDL_GetError());
    }

    SDL_AudioDeviceID audio_dev = 0;
    {
        SDL_AudioSpec want{};
        want.freq = 48000;
        want.format = AUDIO_S16SYS;
        want.channels = 2;
        want.samples = 960;
        want.callback = &AudioCB;
        want.userdata = this;
        audio_dev = SDL_OpenAudioDevice(nullptr, 0, &want, nullptr, 0);
        if (audio_dev == 0) {
            plog("[MediaGrid] SDL_OpenAudioDevice failed: %s\n", SDL_GetError());
        } else {
            SDL_PauseAudioDevice(audio_dev, 0);
            plog("[MediaGrid] audio mixer ready, playback MUTED by default "
                 "(press SPACE in the grid window to toggle)\n");
        }
    }

    // 渲染线程自有的源快照：仅在同步点增删，texture 只在本线程创建/销毁。
    std::vector<std::shared_ptr<Source>> render_set;
    std::string title_cache;
    Uint64 last_stats_ms = 0;

    while (running.load()) {
        {
            std::lock_guard<std::mutex> lk(mu);
            for (auto it = render_set.begin(); it != render_set.end();) {
                bool still = false;
                for (auto& s : sources) {
                    if (s.get() == it->get()) {
                        still = true;
                        break;
                    }
                }
                if (!still) {
                    if ((*it)->tex) {
                        SDL_DestroyTexture((*it)->tex);
                        (*it)->tex = nullptr;
                    }
                    it = render_set.erase(it);
                } else {
                    ++it;
                }
            }
            for (auto& s : sources) {
                bool known = false;
                for (auto& r : render_set) {
                    if (r.get() == s.get()) {
                        known = true;
                        break;
                    }
                }
                if (!known) {
                    render_set.push_back(s);
                }
            }
        }

        // SDL 事件：窗口关闭只停视频渲染，音频混音继续；空格为全局静音开关。
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_WINDOWEVENT && ev.window.event == SDL_WINDOWEVENT_CLOSE && win &&
                ev.window.windowID == SDL_GetWindowID(win)) {
                for (auto& s : render_set) {
                    if (s->tex) {
                        SDL_DestroyTexture(s->tex);
                        s->tex = nullptr;
                    }
                }
                SDL_DestroyRenderer(ren);
                SDL_DestroyWindow(win);
                ren = nullptr;
                win = nullptr;
                plog("[MediaGrid] window closed; video rendering stopped, audio continues\n");
            } else if (ev.type == SDL_KEYDOWN && ev.key.keysym.sym == SDLK_SPACE) {
                bool now_muted = !muted.load();
                muted.store(now_muted);
                plog("[MediaGrid] inbound audio playback %s\n",
                     now_muted ? "OFF (muted)" : "ON");
            }
        }

        // 解码：逐源 drain 编码队列。视频 latest-wins；音频入混音 FIFO。
        bool did_work = false;
        for (auto& s : render_set) {
            if (s->DecodeVideo()) {
                did_work = true;
            }
            if (s->DecodeAudio()) {
                did_work = true;
            }
        }

        // 标题栏：[序号] 源名 对照 + 静音状态。
        if (win) {
            std::string title = "xrtc inbound -";
            for (std::size_t i = 0; i < render_set.size(); ++i) {
                title += " [" + std::to_string(i + 1) + "] " + render_set[i]->title;
            }
            if (render_set.empty()) {
                title += " (waiting for viewers)";
            }
            title += muted.load() ? " - audio MUTED (SPACE)" : " - audio ON (SPACE)";
            if (title != title_cache) {
                title_cache = title;
                SDL_SetWindowTitle(win, title.c_str());
            }
        }

        // 固定节拍合成：网格 letterbox 渲染所有源的最新帧。
        if (win) {
            int w = 0, h = 0;
            SDL_GetRendererOutputSize(ren, &w, &h);
            SDL_SetRenderDrawColor(ren, 16, 16, 16, 255);
            SDL_RenderClear(ren);
            const std::size_t n = render_set.size();
            if (n > 0) {
                const int cols = static_cast<int>(std::ceil(std::sqrt(static_cast<double>(n))));
                const int rows = static_cast<int>((n + cols - 1) / cols);
                const int cw = w / cols;
                const int ch = h / rows;
                for (std::size_t i = 0; i < n; ++i) {
                    auto& s = render_set[i];
                    SDL_Rect cell{static_cast<int>(i % cols) * cw, static_cast<int>(i / cols) * ch,
                                  cw, ch};
                    if (s->latest && s->latest->width > 0) {
                        const int fw = s->latest->width;
                        const int fh = s->latest->height;
                        if (s->tex && (s->tex_w != fw || s->tex_h != fh)) {
                            SDL_DestroyTexture(s->tex);
                            s->tex = nullptr;
                        }
                        if (!s->tex) {
                            s->tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_IYUV,
                                                       SDL_TEXTUREACCESS_STREAMING, fw, fh);
                            s->tex_w = fw;
                            s->tex_h = fh;
                        }
                        if (s->tex) {
                            if (s->dirty) {
                                SDL_UpdateYUVTexture(s->tex, nullptr, s->latest->data[0],
                                                     s->latest->linesize[0], s->latest->data[1],
                                                     s->latest->linesize[1], s->latest->data[2],
                                                     s->latest->linesize[2]);
                                s->dirty = false;
                            }
                            // letterbox：保持宽高比居中放入格内（留 2px 边距）。
                            double scale = std::min(static_cast<double>(cell.w - 4) / fw,
                                                    static_cast<double>(cell.h - 4) / fh);
                            SDL_Rect dst;
                            dst.w = std::max(1, static_cast<int>(fw * scale));
                            dst.h = std::max(1, static_cast<int>(fh * scale));
                            dst.x = cell.x + (cell.w - dst.w) / 2;
                            dst.y = cell.y + (cell.h - dst.h) / 2;
                            SDL_RenderCopy(ren, s->tex, nullptr, &dst);
                        }
                    }
                    SDL_SetRenderDrawColor(ren, 70, 70, 70, 255);
                    SDL_RenderDrawRect(ren, &cell);
                }
            }
            SDL_RenderPresent(ren);
        }

        // 每 1s 打每路源的 in/dec 增量，用于定位"画面卡住"：
        // in 停涨 = 上游（xrtc/浏览器）断流；in 涨 dec 不动 = 解码卡住。
        const Uint64 now_ticks = SDL_GetTicks64();
        if (now_ticks - last_stats_ms >= 1000) {
            last_stats_ms = now_ticks;
            for (auto& s : render_set) {
                const std::uint64_t iv = s->in_v.load(std::memory_order_relaxed);
                const std::uint64_t dv = s->dec_v.load(std::memory_order_relaxed);
                const std::uint64_t ia = s->in_a.load(std::memory_order_relaxed);
                const std::uint64_t da = s->dec_a.load(std::memory_order_relaxed);
                plog("[MediaGrid] %-12s video in +%llu dec +%llu | audio in +%llu dec +%llu\n",
                     s->title.c_str(),
                     static_cast<unsigned long long>(iv - s->last_in_v),
                     static_cast<unsigned long long>(dv - s->last_dec_v),
                     static_cast<unsigned long long>(ia - s->last_in_a),
                     static_cast<unsigned long long>(da - s->last_dec_a));
                s->last_in_v = iv;
                s->last_dec_v = dv;
                s->last_in_a = ia;
                s->last_dec_a = da;
            }
        }

        if (!did_work) {
            std::unique_lock<std::mutex> lk(mu);
            cv.wait_for(lk, std::chrono::milliseconds(15),
                        [this] { return !running.load() || AnyQueuedLocked(); });
        }
    }

    if (audio_dev != 0) {
        SDL_CloseAudioDevice(audio_dev);
    }
    for (auto& s : render_set) {
        if (s->tex) {
            SDL_DestroyTexture(s->tex);
            s->tex = nullptr;
        }
    }
    if (ren) {
        SDL_DestroyRenderer(ren);
    }
    if (win) {
        SDL_DestroyWindow(win);
    }
}

MediaGrid::MediaGrid() : impl_(new Impl) {}
MediaGrid::~MediaGrid() { Stop(); }

bool MediaGrid::Start()
{
    if (impl_->running.exchange(true)) {
        return true;
    }
    if (!SdlRetain()) {
        impl_->running = false;
        return false;
    }
    impl_->sdl_retained = true;
    impl_->th = std::thread([impl = impl_.get()] { impl->Run(); });
    plog("[MediaGrid] started\n");
    return true;
}

void MediaGrid::Stop()
{
    if (!impl_->running.exchange(false)) {
        return;
    }
    impl_->cv.notify_all();
    if (impl_->th.joinable()) {
        impl_->th.join();
    }
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->sources.clear();
    }
    if (impl_->sdl_retained) {
        impl_->sdl_retained = false;
        SdlRelease();
    }
    plog("[MediaGrid] stopped\n");
}

void MediaGrid::AddSource(const std::string& id, const std::string& title)
{
    if (impl_->Find(id)) {
        return;
    }
    auto s = std::make_shared<Source>();
    s->id = id;
    s->title = title;
    s->vdec = OpenDecoder(AV_CODEC_ID_H264);
    s->adec = OpenDecoder(AV_CODEC_ID_OPUS);
    s->pkt.reset(av_packet_alloc());
    s->frame.reset(av_frame_alloc());
    s->conv.reset(av_frame_alloc());
    s->latest.reset(av_frame_alloc());
    if (!s->pkt || !s->frame || !s->conv || !s->latest) {
        plog("[MediaGrid] source %s: av alloc failed, source dropped\n", id.c_str());
        return;
    }
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->sources.push_back(std::move(s));
    }
    impl_->cv.notify_all();
}

void MediaGrid::RemoveSource(const std::string& id)
{
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        auto& v = impl_->sources;
        v.erase(std::remove_if(v.begin(), v.end(),
                               [&](const std::shared_ptr<Source>& s) { return s->id == id; }),
                v.end());
    }
    impl_->cv.notify_all();
}

void MediaGrid::PushVideoFrame(const std::string& id, const std::uint8_t* data, std::size_t size,
                               std::int64_t pts_ms)
{
    if (!data || size == 0) {
        return;
    }
    auto s = impl_->Find(id);
    if (!s) {
        return;
    }
    s->Push(s->vq, kMaxQueuedVideo, data, size, pts_ms);
    s->in_v.fetch_add(1, std::memory_order_relaxed);
    impl_->cv.notify_one();
}

void MediaGrid::PushAudioFrame(const std::string& id, const std::uint8_t* data, std::size_t size,
                               std::int64_t pts_ms)
{
    if (!data || size == 0) {
        return;
    }
    auto s = impl_->Find(id);
    if (!s) {
        return;
    }
    s->Push(s->aq, kMaxQueuedAudio, data, size, pts_ms);
    s->in_a.fetch_add(1, std::memory_order_relaxed);
    impl_->cv.notify_one();
}

} // namespace demo

#else // !XRTC_DEMO_HAVE_SDL2

namespace demo {

struct MediaGrid::Impl {};

MediaGrid::MediaGrid() : impl_(new Impl) {}
MediaGrid::~MediaGrid() = default;

bool MediaGrid::Start()
{
    demo::Logf("[MediaGrid] built without SDL2; inbound playback disabled\n");
    return false;
}

void MediaGrid::Stop() {}
void MediaGrid::AddSource(const std::string&, const std::string&) {}
void MediaGrid::RemoveSource(const std::string&) {}
void MediaGrid::PushVideoFrame(const std::string&, const std::uint8_t*, std::size_t, std::int64_t) {}
void MediaGrid::PushAudioFrame(const std::string&, const std::uint8_t*, std::size_t, std::int64_t) {}

} // namespace demo

#endif
