// rtp_sender.c — 单流 RTP 发送链实现。
// 支持外部采集毫秒时间戳或内部单调时钟生成 RTP 时间戳，按编解码器打包并写入
// TWCC/abs-send-time/abs-capture-time 扩展；仅将发送成功的原始包记入 RTX 缓存。

#include "rtp/rtp_sender.h"

#include <stdlib.h>
#include <string.h>

#include "util/io_buffer.h"
#include "util/log.h"
#include "util/random.h"
#include "platform/plat_thread.h"
#include "platform/plat_time.h"
#include "rtp/h264_payloader.h"
#include "rtp/opus_payloader.h"
#include "rtcp/rtcp_packet.h" // xrtc_rtcp_timestamp_to_ntp（abs-capture-time）

#define XRTC_VIDEO_CLOCK_RATE 90000u
#define XRTC_OPUS_CLOCK_RATE  48000u
// 发送扩展缓冲容量（twcc 3B + abs-send-time 4B + abs-capture-time 9B + pad）。
#define XRTC_SENDER_EXT_CAP 32u
#define XRTC_PROBE_MAX_PADDING 255u

struct XrtcRtpSender {
    XrtcJbKind kind;
    uint32_t ssrc;
    uint8_t payload_type;
    uint32_t rtx_ssrc;
    uint8_t rtx_payload_type;
    uint32_t clock_rate;
    uint32_t mtu;
    uint8_t abs_send_time_ext_id;
    uint8_t twcc_ext_id;
    uint8_t abs_capture_time_ext_id;
    uint16_t next_twcc_sequence;
    XrtcTwccSeqAllocator *twcc_allocator; // borrowed；NULL 时用私有计数器
    uint32_t last_rtp_timestamp;
    // last_rtp_timestamp 对应的开机单调毫秒（RTCP SR 外推基准；0 = 未发媒体）。
    uint64_t last_ts_uptime_ms;
    uint32_t packets_sent;
    uint32_t octets_sent;
    uint32_t probe_packets_sent;
    uint64_t probe_bytes_sent;

    uint16_t next_sequence;
    uint16_t next_rtx_sequence;
    // 内部 RTP 时间轴：随机初始偏移（RFC 3550），视频按单调时钟推进，
    // 音频按帧时长采样数精确累进。仅 WriteFrame 持锁内访问。
    uint32_t timestamp_offset;
    uint32_t next_audio_ts;
    uint64_t ts_origin_us;
    bool ts_origin_inited;
    // 外部毫秒时间戳 → RTP 换算：frame.timestamp 非 0 时启用。
    bool ext_ts_inited;
    uint64_t ext_ts_origin_ms;
    // 砍层静默：为 true 时 write_frame 丢帧、handle_nack 不重传。
    bool paused;

    XrtcRtxSendFn send_fn;
    void *send_user;

    // 整帧突发发送统计（仅 WriteFrame 持锁内访问），每 30s 汇总一行。
    uint64_t stat_win_start_ms;
    uint64_t stat_frames;
    uint64_t stat_frame_failures;
    uint64_t stat_send_us_total;
    uint64_t stat_send_us_max;
    uint64_t stat_pkt_failures;

    // NACK 重传器（RTX 发送）：本发送流专属，设置发送回调时创建。
    XrtcRtxSender *rtx;
    XrtcPlatMutex mu;
    XrtcRtpSenderOnTwccFn on_twcc_sent_fn;
    void *on_twcc_sent_user;
    XrtcRtpSenderProbeReserveFn probe_reserve_fn;
    void *probe_reserve_user;
};

XrtcRtpSender *xrtc_rtp_sender_create(XrtcJbKind kind) {
    XrtcRtpSender *s = (XrtcRtpSender *)calloc(1, sizeof(*s));
    if (s == NULL)
        return NULL;
    s->kind = kind;
    s->clock_rate = kind == XRTC_JB_VIDEO ? XRTC_VIDEO_CLOCK_RATE
                                          : XRTC_OPUS_CLOCK_RATE;
    s->mtu = 1200;
    s->abs_send_time_ext_id = 2;
    s->twcc_ext_id = 3;
    s->abs_capture_time_ext_id = 4;
    s->next_sequence = xrtc_random_u16();
    s->next_rtx_sequence = xrtc_random_u16();
    // RFC 3550：RTP 时间戳初始值随机，避免跨会话序号/时间戳可预测。
    s->timestamp_offset = xrtc_random_u32();
    s->next_audio_ts = s->timestamp_offset;
    xrtc_plat_mutex_init(&s->mu);
    return s;
}

void xrtc_rtp_sender_destroy(XrtcRtpSender *s) {
    if (s == NULL)
        return;
    xrtc_rtx_destroy(s->rtx);
    xrtc_plat_mutex_deinit(&s->mu);
    free(s);
}

void xrtc_rtp_sender_configure(XrtcRtpSender *s, uint32_t ssrc,
                               uint8_t payload_type, uint32_t clock_rate) {
    xrtc_plat_mutex_lock(&s->mu);
    s->ssrc = ssrc;
    s->payload_type = payload_type;
    if (clock_rate != 0u)
        s->clock_rate = clock_rate;
    xrtc_plat_mutex_unlock(&s->mu);
}

// RTX 序号生成回调（绑定到本发送流的计数器）。
static uint16_t sender_next_rtx_seq(void *user) {
    XrtcRtpSender *s = (XrtcRtpSender *)user;
    xrtc_plat_mutex_lock(&s->mu);
    const uint16_t v = s->next_rtx_sequence++;
    xrtc_plat_mutex_unlock(&s->mu);
    return v;
}

// TWCC 序号生成：优先会话级分配器，否则私有计数器。
static uint16_t sender_next_twcc_seq_locked(XrtcRtpSender *s) {
    if (s->twcc_allocator != NULL)
        return xrtc_twcc_seq_alloc_next(s->twcc_allocator);
    return s->next_twcc_sequence++;
}

static uint16_t sender_next_twcc_seq(void *user) {
    XrtcRtpSender *s = (XrtcRtpSender *)user;
    xrtc_plat_mutex_lock(&s->mu);
    const uint16_t v = sender_next_twcc_seq_locked(s);
    xrtc_plat_mutex_unlock(&s->mu);
    return v;
}

// RTX 重传包发出时上报（携带新的 transport-wide 序号）。
static void sender_rtx_on_sent(uint16_t twcc_seq, uint32_t bytes,
                                uint64_t send_time_us, bool is_padding, void *user) {
    XrtcRtpSender *s = (XrtcRtpSender *)user;
    if (s->on_twcc_sent_fn != NULL)
        s->on_twcc_sent_fn(twcc_seq, bytes, send_time_us, 0, is_padding,
                            s->on_twcc_sent_user);
}

void xrtc_rtp_sender_set_send(XrtcRtpSender *s, XrtcRtxSendFn fn,
                              void *user) {
    s->send_fn = fn;
    s->send_user = user;
    // 重传器只依赖发送出口，不感知 ICE/DTLS/SRTP 的具体实现。
    // RTX/TWCC 协商参数在装配期（Configure* 之后、本调用之前）已固定，
    // 以快照注入；序号生成回调绑定到本发送流的计数器。
    if (fn != NULL && s->rtx == NULL) {
        xrtc_plat_mutex_lock(&s->mu);
        XrtcRtxConfig config;
        memset(&config, 0, sizeof(config));
        config.rtx_enabled =
            s->rtx_ssrc != 0u && s->rtx_payload_type != 0u;
        config.rtx_ssrc = s->rtx_ssrc;
        config.rtx_payload_type = s->rtx_payload_type;
        config.twcc_ext_id = s->twcc_ext_id;
        config.kind = s->kind == XRTC_JB_AUDIO ? XRTC_RTX_KIND_AUDIO
                                               : XRTC_RTX_KIND_VIDEO;
        xrtc_plat_mutex_unlock(&s->mu);
        s->rtx = xrtc_rtx_create(&config, fn, user,
                                 sender_next_rtx_seq, s,
                                 sender_next_twcc_seq, s);
        if (s->rtx != NULL)
            xrtc_rtx_set_on_sent(s->rtx, sender_rtx_on_sent, s);
    }
}

void xrtc_rtp_sender_configure_header_extensions(
    XrtcRtpSender *s, uint8_t abs_send_time_ext_id, uint8_t twcc_ext_id,
    uint8_t abs_capture_time_ext_id) {
    xrtc_plat_mutex_lock(&s->mu);
    s->abs_send_time_ext_id = abs_send_time_ext_id;
    s->twcc_ext_id = twcc_ext_id;
    s->abs_capture_time_ext_id = abs_capture_time_ext_id;
    if (s->rtx != NULL)
        xrtc_rtx_configure(s->rtx, s->rtx_ssrc, s->rtx_payload_type, s->twcc_ext_id);
    xrtc_plat_mutex_unlock(&s->mu);
}

void xrtc_rtp_sender_configure_rtx(XrtcRtpSender *s, uint32_t rtx_ssrc,
                                   uint8_t rtx_payload_type) {
    xrtc_plat_mutex_lock(&s->mu);
    s->rtx_ssrc = rtx_ssrc;
    s->rtx_payload_type = rtx_payload_type;
    if (s->rtx != NULL)
        xrtc_rtx_configure(s->rtx, s->rtx_ssrc, s->rtx_payload_type, s->twcc_ext_id);
    xrtc_plat_mutex_unlock(&s->mu);
}

void xrtc_rtp_sender_set_on_twcc_sent(XrtcRtpSender *s,
                                      XrtcRtpSenderOnTwccFn fn, void *user) {
    s->on_twcc_sent_fn = fn;
    s->on_twcc_sent_user = user;
}

void xrtc_rtp_sender_set_probe_reserve(XrtcRtpSender *s,
                                       XrtcRtpSenderProbeReserveFn fn, void *user) {
    s->probe_reserve_fn = fn;
    s->probe_reserve_user = user;
}

void xrtc_rtp_sender_set_twcc_allocator(XrtcRtpSender *s,
                                        XrtcTwccSeqAllocator *allocator) {
    xrtc_plat_mutex_lock(&s->mu);
    s->twcc_allocator = allocator;
    xrtc_plat_mutex_unlock(&s->mu);
}

// 生成本帧的 RTP 时间戳（仅在 WriteFrame 持锁内调用）。
static uint32_t sender_next_media_timestamp(XrtcRtpSender *s,
                                            const XrtcFrame *frame) {
    // 外部采集时间戳（毫秒）优先：首帧为原点 + RFC3550 随机初始偏移。
    // 回退（小于原点）时钳制为原点，避免回绕。
    if (frame->timestamp != 0u) {
        if (!s->ext_ts_inited) {
            s->ext_ts_origin_ms = frame->timestamp;
            s->ext_ts_inited = true;
        }
        const uint64_t delta_ms =
            frame->timestamp > s->ext_ts_origin_ms
                ? frame->timestamp - s->ext_ts_origin_ms : 0u;
        return s->timestamp_offset + (uint32_t)(
            (delta_ms * (uint64_t)s->clock_rate) / 1000ULL);
    }
    // 内部 WebRTC 风格时间轴：与对端墙钟无关的随机偏移起点。
    if (s->kind == XRTC_JB_AUDIO && frame->duration != 0u) {
        // 音频按采样数精确累进：喂帧突发或抖动不会污染接收端按 RTP
        // 时间戳排布的播放间隔。
        const uint32_t ts = s->next_audio_ts;
        s->next_audio_ts += (uint32_t)(
            (frame->duration * (uint64_t)s->clock_rate) / 1000ULL);
        return ts;
    }
    // 视频（或时长未知的音频）：以首帧为原点的本机单调时钟。
    const uint64_t now = xrtc_plat_time_us();
    if (!s->ts_origin_inited) {
        s->ts_origin_us = now;
        s->ts_origin_inited = true;
    }
    return s->timestamp_offset + (uint32_t)(
        ((now - s->ts_origin_us) * (uint64_t)s->clock_rate) / 1000000ULL);
}

// 发送单个 payload 子包；成功时 *inout_seq 递增。
static bool sender_send_one_payload(XrtcRtpSender *s, const uint8_t *payload,
                                    uint32_t length, uint32_t timestamp,
                                    bool is_marker_last,
                                    uint16_t *inout_seq) {
    XrtcRtpPacket pkt;
    xrtc_rtp_packet_init(&pkt);
    XrtcRtpPacketHeader hdr;
    memset(&hdr, 0, sizeof(hdr));
    uint8_t ext[XRTC_SENDER_EXT_CAP];
    uint32_t ext_len = 0;
    uint16_t twcc_seq = 0;
    bool has_twcc = false;
    if (s->twcc_ext_id != 0u) {
        twcc_seq = sender_next_twcc_seq_locked(s);
        has_twcc = true;
        ext[ext_len++] = (uint8_t)(((s->twcc_ext_id & 0xFu) << 4) | 1u);
        xrtc_write_u16be(ext + ext_len, twcc_seq);
        ext_len += 2u;
    }
    if (s->abs_send_time_ext_id != 0u) {
        const uint32_t abs24 =
            xrtc_rtp_build_abs_send_time24(xrtc_plat_time_wall_ms());
        ext[ext_len++] =
            (uint8_t)(((s->abs_send_time_ext_id & 0xFu) << 4) | 2u);
        ext[ext_len++] = (uint8_t)((abs24 >> 16) & 0xFFu);
        ext[ext_len++] = (uint8_t)((abs24 >> 8) & 0xFFu);
        ext[ext_len++] = (uint8_t)(abs24 & 0xFFu);
    }
    if (s->abs_capture_time_ext_id != 0u) {
        const uint64_t ntp64 =
            xrtc_rtcp_timestamp_to_ntp(xrtc_plat_time_wall_ms());
        xrtc_rtp_bede_append_abs_capture_time(ext, &ext_len,
                                              s->abs_capture_time_ext_id,
                                              ntp64);
    } else {
        while ((ext_len & 3u) != 0u)
            ext[ext_len++] = 0u;
    }

    hdr.version = 2;
    hdr.padding = false;
    hdr.extension = ext_len > 0u;
    hdr.csrc_count = 0;
    hdr.marker = is_marker_last;
    hdr.payload_type = s->payload_type;
    hdr.sequence_number = *inout_seq;
    hdr.timestamp = timestamp;
    hdr.ssrc = s->ssrc;
    if (hdr.extension) {
        hdr.extension_profile = XRTC_RTP_TWCC_EXT_PROFILE;
        hdr.extension_length = ext_len;
        hdr.extension_payload = ext;
    }
    if (!xrtc_rtp_packet_set(&pkt, &hdr, payload, length))
        return false;

    const uint32_t need = xrtc_rtp_packet_serialized_size(&pkt);
    if (need == 0u)
        return false;
    uint8_t *raw = (uint8_t *)malloc(need);
    if (raw == NULL)
        return false;
    uint32_t actual = need;
    if (!xrtc_rtp_packet_write(&pkt, raw, &actual) || actual != need) {
        free(raw);
        return false;
    }

    // 用未加密 RTP 构造 NACK 缓存候选。只有首次发送成功后才通知重传器
    // 记录；失败包不应污染序号窗口或被后续 NACK 重传。
    XrtcRtpPacket saved;
    xrtc_rtp_packet_init(&saved);
    if (!xrtc_rtp_packet_take_raw(&saved, raw, need)) {
        free(raw);
        return false;
    }
    // take_raw 接管所有权；此后 raw 由 saved 管理。

    // 发送器只交付明文 RTP；出口负责 SRTP 和网络状态判定。发送失败的包
    // 不进入重传历史，也不推进发送统计。
    if (s->send_fn == NULL ||
        !s->send_fn(saved.raw, saved.raw_len, s->send_user)) {
        ++s->stat_pkt_failures;
        xrtc_rtp_packet_deinit(&saved);
        return false;
    }
    const uint64_t send_time_us = xrtc_plat_time_us();
    if (s->rtx != NULL)
        xrtc_rtx_record_sent(s->rtx, &saved);
    s->last_rtp_timestamp = timestamp;
    s->last_ts_uptime_ms = xrtc_plat_time_ms();
    ++s->packets_sent;
    s->octets_sent += length;
    if (has_twcc && s->on_twcc_sent_fn != NULL)
        s->on_twcc_sent_fn(twcc_seq, need, send_time_us, 0, false,
                            s->on_twcc_sent_user);
    *inout_seq = (uint16_t)(*inout_seq + 1u);
    xrtc_rtp_packet_deinit(&saved);
    return true;
}

bool xrtc_rtp_sender_write_frame(XrtcRtpSender *s, const XrtcFrame *frame) {
    if (frame == NULL || frame->data == NULL || frame->size == 0u)
        return false;
    xrtc_plat_mutex_lock(&s->mu);
    if (s->paused) {
        xrtc_plat_mutex_unlock(&s->mu);
        return false; // 砍层静默：帧由应用侧同步停编码
    }
    // 一个 sender 的 RTP sequence 必须严格递增。整帧持锁可避免多个应用
    // 线程并发 WriteFrame 时子包序列交叉；同时保证重传缓存的排序前提。
    if (s->ssrc == 0u || s->send_fn == NULL) {
        xrtc_plat_mutex_unlock(&s->mu);
        return false;
    }
    // 整帧突发发送计时起点：覆盖打包 + 每包 SRTP/拷贝/sendto 的全部耗时。
    const uint64_t t0_us = xrtc_plat_time_us();
    const uint32_t ts = sender_next_media_timestamp(s, frame);

    uint32_t payload_total = 0;
    uint32_t sub_count = 0;
    if (s->kind == XRTC_JB_VIDEO) {
        if (!xrtc_h264_create_payload(s->mtu, frame->data, frame->size,
                                      NULL, &payload_total, NULL,
                                      &sub_count)) {
            XRTC_LOGW("rtp_sender: h264 size calc failed");
            xrtc_plat_mutex_unlock(&s->mu);
            return false;
        }
    } else {
        if (!xrtc_opus_create_payload(s->mtu, frame->data, frame->size,
                                      NULL, &payload_total, NULL,
                                      &sub_count)) {
            xrtc_plat_mutex_unlock(&s->mu);
            return false;
        }
    }
    if (payload_total == 0u || sub_count == 0u) {
        xrtc_plat_mutex_unlock(&s->mu);
        return false;
    }

    uint8_t *buf = (uint8_t *)malloc(payload_total);
    uint32_t *sub_lens = (uint32_t *)malloc(sub_count * sizeof(uint32_t));
    bool ok = false;
    if (buf == NULL || sub_lens == NULL)
        goto out;
    {
        uint32_t actual_total = payload_total;
        uint32_t actual_count = sub_count;
        const bool filled =
            s->kind == XRTC_JB_VIDEO
                ? xrtc_h264_create_payload(s->mtu, frame->data, frame->size,
                                           buf, &actual_total, sub_lens,
                                           &actual_count)
                : xrtc_opus_create_payload(s->mtu, frame->data, frame->size,
                                           buf, &actual_total, sub_lens,
                                           &actual_count);
        if (!filled) {
            ok = false;
            goto out;
        }

        uint16_t seq = s->next_sequence;
        const uint8_t *p = buf;
        ok = true;
        for (uint32_t i = 0; i < actual_count; ++i) {
            const bool is_last = (i + 1u == actual_count);
            if (!sender_send_one_payload(s, p, sub_lens[i], ts, is_last,
                                         &seq)) {
                ok = false;
                break;
            }
            p += sub_lens[i];
        }
        s->next_sequence = seq;
    }

out:
    free(buf);
    free(sub_lens);
    // 发送耗时/失败统计：每 30s 输出一行汇总（avg/max 是本窗口内整帧
    // 阻塞毫秒），嵌入式平台据此可直接读出关键帧突发的真实阻塞时长。
    const uint64_t elapsed_us = xrtc_plat_time_us() - t0_us;
    ++s->stat_frames;
    if (!ok)
        ++s->stat_frame_failures;
    s->stat_send_us_total += elapsed_us;
    if (elapsed_us > s->stat_send_us_max)
        s->stat_send_us_max = elapsed_us;
    const uint64_t now_ms = xrtc_plat_time_ms();
    if (s->stat_win_start_ms == 0u)
        s->stat_win_start_ms = now_ms;
    if (now_ms - s->stat_win_start_ms >= 30000u && s->stat_frames > 0u) {
        XRTC_LOGI("rtp_sender: tx stats kind=%s frames=%llu frame_fail=%llu "
                  "avg=%.1fms max=%.1fms pkt_fail=%llu",
                  s->kind == XRTC_JB_VIDEO ? "video" : "audio",
                  (unsigned long long)s->stat_frames,
                  (unsigned long long)s->stat_frame_failures,
                  (double)s->stat_send_us_total / 1000.0 /
                      (double)s->stat_frames,
                  (double)s->stat_send_us_max / 1000.0,
                  (unsigned long long)s->stat_pkt_failures);
        s->stat_frames = 0;
        s->stat_frame_failures = 0;
        s->stat_send_us_total = 0;
        s->stat_send_us_max = 0;
        s->stat_pkt_failures = 0;
        s->stat_win_start_ms = now_ms;
    }
    xrtc_plat_mutex_unlock(&s->mu);
    return ok;
}

bool xrtc_rtp_sender_probe_ready(XrtcRtpSender *s) {
    // 忙仅影响本拍 try-send，不应误判为发送轨消失。
    if (!xrtc_plat_mutex_trylock(&s->mu))
        return true;
    const bool ready = !s->paused && s->ssrc != 0u && s->send_fn != NULL &&
                       s->twcc_ext_id != 0u && s->rtx_ssrc != 0u &&
                       s->rtx_payload_type != 0u;
    xrtc_plat_mutex_unlock(&s->mu);
    return ready;
}

uint32_t xrtc_rtp_sender_min_probe_bytes(XrtcRtpSender *s) {
    if (s == NULL || !xrtc_plat_mutex_trylock(&s->mu))
        return 25u;
    uint32_t ext_len = 3u;
    if (s->abs_send_time_ext_id != 0u)
        ext_len += 4u;
    ext_len = (ext_len + 3u) & ~3u;
    xrtc_plat_mutex_unlock(&s->mu);
    return 16u + ext_len + 1u;
}

bool xrtc_rtp_sender_try_send_probe_padding(
    XrtcRtpSender *s, uint16_t probe_id, uint32_t budget_bytes,
    uint32_t *sent_bytes) {
    *sent_bytes = 0;
    if (probe_id == 0u)
        return false;
    if (!xrtc_plat_mutex_trylock(&s->mu))
        return true;
    if (s->paused || s->ssrc == 0u || s->send_fn == NULL ||
        s->twcc_ext_id == 0u || s->rtx_ssrc == 0u || s->rtx_payload_type == 0u) {
        xrtc_plat_mutex_unlock(&s->mu);
        return false;
    }

    uint8_t raw[16u + XRTC_SENDER_EXT_CAP + XRTC_PROBE_MAX_PADDING] = {0};
    uint32_t ext_len = 3u;
    if (s->abs_send_time_ext_id != 0u)
        ext_len += 4u;
    ext_len = (ext_len + 3u) & ~3u;
    const uint32_t header_bytes = 16u + ext_len;
    const uint32_t limit = budget_bytes < s->mtu ? budget_bytes : s->mtu;
    if (limit <= header_bytes) {
        xrtc_plat_mutex_unlock(&s->mu);
        return true;
    }
    const uint32_t padding_bytes = limit - header_bytes < XRTC_PROBE_MAX_PADDING
                                      ? limit - header_bytes
                                      : XRTC_PROBE_MAX_PADDING;
    uint32_t total_bytes = header_bytes + padding_bytes;
    if (s->probe_reserve_fn != NULL) {
        total_bytes = s->probe_reserve_fn(probe_id, header_bytes + 1u,
                                         total_bytes, s->probe_reserve_user);
        if (total_bytes == 0u) {
            xrtc_plat_mutex_unlock(&s->mu);
            return true;
        }
    }
    const uint16_t twcc_seq = sender_next_twcc_seq_locked(s);
    raw[0] = 0xB0u;
    raw[1] = (uint8_t)(s->rtx_payload_type & 0x7Fu);
    // SRTP 已加密但 UDP 失败时，也不能复用同一 RTX 包索引。
    xrtc_write_u16be(raw + 2u, s->next_rtx_sequence++);
    xrtc_write_u32be(raw + 4u, s->last_rtp_timestamp);
    xrtc_write_u32be(raw + 8u, s->rtx_ssrc);
    xrtc_write_u16be(raw + 12u, XRTC_RTP_TWCC_EXT_PROFILE);
    xrtc_write_u16be(raw + 14u, (uint16_t)(ext_len / 4u));
    raw[16] = (uint8_t)(((s->twcc_ext_id & 0xFu) << 4) | 1u);
    xrtc_write_u16be(raw + 17u, twcc_seq);
    if (s->abs_send_time_ext_id != 0u) {
        const uint32_t abs24 =
            xrtc_rtp_build_abs_send_time24(xrtc_plat_time_wall_ms());
        raw[19] = (uint8_t)(((s->abs_send_time_ext_id & 0xFu) << 4) | 2u);
        raw[20] = (uint8_t)(abs24 >> 16);
        raw[21] = (uint8_t)(abs24 >> 8);
        raw[22] = (uint8_t)abs24;
    }
    raw[total_bytes - 1u] = (uint8_t)(total_bytes - header_bytes);

    if (!s->send_fn(raw, total_bytes, s->send_user)) {
        xrtc_plat_mutex_unlock(&s->mu);
        return false;
    }
    const uint64_t send_time_us = xrtc_plat_time_us();
    ++s->probe_packets_sent;
    s->probe_bytes_sent += total_bytes;
    if (s->on_twcc_sent_fn != NULL)
        s->on_twcc_sent_fn(twcc_seq, total_bytes, send_time_us, probe_id, true,
                            s->on_twcc_sent_user);
    *sent_bytes = total_bytes;
    xrtc_plat_mutex_unlock(&s->mu);
    return true;
}

uint32_t xrtc_rtp_sender_ssrc(const XrtcRtpSender *s) {
    return s->ssrc;
}

uint8_t xrtc_rtp_sender_payload_type(const XrtcRtpSender *s) {
    return s->payload_type;
}

uint32_t xrtc_rtp_sender_rtx_ssrc(const XrtcRtpSender *s) {
    return s->rtx_ssrc;
}

uint8_t xrtc_rtp_sender_rtx_payload_type(const XrtcRtpSender *s) {
    return s->rtx_payload_type;
}

bool xrtc_rtp_sender_rtx_enabled(const XrtcRtpSender *s) {
    return s->rtx_ssrc != 0u && s->rtx_payload_type != 0u;
}

XrtcJbKind xrtc_rtp_sender_kind(const XrtcRtpSender *s) {
    return s->kind;
}

uint32_t xrtc_rtp_sender_last_rtp_timestamp(const XrtcRtpSender *s) {
    return s->last_rtp_timestamp;
}

uint32_t xrtc_rtp_sender_rtp_timestamp_now(const XrtcRtpSender *s) {
    const uint32_t last_ts = s->last_rtp_timestamp;
    const uint64_t last_uptime = s->last_ts_uptime_ms;
    if (last_uptime == 0u)
        return last_ts; // 尚未发出媒体包
    // 外推增量用开机单调时钟：媒体时间轴不回退，SR 的 RTP 时间戳也不能回退。
    const uint64_t now = xrtc_plat_time_ms();
    const uint64_t delta = now > last_uptime ? now - last_uptime : 0u;
    return last_ts + (uint32_t)((delta * (uint64_t)s->clock_rate) / 1000ULL);
}

uint32_t xrtc_rtp_sender_packets_sent(const XrtcRtpSender *s) {
    return s->packets_sent;
}

uint32_t xrtc_rtp_sender_octets_sent(const XrtcRtpSender *s) {
    return s->octets_sent;
}

uint8_t xrtc_rtp_sender_twcc_ext_id(const XrtcRtpSender *s) {
    return s->twcc_ext_id;
}

uint32_t xrtc_rtp_sender_handle_nack(XrtcRtpSender *s, const uint16_t *seqs,
                                     uint32_t count) {
    if (s->paused)
        return 0; // 砍层静默：不重传已停的层
    return s->rtx != NULL ? xrtc_rtx_handle_nack(s->rtx, seqs, count) : 0u;
}

void xrtc_rtp_sender_set_paused(XrtcRtpSender *s, bool paused) {
    xrtc_plat_mutex_lock(&s->mu);
    s->paused = paused;
    xrtc_plat_mutex_unlock(&s->mu);
}

bool xrtc_rtp_sender_is_paused(const XrtcRtpSender *s) {
    return s->paused;
}

void xrtc_rtp_sender_set_nack_bitrate(XrtcRtpSender *s, uint64_t bps) {
    if (s->rtx != NULL)
        xrtc_rtx_set_bitrate_cap(s->rtx, bps);
}

XrtcRtpRtxStats xrtc_rtp_sender_rtx_stats(const XrtcRtpSender *s) {
    XrtcRtpRtxStats out;
    memset(&out, 0, sizeof(out));
    if (s->rtx != NULL) {
        out.packets_sent = xrtc_rtx_packets_sent(s->rtx);
        out.cache_misses = xrtc_rtx_cache_misses(s->rtx);
        out.throttled = xrtc_rtx_throttled(s->rtx);
    }
    return out;
}
