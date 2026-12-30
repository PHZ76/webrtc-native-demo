// rtc_capture.c — 媒体采集 + 编码实现（见 rtc_capture.h）。

#include "rtc_capture.h"
#include "rtc_bitrate.h"

#include <stdlib.h>
#include <string.h>

#include "platform/plat_thread.h"
#include "platform/plat_time.h"
#include "util/log.h"

#include <libavcodec/avcodec.h>
#include <libavdevice/avdevice.h>
#include <libavformat/avformat.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/channel_layout.h>
#include <libavutil/imgutils.h>
#include <libavutil/log.h>
#include <libavutil/mathematics.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>

#ifdef _WIN32
#include <objbase.h> // dshow 线程需要 COM 初始化
#endif

struct RtcCapture {
    char *input_file;   // owned（可空）
    bool use_real_devices;
    volatile bool run;
    volatile bool has_video;
    volatile bool has_audio;
    // 跨线程控制字段统一由 pending_mu 保护（volatile 不构成 C 同步；
    // 读-改-清零必须原子，否则新目标码率会被并发写覆盖）。
    XrtcPlatMutex pending_mu;
    bool keyframe_req; // PLI/FIR 待生效标记（采集线程取走）
    uint32_t pending_bitrate_bps; // GCC 目标码率（0=无待生效）
    // 编码器重建节流：区分 GCC 估计码率与实际应用码率，
    // 避免"重建→IDR 突发→误判 overuse→再重建"的反馈干扰。
    uint32_t applied_bitrate_bps;
    uint64_t last_rebuild_ms;
    uint64_t retry_ms; // 视频线程独占，失败后退避 500ms
    XrtcPlatThread *video_thread;
    XrtcPlatThread *audio_thread;
    RtcCaptureVideoFn vfn;
    void *vuser;
    RtcCaptureAudioFn afn;
    void *auser;
};

// ---- 媒体时钟 pacing（文件/虚拟源按媒体时间回放） ----

typedef struct RtcCapturePace {
    bool inited;
    uint64_t first_pts_ms;
    uint64_t t0_ms; // 单调时钟基准
} RtcCapturePace;

static void pace_to_media_time(uint64_t pts_ms, RtcCapturePace *p) {
    const uint64_t now = xrtc_plat_time_ms();
    if (!p->inited) {
        p->inited = true;
        p->first_pts_ms = pts_ms;
        p->t0_ms = now;
        return;
    }
    if (pts_ms < p->first_pts_ms)
        return;
    const uint64_t target = p->t0_ms + (pts_ms - p->first_pts_ms);
    if (target > now) {
        const uint64_t wait = target - now;
        if (wait < 60000) // 异常大间隔不睡眠（回卷跳变场景）
            xrtc_plat_sleep_ms((uint32_t)wait);
    }
}

// ---- lavfi 虚拟源 ----

static bool open_lavfi_testsrc(AVFormatContext **out) {
    const AVInputFormat *lavfi = av_find_input_format("lavfi");
    if (lavfi == NULL)
        return false;
    // 与编码器默认对齐：640x480 @ 15fps（YUV420P 经 swscale）。
    return avformat_open_input(out, "testsrc=s=640x480:r=15", lavfi, NULL) >= 0;
}

static bool open_lavfi_sine(AVFormatContext **out) {
    const AVInputFormat *lavfi = av_find_input_format("lavfi");
    if (lavfi == NULL)
        return false;
    // 与下游编码器对齐：48kHz stereo Opus。每 1 秒一声 1500Hz 短音
    // （0.1s、线性衰减防爆音），高频短促像"滴"，便于浏览器端确认有声。
    return avformat_open_input(
               out,
               "aevalsrc='sin(1500*2*PI*t)*max(0,1-mod(t,1)/0.1)*lt(mod(t,1),0.1)"
               "|sin(1500*2*PI*t)*max(0,1-mod(t,1)/0.1)*lt(mod(t,1),0.1)'"
               ":s=48000:c=stereo",
               lavfi, NULL) >= 0;
}

// ---- 真实采集设备（use_real_devices 时尝试，失败由调用方回退 lavfi） ----

static bool open_video_device(AVFormatContext **out) {
#ifdef _WIN32
    // dshow：列举设备，挑首个含 video 流的候选。
    const AVInputFormat *dshow = av_find_input_format("dshow");
    if (dshow == NULL)
        return false;
    AVDeviceInfoList *list = NULL;
    if (avdevice_list_input_sources(dshow, NULL, NULL, &list) < 0 ||
        list == NULL)
        return false;
    bool ok = false;
    for (int i = 0; i < list->nb_devices && !ok; ++i) {
        const char *name = list->devices[i]->device_name;
        if (name == NULL || name[0] == '\0')
            continue;
        // 视频 KS 分类 GUID 后缀的设备不是摄像头（跳过）。
        if (strstr(name, "65e8773d-8f56-11d0-a3b9-00a0c9223196") != NULL)
            continue;
        char url[512];
        snprintf(url, sizeof(url), "video=%s", name);
        AVDictionary *opts = NULL;
        av_dict_set(&opts, "analyzeduration", "10000000", 0);
        av_dict_set(&opts, "probesize", "10000000", 0);
        AVFormatContext *ctx = NULL;
        if (avformat_open_input(&ctx, url, dshow, &opts) >= 0) {
            if (avformat_find_stream_info(ctx, NULL) >= 0 &&
                av_find_best_stream(ctx, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0) >=
                    0) {
                *out = ctx;
                ok = true;
            } else {
                avformat_close_input(&ctx);
            }
        }
        av_dict_free(&opts);
    }
    avdevice_free_list_devices(&list);
    return ok;
#else
    const AVInputFormat *v4l2 = av_find_input_format("v4l2");
    if (v4l2 == NULL)
        return false;
    return avformat_open_input(out, "/dev/video0", v4l2, NULL) >= 0;
#endif
}

static bool open_audio_device(AVFormatContext **out) {
#ifdef _WIN32
    const AVInputFormat *dshow = av_find_input_format("dshow");
    if (dshow == NULL)
        return false;
    AVDeviceInfoList *list = NULL;
    if (avdevice_list_input_sources(dshow, NULL, NULL, &list) < 0 ||
        list == NULL)
        return false;
    bool ok = false;
    for (int i = 0; i < list->nb_devices && !ok; ++i) {
        const char *name = list->devices[i]->device_name;
        if (name == NULL || name[0] == '\0')
            continue;
        // 音频设备：名字带视频 KS 分类 GUID 的跳过；描述像摄像头的跳过。
        if (strstr(name, "65e8773d-8f56-11d0-a3b9-00a0c9223196") != NULL)
            continue;
        const char *desc = list->devices[i]->device_description;
        if (desc != NULL && (strstr(desc, "Camera") != NULL ||
                             strstr(desc, "camera") != NULL ||
                             strstr(desc, "Webcam") != NULL))
            continue;
        char url[512];
        snprintf(url, sizeof(url), "audio=%s", name);
        AVDictionary *opts = NULL;
        av_dict_set(&opts, "analyzeduration", "10000000", 0);
        av_dict_set(&opts, "probesize", "10000000", 0);
        AVFormatContext *ctx = NULL;
        if (avformat_open_input(&ctx, url, dshow, &opts) >= 0) {
            if (avformat_find_stream_info(ctx, NULL) >= 0 &&
                av_find_best_stream(ctx, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0) >=
                    0) {
                *out = ctx;
                ok = true;
            } else {
                avformat_close_input(&ctx);
            }
        }
        av_dict_free(&opts);
    }
    avdevice_free_list_devices(&list);
    return ok;
#else
    const AVInputFormat *pulse = av_find_input_format("pulse");
    if (pulse == NULL)
        pulse = av_find_input_format("alsa");
    if (pulse == NULL)
        return false;
    return avformat_open_input(out, "default", pulse, NULL) >= 0;
#endif
}

// ---- 打开一路输入源：file > real device > lavfi 虚拟源 ----

static AVFormatContext *open_video_source(const RtcCapture *c,
                                          bool *out_should_pace) {
    AVFormatContext *ctx = NULL;
    if (c->input_file != NULL) {
        if (avformat_open_input(&ctx, c->input_file, NULL, NULL) < 0) {
            XRTC_LOGE("[rtc_capture] video: open file '%s' failed",
                      c->input_file);
            return NULL;
        }
        *out_should_pace = true;
        return ctx;
    }
    if (c->use_real_devices) {
#ifdef _WIN32
        // dshow 线程需要 COM 初始化。
        (void)CoInitializeEx(NULL, COINIT_MULTITHREADED);
#endif
        if (open_video_device(&ctx)) {
            XRTC_LOGI("[rtc_capture] video: using real capture device");
            return ctx;
        }
        XRTC_LOGW("[rtc_capture] video: no usable camera, fallback lavfi");
    }
    if (open_lavfi_testsrc(&ctx)) {
        XRTC_LOGI("[rtc_capture] video: using lavfi test pattern");
        *out_should_pace = true;
        return ctx;
    }
    XRTC_LOGE("[rtc_capture] video: lavfi testsrc unavailable");
    return NULL;
}

static AVFormatContext *open_audio_source(const RtcCapture *c,
                                          bool *out_should_pace) {
    AVFormatContext *ctx = NULL;
    if (c->input_file != NULL) {
        if (avformat_open_input(&ctx, c->input_file, NULL, NULL) < 0) {
            XRTC_LOGE("[rtc_capture] audio: open file '%s' failed",
                      c->input_file);
            return NULL;
        }
        *out_should_pace = true;
        return ctx;
    }
    if (c->use_real_devices) {
        if (open_audio_device(&ctx)) {
            XRTC_LOGI("[rtc_capture] audio: using real capture device");
            return ctx;
        }
        XRTC_LOGW("[rtc_capture] audio: no usable microphone, fallback lavfi");
    }
    if (open_lavfi_sine(&ctx)) {
        XRTC_LOGI("[rtc_capture] audio: using lavfi sine 440Hz");
        *out_should_pace = true;
        return ctx;
    }
    XRTC_LOGE("[rtc_capture] audio: lavfi sine unavailable");
    return NULL;
}

// 打开 H264 编码器（初始化与 GCC 码率重建共用）。成功时旧 *out 被替换
// 并释放；失败保留旧编码器继续用。
static bool video_open_encoder(AVCodecContext **out, const AVCodec *encoder,
                               int width, int height, AVRational fps,
                               int fps_i, uint32_t bitrate_bps) {
    AVCodecContext *enc = avcodec_alloc_context3(encoder);
    if (enc == NULL)
        return false;
    enc->width = width;
    enc->height = height;
    enc->time_base = (AVRational){1, 90000};
    enc->framerate = fps;
    enc->gop_size = 5 * fps_i;
    enc->max_b_frames = 0;
    enc->pix_fmt = AV_PIX_FMT_YUV420P;
    enc->bit_rate = bitrate_bps;
    enc->rc_max_rate = bitrate_bps;
    enc->rc_buffer_size = bitrate_bps;
    enc->profile = FF_PROFILE_H264_CONSTRAINED_BASELINE;
    bool ok = false;
    AVDictionary *x264 = NULL;
    av_dict_set(&x264, "preset", "veryfast", 0);
    av_dict_set(&x264, "tune", "zerolatency", 0);
    av_dict_set(&x264, "bf", "0", 0);
    av_dict_set(&x264, "nal-hrd", "cbr", 0);
    av_dict_set(&x264, "force-cfr", "1", 0);
    av_dict_set(&x264, "ratetol", "0.01", 0);
    char vbv_kbps[32];
    snprintf(vbv_kbps, sizeof(vbv_kbps), "%u", bitrate_bps / 1000);
    av_dict_set(&x264, "vbv-maxrate", vbv_kbps, 0);
    av_dict_set(&x264, "vbv-bufsize", vbv_kbps, 0);
    if (avcodec_open2(enc, encoder, &x264) >= 0)
        ok = true;
    av_dict_free(&x264);
    if (!ok) {
        avcodec_free_context(&enc);
        return false;
    }
    avcodec_free_context(out);
    *out = enc;
    return true;
}

// ---- 视频采集线程 ----

static void video_thread_run(void *user) {
    RtcCapture *c = (RtcCapture *)user;
    bool should_pace = false;
    AVFormatContext *ifmt = open_video_source(c, &should_pace);
    if (ifmt == NULL)
        return;
    if (avformat_find_stream_info(ifmt, NULL) < 0) {
        XRTC_LOGE("[rtc_capture] video: find_stream_info failed");
        avformat_close_input(&ifmt);
        return;
    }
    const AVCodec *decoder = NULL;
    const int vi =
        av_find_best_stream(ifmt, AVMEDIA_TYPE_VIDEO, -1, -1, &decoder, 0);
    if (vi < 0 || decoder == NULL) {
        XRTC_LOGE("[rtc_capture] video: no video stream in source");
        avformat_close_input(&ifmt);
        return;
    }
    // 资源指针统一顶部置 NULL：清理标签的判空释放才安全（禁止 goto 跨过
    // 初始化后读取不确定值）。
    AVCodecContext *dec = NULL;
    AVCodecContext *enc = NULL;
    struct SwsContext *sws = NULL;
    AVFrame *frame = NULL;
    AVFrame *encframe = NULL;
    AVPacket *pkt = NULL;
    dec = avcodec_alloc_context3(decoder);
    if (dec == NULL)
        goto fail;
    avcodec_parameters_to_context(dec, ifmt->streams[vi]->codecpar);
    if (avcodec_open2(dec, decoder, NULL) < 0)
        goto fail;

    // 编码帧率：须与实际送编码器的帧率一致，否则 x264 按错误 fps 做码控。
    AVRational enc_fps = av_guess_frame_rate(ifmt, ifmt->streams[vi], NULL);
    if (enc_fps.num <= 0 || enc_fps.den <= 0)
        enc_fps = ifmt->streams[vi]->avg_frame_rate;
    if (enc_fps.num <= 0 || enc_fps.den <= 0)
        enc_fps = (AVRational){30, 1};
    av_reduce(&enc_fps.num, &enc_fps.den, enc_fps.num, enc_fps.den, 65535);

    const AVCodec *encoder = avcodec_find_encoder(AV_CODEC_ID_H264);
    if (encoder == NULL)
        goto fail;
    int enc_w = dec->width > 0 ? dec->width : 640;
    int enc_h = dec->height > 0 ? dec->height : 480;
    if (enc_w % 2 != 0)
        enc_w += 1;
    if (enc_h % 2 != 0)
        enc_h += 1;
    const int fps_i = enc_fps.den > 0
                          ? (int)(((int64_t)enc_fps.num + enc_fps.den / 2) /
                                  enc_fps.den)
                          : 30;
    if (!video_open_encoder(&enc, encoder, enc_w, enc_h, enc_fps, fps_i,
                            RTC_CAPTURE_VIDEO_BITRATE_BPS)) {
        XRTC_LOGE("[rtc_capture] video: encoder open failed");
        goto fail;
    }

    sws = sws_getContext(dec->width, dec->height, dec->pix_fmt,
                         enc->width, enc->height, enc->pix_fmt,
                         SWS_BICUBIC, NULL, NULL, NULL);
    if (sws == NULL)
        goto fail;

    frame = av_frame_alloc();
    encframe = av_frame_alloc();
    pkt = av_packet_alloc();
    if (frame == NULL || encframe == NULL || pkt == NULL)
        goto fail;
    encframe->format = enc->pix_fmt;
    encframe->width = enc->width;
    encframe->height = enc->height;
    if (av_frame_get_buffer(encframe, 0) < 0)
        goto fail;

    c->has_video = true;
    XRTC_LOGI("[rtc_capture] video ready %dx%d@%d/%d fps", enc->width,
              enc->height, enc_fps.num, enc_fps.den);

    RtcCapturePace pace = {0};
    bool steady_inited = false;
    uint64_t steady_t0 = 0;
    int64_t file_pts_offset_tb = 0;
    int64_t last_frame_pts_tb = -1;
    int64_t last_frame_duration_tb = 1;

    while (c->run) {
        const int r = av_read_frame(ifmt, pkt);
        if (r < 0) {
            if (c->input_file != NULL && r == AVERROR_EOF) {
                // 文件源循环回放：pts 偏移保证回卷后编码器 pts 单调。
                if (last_frame_pts_tb >= 0)
                    file_pts_offset_tb =
                        last_frame_pts_tb + last_frame_duration_tb;
                av_seek_frame(ifmt, -1, 0, AVSEEK_FLAG_BACKWARD);
                avcodec_flush_buffers(dec);
                continue;
            }
            break;
        }
        if (pkt->stream_index != vi) {
            av_packet_unref(pkt);
            continue;
        }
        if (avcodec_send_packet(dec, pkt) < 0) {
            av_packet_unref(pkt);
            continue;
        }
        av_packet_unref(pkt);
        while (avcodec_receive_frame(dec, frame) == 0) {
            sws_scale(sws, (const uint8_t *const *)frame->data,
                      frame->linesize, 0, frame->height, encframe->data,
                      encframe->linesize);
            const int64_t bet = frame->best_effort_timestamp == AV_NOPTS_VALUE
                                    ? 0
                                    : frame->best_effort_timestamp;
            if (c->input_file != NULL) {
                last_frame_pts_tb = bet + file_pts_offset_tb;
                if (frame->duration > 0)
                    last_frame_duration_tb = frame->duration;
            }
            encframe->pts =
                av_rescale_q(bet + file_pts_offset_tb,
                             ifmt->streams[vi]->time_base, enc->time_base);
            // GCC 目标码率生效：重建编码器（新实例就绪后才释放旧实例），
            // 并强制下一帧 IDR 让码流干净切换。
            const uint64_t now_ms = xrtc_plat_time_ms();
            xrtc_plat_mutex_lock(&c->pending_mu);
            const uint32_t bps = now_ms < c->retry_ms ? 0 :
                rtc_take_bitrate(&c->pending_bitrate_bps, c->applied_bitrate_bps,
                                  now_ms - c->last_rebuild_ms);
            xrtc_plat_mutex_unlock(&c->pending_mu);
            if (bps != 0) {
                if (video_open_encoder(&enc, encoder, enc_w, enc_h,
                                       enc_fps, fps_i, bps)) {
                    c->applied_bitrate_bps = bps;
                    c->last_rebuild_ms = now_ms;
                    xrtc_plat_mutex_lock(&c->pending_mu);
                    c->keyframe_req = true;
                    xrtc_plat_mutex_unlock(&c->pending_mu);
                    XRTC_LOGI("[rtc_capture] video: encoder bitrate -> %u",
                              bps);
                } else {
                    xrtc_plat_mutex_lock(&c->pending_mu);
                    rtc_retry_bitrate(&c->pending_bitrate_bps, bps, &c->retry_ms,
                                      xrtc_plat_time_ms());
                    xrtc_plat_mutex_unlock(&c->pending_mu);
                    XRTC_LOGW("[rtc_capture] video: encoder rebuild failed, retry in 500ms");
                }
            }
            // PLI/FIR 响应：强制下一帧 IDR（libx264 将 AV_PICTURE_TYPE_I
            // 映射为 IDR；无请求时须显式复位，避免后续帧被误标为 I 帧）。
            xrtc_plat_mutex_lock(&c->pending_mu);
            const bool need_keyframe = c->keyframe_req;
            c->keyframe_req = false;
            xrtc_plat_mutex_unlock(&c->pending_mu);
            if (need_keyframe) {
                encframe->pict_type = AV_PICTURE_TYPE_I;
                encframe->flags |= AV_FRAME_FLAG_KEY;
                XRTC_LOGI("[rtc_capture] video: force IDR on keyframe request");
            } else {
                encframe->pict_type = AV_PICTURE_TYPE_NONE;
                encframe->flags &= ~AV_FRAME_FLAG_KEY;
            }
            if (avcodec_send_frame(enc, encframe) < 0)
                continue;
            while (avcodec_receive_packet(enc, pkt) == 0) {
                const bool key = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
                uint64_t ts = 0;
                bool ts_ok = false;
                if (pkt->pts != AV_NOPTS_VALUE && enc->time_base.den > 0) {
                    const int64_t scaled = av_rescale_q(
                        pkt->pts, enc->time_base, (AVRational){1, 1000});
                    if (scaled >= 0) {
                        ts = (uint64_t)scaled;
                        ts_ok = true;
                    }
                }
                if (!ts_ok) {
                    if (!steady_inited) {
                        steady_t0 = xrtc_plat_time_ms();
                        steady_inited = true;
                    }
                    ts = xrtc_plat_time_ms() - steady_t0;
                }
                if (should_pace)
                    pace_to_media_time(ts, &pace);
                if (c->vfn != NULL && c->run)
                    c->vfn(pkt->data, (uint32_t)pkt->size, key, ts, c->vuser);
                av_packet_unref(pkt);
            }
        }
    }

    // 正常退出与 goto fail 共用清理：所有资源指针顶部已置 NULL，判空释放
    // 对未分配的资源安全。
fail:
    c->has_video = false;
    if (frame != NULL)
        av_frame_free(&frame);
    if (encframe != NULL)
        av_frame_free(&encframe);
    if (pkt != NULL)
        av_packet_free(&pkt);
    if (sws != NULL)
        sws_freeContext(sws);
    if (enc != NULL)
        avcodec_free_context(&enc);
    if (dec != NULL)
        avcodec_free_context(&dec);
    avformat_close_input(&ifmt);
}

// ---- 音频采集线程 ----

static void audio_thread_run(void *user) {
    RtcCapture *c = (RtcCapture *)user;
    bool should_pace = false;
    AVFormatContext *ifmt = open_audio_source(c, &should_pace);
    if (ifmt == NULL)
        return;
    if (avformat_find_stream_info(ifmt, NULL) < 0) {
        XRTC_LOGE("[rtc_capture] audio: find_stream_info failed");
        avformat_close_input(&ifmt);
        return;
    }
    const AVCodec *decoder = NULL;
    const int ai =
        av_find_best_stream(ifmt, AVMEDIA_TYPE_AUDIO, -1, -1, &decoder, 0);
    if (ai < 0 || decoder == NULL) {
        // 文件无音轨不算错误，仅无音频输出。
        XRTC_LOGW("[rtc_capture] audio: no audio stream in source");
        avformat_close_input(&ifmt);
        return;
    }
    AVCodecContext *dec = avcodec_alloc_context3(decoder);
    AVCodecContext *enc = NULL;
    SwrContext *swr = NULL;
    AVAudioFifo *fifo = NULL;
    AVFrame *frame = NULL;
    AVFrame *encfrm = NULL;
    AVPacket *pkt = NULL;
    if (dec == NULL)
        goto cleanup;
    avcodec_parameters_to_context(dec, ifmt->streams[ai]->codecpar);
    if (avcodec_open2(dec, decoder, NULL) < 0)
        goto cleanup;

    const AVCodec *encoder = avcodec_find_encoder(AV_CODEC_ID_OPUS);
    if (encoder == NULL)
        goto cleanup;
    enc = avcodec_alloc_context3(encoder);
    if (enc == NULL)
        goto cleanup;
    enc->sample_rate = 48000;
    enc->bit_rate = RTC_CAPTURE_AUDIO_BITRATE_BPS;
    av_channel_layout_default(&enc->ch_layout, 2);
    enc->sample_fmt = encoder->sample_fmts != NULL ? encoder->sample_fmts[0]
                                                   : AV_SAMPLE_FMT_FLTP;
    enc->time_base = (AVRational){1, enc->sample_rate};
    {
        AVDictionary *opts = NULL;
        av_dict_set(&opts, "vbr", "off", 0);
        av_dict_set(&opts, "application", "audio", 0);
        // SDP fmtp 已声明 useinbandfec=1，libopus 仅在预期丢包率非零时插入 FEC。
        av_dict_set(&opts, "fec", "1", 0);
        av_dict_set(&opts, "packet_loss", "10", 0);
        if (avcodec_open2(enc, encoder, &opts) < 0) {
            av_dict_free(&opts);
            XRTC_LOGE("[rtc_capture] audio: encoder open failed");
            goto cleanup;
        }
        av_dict_free(&opts);
    }

    const int frame_size = enc->frame_size > 0 ? enc->frame_size : 960;
    swr = swr_alloc();
    if (swr == NULL)
        goto cleanup;
    av_opt_set_chlayout(swr, "in_chlayout", &dec->ch_layout, 0);
    av_opt_set_int(swr, "in_sample_rate", dec->sample_rate, 0);
    av_opt_set_sample_fmt(swr, "in_sample_fmt", dec->sample_fmt, 0);
    av_opt_set_chlayout(swr, "out_chlayout", &enc->ch_layout, 0);
    av_opt_set_int(swr, "out_sample_rate", enc->sample_rate, 0);
    av_opt_set_sample_fmt(swr, "out_sample_fmt", enc->sample_fmt, 0);
    if (swr_init(swr) < 0)
        goto cleanup;
    fifo = av_audio_fifo_alloc(enc->sample_fmt, enc->ch_layout.nb_channels,
                               frame_size * 4);
    frame = av_frame_alloc();
    encfrm = av_frame_alloc();
    pkt = av_packet_alloc();
    if (fifo == NULL || frame == NULL || encfrm == NULL || pkt == NULL)
        goto cleanup;
    encfrm->format = enc->sample_fmt;
    av_channel_layout_copy(&encfrm->ch_layout, &enc->ch_layout);
    encfrm->sample_rate = enc->sample_rate;
    encfrm->nb_samples = frame_size;
    if (av_frame_get_buffer(encfrm, 0) < 0)
        goto cleanup;

    c->has_audio = true;
    XRTC_LOGI("[rtc_capture] audio ready 48k stereo opus 64k");

    RtcCapturePace pace = {0};
    int64_t audio_pts = 0;
    uint64_t pres_ts_ms = 0;

    while (c->run) {
        const int r = av_read_frame(ifmt, pkt);
        if (r < 0) {
            if (c->input_file != NULL && r == AVERROR_EOF) {
                // 文件源循环回放；音频 pts 自增计数天然单调，无需偏移。
                av_seek_frame(ifmt, -1, 0, AVSEEK_FLAG_BACKWARD);
                avcodec_flush_buffers(dec);
                continue;
            }
            break;
        }
        if (pkt->stream_index != ai) {
            av_packet_unref(pkt);
            continue;
        }
        if (avcodec_send_packet(dec, pkt) < 0) {
            av_packet_unref(pkt);
            continue;
        }
        av_packet_unref(pkt);
        while (avcodec_receive_frame(dec, frame) == 0) {
            const int64_t delay = swr_get_delay(swr, dec->sample_rate);
            int64_t out_cap = av_rescale_rnd(delay + frame->nb_samples,
                                             enc->sample_rate,
                                             dec->sample_rate, AV_ROUND_UP);
            if (out_cap < 1)
                out_cap = frame->nb_samples;
            uint8_t **dst_data = NULL;
            int dst_linesize = 0;
            const int out_samples = (int)out_cap + 256;
            if (av_samples_alloc_array_and_samples(
                    &dst_data, &dst_linesize, enc->ch_layout.nb_channels,
                    out_samples, enc->sample_fmt, 0) < 0)
                continue;
            const int got = swr_convert(swr, dst_data, out_samples,
                                        (const uint8_t **)frame->extended_data,
                                        frame->nb_samples);
            if (got > 0)
                (void)av_audio_fifo_write(fifo, (void **)dst_data, got);
            av_freep(&dst_data[0]);
            av_freep(&dst_data);

            while (av_audio_fifo_size(fifo) >= frame_size) {
                (void)av_audio_fifo_read(fifo, (void **)encfrm->data,
                                         frame_size);
                encfrm->pts = audio_pts;
                audio_pts += frame_size;
                if (avcodec_send_frame(enc, encfrm) < 0)
                    break;
                while (avcodec_receive_packet(enc, pkt) == 0) {
                    const uint64_t dur = (uint64_t)frame_size * 1000ull /
                                         (uint64_t)enc->sample_rate;
                    const uint64_t pts = pres_ts_ms;
                    pres_ts_ms += dur;
                    if (should_pace)
                        pace_to_media_time(pts, &pace);
                    if (c->afn != NULL && c->run)
                        c->afn(pkt->data, (uint32_t)pkt->size, pts, dur,
                               c->auser);
                    av_packet_unref(pkt);
                }
            }
        }
    }

cleanup:
    c->has_audio = false;
    if (frame != NULL)
        av_frame_free(&frame);
    if (encfrm != NULL)
        av_frame_free(&encfrm);
    if (pkt != NULL)
        av_packet_free(&pkt);
    if (fifo != NULL)
        av_audio_fifo_free(fifo);
    if (swr != NULL)
        swr_free(&swr);
    if (enc != NULL)
        avcodec_free_context(&enc);
    if (dec != NULL)
        avcodec_free_context(&dec);
    avformat_close_input(&ifmt);
    (void)0;
}

// ---- 公开接口 ----

RtcCapture *rtc_capture_create(const RtcCaptureOpts *opts) {
    RtcCapture *c = (RtcCapture *)calloc(1, sizeof(*c));
    if (c == NULL)
        return NULL;
    if (opts != NULL && opts->input_file != NULL) {
        c->input_file = (char *)malloc(strlen(opts->input_file) + 1);
        if (c->input_file == NULL) {
            free(c);
            return NULL;
        }
        strcpy(c->input_file, opts->input_file);
    }
    c->use_real_devices = opts != NULL && opts->use_real_devices;
    c->applied_bitrate_bps = RTC_CAPTURE_VIDEO_BITRATE_BPS;
    xrtc_plat_mutex_init(&c->pending_mu);
    avdevice_register_all();
    avformat_network_init();
    av_log_set_level(AV_LOG_ERROR);
    return c;
}

bool rtc_capture_start(RtcCapture *c, RtcCaptureVideoFn vfn, void *vuser,
                       RtcCaptureAudioFn afn, void *auser) {
    if (c == NULL || c->run)
        return false;
    c->vfn = vfn;
    c->vuser = vuser;
    c->afn = afn;
    c->auser = auser;
    c->run = true;
    c->video_thread = xrtc_plat_thread_create(video_thread_run, c);
    c->audio_thread = xrtc_plat_thread_create(audio_thread_run, c);
    if (c->video_thread == NULL || c->audio_thread == NULL) {
        rtc_capture_destroy(c);
        return false;
    }
    return true;
}

bool rtc_capture_has_video(RtcCapture *c) {
    return c->has_video;
}

bool rtc_capture_has_audio(RtcCapture *c) {
    return c->has_audio;
}

void rtc_capture_request_keyframe(RtcCapture *c) {
    xrtc_plat_mutex_lock(&c->pending_mu);
    c->keyframe_req = true;
    xrtc_plat_mutex_unlock(&c->pending_mu);
}

void rtc_capture_set_bitrate(RtcCapture *c, uint32_t bitrate_bps) {
    if (c == NULL || bitrate_bps == 0)
        return;
    // 单槽位待生效标记：视频线程在满足节流条件的帧边界取走；
    // 快速连续回调天然合并为最后一次取值。
    xrtc_plat_mutex_lock(&c->pending_mu);
    c->pending_bitrate_bps = bitrate_bps;
    xrtc_plat_mutex_unlock(&c->pending_mu);
}

void rtc_capture_destroy(RtcCapture *c) {
    if (c == NULL)
        return;
    c->run = false;
    if (c->video_thread != NULL)
        xrtc_plat_thread_destroy(c->video_thread);
    if (c->audio_thread != NULL)
        xrtc_plat_thread_destroy(c->audio_thread);
    xrtc_plat_mutex_deinit(&c->pending_mu);
    free(c->input_file);
    free(c);
}
