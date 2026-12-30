// jitter_buffer_internal.h — 抖动缓冲内部结构与基类共享接口（仅库内使用）。

#ifndef XRTC_RTP_JITTER_BUFFER_INTERNAL_H_
#define XRTC_RTP_JITTER_BUFFER_INTERNAL_H_

#include "rtp/jitter_buffer.h"

// 窗口守卫阈值：新包超前 tail 超过该跨度视为发送端重启/坏包（须覆盖 4K
// 单帧分片数，8192 与组帧扫描上限一致）。
#define JB_MAX_WINDOW_SPAN 8192
// seq 落后 head 超过该跨度且缓冲已排空，视为发送端 seq 重启；阈值远大于
// 正常乱序/RTX 迟到的量级，避免误判。
#define JB_MAX_STALE_SPAN 1024

// 哈希容量（2 的幂，开放寻址 + 墓碑）。典型窗口远小于该值；负载超过
// 90% 时拒绝新包并告警。
#define JB_MAP_CAP 4096
// 就绪/丢弃事件数组容量；溢出丢弃并告警。
#define JB_EVENT_CAP 64

// 就绪/丢弃事件：回调在锁外派发（见 jb_flush_callbacks），事件自带数据
// 所有权，保证派发期间载荷有效。
typedef struct XrtcJbEvent {
    bool is_ready;
    uint8_t *frame;       // owned（视频：拼装后的 Annex-B 帧）
    uint32_t frame_len;
    XrtcRtpPacket *packet; // owned（音频：直接引用原包）
    bool is_keyframe;
    uint32_t rtp_ts;
    uint16_t first_seq;
    uint16_t last_seq;
} XrtcJbEvent;

struct XrtcJitterBuffer {
    XrtcJbKind kind;
    uint32_t clock_rate;
    uint64_t max_latency_ms;

    // 组帧回调：Push 完成入窗与过期清理后调用（持有 mu）。
    void (*drain_frames)(XrtcJitterBuffer *jb);
    // ResetWindow 时子类复位自身状态（如视频的续扫位置）；可为 NULL。
    void (*on_window_reset)(XrtcJitterBuffer *jb);

    XrtcJbPacketDestroyFn packet_destroy;
    void *destroy_user;

    // RTP 序列号 → 完整 RTP 包（owned）。开放寻址 + 墓碑。
    XrtcRtpPacket *map[JB_MAP_CAP];
    uint32_t map_count;

    bool started;
    uint16_t head_seq;   // 下一帧的起始 seq（含）。
    uint16_t tail_seq;   // 最近一次入队的最大 seq（含）。
    uint64_t head_arrival_ms;

    XrtcJbOnFrameReadyFn on_ready;
    void *on_ready_user;
    XrtcJbOnFrameDroppedFn on_dropped;
    void *on_dropped_user;

    XrtcJbEvent events[JB_EVENT_CAP]; // 持有 mu 访问
    uint32_t event_count;

    XrtcPlatMutex mu;

    // 抖动估计状态。
    bool have_last_arrival;
    uint32_t last_rtp_timestamp;
    uint64_t last_arrival_ms;
    double jitter;

    const char *log_tag; // "audio" / "video"，仅用于日志区分。

    // ---- 视频专属状态（组帧续扫与每秒统计） ----
    bool resume_valid;
    uint16_t resume_seq;
    uint16_t resume_head;
    uint64_t stat_window_start_ms;
    uint64_t stat_frames;
    uint64_t stat_dropped;
    uint64_t stat_holes;
    uint64_t stat_bytes;
    uint32_t stat_last_ts;
    bool stat_has_ts;
};

// ---- 基类共享逻辑（jitter_buffer.c 导出） ----

void xrtc_jb_base_reset_window(XrtcJitterBuffer *jb);
void xrtc_jb_base_expire_old_packets(XrtcJitterBuffer *jb);
void xrtc_jb_base_drop_range(XrtcJitterBuffer *jb, uint16_t first_seq,
                             uint16_t last_seq, uint32_t rtp_timestamp);
// 音频事件直接引用原包（所有权转移给事件）；false = 队列满未接管。
bool xrtc_jb_base_queue_ready_packet(XrtcJitterBuffer *jb,
                                     XrtcRtpPacket *packet);

// 哈希操作（调用方须持 mu）。
XrtcRtpPacket *xrtc_jb_map_find(XrtcJitterBuffer *jb, uint16_t seq);
bool xrtc_jb_map_insert(XrtcJitterBuffer *jb, XrtcRtpPacket *pkt);
void xrtc_jb_map_erase(XrtcJitterBuffer *jb, uint16_t seq);
void xrtc_jb_map_erase_slot(XrtcJitterBuffer *jb, XrtcRtpPacket *pkt);
// 取出槽位但不销毁包（所有权转移给调用方）；未找到返回 NULL。
XrtcRtpPacket *xrtc_jb_map_take(XrtcJitterBuffer *jb, uint16_t seq);

// 组帧实现（video/audio 各自 .c 导出）。
void xrtc_jb_video_drain(XrtcJitterBuffer *jb);
void xrtc_jb_video_on_window_reset(XrtcJitterBuffer *jb);
void xrtc_jb_audio_drain(XrtcJitterBuffer *jb);

#endif // XRTC_RTP_JITTER_BUFFER_INTERNAL_H_
