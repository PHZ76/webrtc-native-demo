// video_jitter_buffer.c — 视频抖动缓冲组帧实现。
// 从 head_seq 扫描连续同 timestamp 包，遇 marker bit 或时间戳跳变后
// 交 H.264 解包器输出 Annex-B；超延迟上限的未补齐窗口主动丢弃。

#include "rtp/jitter_buffer_internal.h"

#include <stdlib.h>
#include <string.h>

#include "rtp/h264_depayloader.h"
#include "rtp/h264_payloader.h"
#include "util/log.h"

// 组帧扫描上限：8192 覆盖 4K 单帧分片数（约 4MB / 1200B ≈ 3.5k 片）。
#define VIDEO_SCAN_LIMIT 8192
// 帧内待组装包数组容量（与扫描上限一致；超出即视为不可恢复）。
#define VIDEO_FRAME_PKTS_CAP 512

// 解析 FU-A/FU-B 分片头；非 FU 包或 payload 过短返回 false。
// 输出 S（首分片）/ E（尾分片）位（RFC 6184 §5.8）。
static bool parse_fu_bits(const XrtcRtpPacket *pkt, bool *s_bit,
                          bool *e_bit) {
    const uint8_t *p = pkt->payload;
    const uint32_t n = pkt->payload_length;
    if (p == NULL || n < XRTC_H264_FUA_HEADER_SIZE)
        return false;
    const uint8_t nal_type = p[0] & 0x1Fu;
    if (nal_type != XRTC_H264_FUA_INDICATOR &&
        nal_type != XRTC_H264_FUB_INDICATOR)
        return false;
    *s_bit = (p[1] & 0x80u) != 0;
    *e_bit = (p[1] & 0x40u) != 0;
    return true;
}

void xrtc_jb_video_on_window_reset(XrtcJitterBuffer *jb) {
    jb->resume_valid = false;
}

static void maybe_log_stats(XrtcJitterBuffer *jb) {
    const uint64_t now = xrtc_plat_time_ms();
    if (jb->stat_window_start_ms == 0) {
        jb->stat_window_start_ms = now;
        return;
    }
    const uint64_t elapsed = now - jb->stat_window_start_ms;
    if (elapsed < 1000) {
        return;
    }
    // 卡在洞口时每包都会进 DrainFrames，统计行照常输出（0 帧即是信号）。
    XRTC_LOGI("video jb stats: +%llu frames (%.1f/s) +%llu dropped "
              "+%llu holes +%llu bytes buffered=%u last_ts=%u",
              (unsigned long long)jb->stat_frames,
              jb->stat_frames * 1000.0 / (double)elapsed,
              (unsigned long long)jb->stat_dropped,
              (unsigned long long)jb->stat_holes,
              (unsigned long long)jb->stat_bytes,
              jb->map_count,
              jb->stat_has_ts ? jb->stat_last_ts : 0u);
    jb->stat_frames = 0;
    jb->stat_dropped = 0;
    jb->stat_holes = 0;
    jb->stat_bytes = 0;
    jb->stat_window_start_ms = now;
}

void xrtc_jb_video_drain(XrtcJitterBuffer *jb) {
    // 调用方须持 mu。
    maybe_log_stats(jb);
    while (jb->started && jb->map_count > 0) {
        XrtcRtpPacket *first_pkt = xrtc_jb_map_find(jb, jb->head_seq);
        if (first_pkt == NULL) {
            return;
        }
        // 纯 padding 包（GCC 探测等）：只作序号占位，不参与组帧。
        if (first_pkt->payload_length == 0) {
            xrtc_jb_map_erase(jb, jb->head_seq);
            jb->head_seq = (uint16_t)(jb->head_seq + 1);
            jb->head_arrival_ms = xrtc_plat_time_ms();
            continue;
        }
        const uint32_t frame_ts = first_pkt->header.timestamp;

        // 扫描连续 seq 的同 timestamp 包，直到 marker bit 或 timestamp 变化。
        // 同时做 FU-A 完整性校验（RFC 6184 §5.8）：
        //  - 帧的第一个有效包若是 FU 且 S=0，说明首分片已不可恢复（head 跳过
        //    缺口或流从中间开始），整帧废弃；
        //  - 帧结束时仍有未闭合的 FU（S=1 后没有配对的 E），说明尾分片丢失。
        //
        // 快速路径：head 未变且上次卡住的洞仍未填上 → 直接返回。
        // 每包到达都重复扫描整帧（4K 单帧数千分片）是 O(n²)，这里压成 O(1)；
        // 洞被填上后走完整扫描，一次组出整帧。
        if (jb->resume_valid && jb->resume_head == jb->head_seq &&
            xrtc_jb_map_find(jb, jb->resume_seq) == NULL) {
            return;
        }

        const XrtcRtpPacket *frame_pkts[VIDEO_FRAME_PKTS_CAP];
        uint32_t frame_pkt_count = 0;
        bool got_marker = false;
        bool saw_payload = false; // 是否已遇到帧内第一个有效包
        bool head_lost = false;   // 首分片缺失，帧不可恢复
        bool fu_open = false;     // 存在未闭合的 FU-A 分片序列
        uint16_t scan = jb->head_seq;
        for (int i = 0; i < VIDEO_SCAN_LIMIT; ++i) {
            XrtcRtpPacket *pkt = xrtc_jb_map_find(jb, scan);
            if (pkt == NULL) {
                // 记住洞的位置；head 推进（出帧/丢帧/过期）后自动失效。
                // 逐洞日志会刷盘阻塞 I/O 线程、加剧收包溢出，洞数只并入
                // 每秒统计（见 maybe_log_stats）。
                if (!jb->resume_valid || jb->resume_seq != scan ||
                    jb->resume_head != jb->head_seq) {
                    ++jb->stat_holes;
                }
                jb->resume_valid = true;
                jb->resume_seq = scan;
                jb->resume_head = jb->head_seq;
                return; // 中间有空洞，等待重传或更多到达。
            }
            if (pkt->payload_length == 0) {
                // padding 包跳过；不以其 timestamp 判定帧边界。
                scan = (uint16_t)(scan + 1);
                continue;
            }
            if (pkt->header.timestamp != frame_ts) {
                // 进入下一帧；上一帧未带 marker 但 timestamp 变化也算结束。
                got_marker = true;
                scan = (uint16_t)(scan - 1); // 回退一格作为 last_seq
                break;
            }
            bool s_bit = false, e_bit = false;
            if (parse_fu_bits(pkt, &s_bit, &e_bit)) {
                if (!saw_payload && !s_bit) {
                    head_lost = true; // 首分片缺失，NAL 头无从重建
                }
                if (s_bit) {
                    fu_open = true;
                } else if (e_bit) {
                    fu_open = false;
                }
            }
            saw_payload = true;
            if (frame_pkt_count < VIDEO_FRAME_PKTS_CAP) {
                frame_pkts[frame_pkt_count++] = pkt;
            } else {
                // 超出数组容量：视为不可恢复帧丢弃。
                head_lost = true;
            }
            // H.264：marker bit=1 即帧结束。FU-A end 通常也置 marker。
            if (pkt->header.marker) {
                got_marker = true;
                break;
            }
            scan = (uint16_t)(scan + 1);
        }

        if (!got_marker) {
            return; // 未拿到完整一帧。
        }

        const uint16_t last_seq = scan;
        if (head_lost || fu_open) {
            // 帧不完整：留到超时只会输出残帧，直接丢弃并上报，
            // 让接收侧尽快走到下一帧（通常等下一个 keyframe）。
            XRTC_LOGD("video jitter: drop incomplete frame ts=%u seq=[%u,%u] "
                      "%s",
                      frame_ts, jb->head_seq, last_seq,
                      head_lost ? "fu-start lost" : "fu-end lost");
            ++jb->stat_dropped;
            xrtc_jb_base_drop_range(jb, jb->head_seq, last_seq, frame_ts);
            jb->head_seq = (uint16_t)(last_seq + 1);
            jb->head_arrival_ms = xrtc_plat_time_ms();
            jb->resume_valid = false; // head 已推进，续扫位置失效
            continue;
        }

        // NAL 拼装（Annex-B + 关键帧标记）委托给 depayloader。
        XrtcIoBuffer frame;
        xrtc_iobuf_init(&frame, 0);
        bool is_keyframe = false;
        xrtc_h264_depayload(frame_pkts, frame_pkt_count, &frame,
                            &is_keyframe);
        XRTC_LOGD("video jb: frame ready ts=%u seq=[%u,%u] pkts=%u "
                  "bytes=%u kf=%d",
                  frame_ts, jb->head_seq, scan, frame_pkt_count,
                  xrtc_iobuf_len(&frame), is_keyframe ? 1 : 0);

        // 移除已组装的包。
        {
            uint16_t s = jb->head_seq;
            while (true) {
                xrtc_jb_map_erase(jb, s);
                if (s == last_seq)
                    break;
                s = (uint16_t)(s + 1);
            }
        }
        jb->head_seq = (uint16_t)(last_seq + 1);
        jb->head_arrival_ms = xrtc_plat_time_ms();
        jb->resume_valid = false; // head 已推进，续扫位置失效

        if (xrtc_iobuf_len(&frame) > 0) {
            ++jb->stat_frames;
            jb->stat_bytes += xrtc_iobuf_len(&frame);
            jb->stat_last_ts = frame_ts;
            jb->stat_has_ts = true;
            // 事件入队（帧字节所有权转移），由 flush_callbacks 锁外派发。
            if (jb->event_count >= JB_EVENT_CAP) {
                XRTC_LOGW("video jb: event queue full, drop frame ts=%u",
                          frame_ts);
            } else {
                XrtcJbEvent *e = &jb->events[jb->event_count++];
                memset(e, 0, sizeof(*e));
                e->is_ready = true;
                e->frame = frame.raw;
                e->frame_len = xrtc_iobuf_len(&frame);
                e->rtp_ts = frame_ts;
                e->is_keyframe = is_keyframe;
                frame.raw = NULL; // 所有权已转移
            }
        }
        xrtc_iobuf_deinit(&frame);
    }
}
