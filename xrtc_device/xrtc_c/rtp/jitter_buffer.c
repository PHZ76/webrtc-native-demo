// jitter_buffer.c — 音视频抖动缓冲共享的窗口管理、过期清理、抖动估计与丢包检测。
// 按序入哈希窗口，依据 RFC 3550 §A.8 计算抖动，基于真实墙钟超时清理过期包，
// 并将具体组帧逻辑委派给音视频各自的 drain_frames 回调。

#include "rtp/jitter_buffer_internal.h"

#include <stdlib.h>
#include <string.h>

#include "util/log.h"

#define JB_TOMB ((XrtcRtpPacket *)(uintptr_t)-1)
#define JB_MAP_HIGH_WATER (JB_MAP_CAP * 9 / 10)

static void default_packet_destroy(XrtcRtpPacket *pkt, void *user) {
    (void)user;
    xrtc_rtp_packet_deinit(pkt);
    free(pkt);
}

// ---- 哈希（开放寻址 + 墓碑；调用方须持 mu） ----

static uint32_t map_hash(uint16_t seq) {
    return seq & (JB_MAP_CAP - 1);
}

XrtcRtpPacket *xrtc_jb_map_find(XrtcJitterBuffer *jb, uint16_t seq) {
    uint32_t idx = map_hash(seq);
    for (uint32_t i = 0; i < JB_MAP_CAP; ++i) {
        XrtcRtpPacket *p = jb->map[(idx + i) & (JB_MAP_CAP - 1)];
        if (p == NULL)
            return NULL;
        if (p != JB_TOMB && p->header.sequence_number == seq)
            return p;
    }
    return NULL;
}

bool xrtc_jb_map_insert(XrtcJitterBuffer *jb, XrtcRtpPacket *pkt) {
    if (jb->map_count >= JB_MAP_HIGH_WATER) {
        XRTC_LOGW("%s jb: map full (%u), reject packet", jb->log_tag,
                  jb->map_count);
        return false;
    }
    uint32_t idx = map_hash(pkt->header.sequence_number);
    for (uint32_t i = 0; i < JB_MAP_CAP; ++i) {
        XrtcRtpPacket **slot = &jb->map[(idx + i) & (JB_MAP_CAP - 1)];
        if (*slot == NULL || *slot == JB_TOMB) {
            *slot = pkt;
            ++jb->map_count;
            return true;
        }
    }
    return false;
}

void xrtc_jb_map_erase(XrtcJitterBuffer *jb, uint16_t seq) {
    uint32_t idx = map_hash(seq);
    for (uint32_t i = 0; i < JB_MAP_CAP; ++i) {
        XrtcRtpPacket **slot = &jb->map[(idx + i) & (JB_MAP_CAP - 1)];
        if (*slot == NULL)
            return;
        if (*slot != JB_TOMB &&
            (*slot)->header.sequence_number == seq) {
            xrtc_rtp_packet_deinit(*slot);
            jb->packet_destroy(*slot, jb->destroy_user);
            *slot = JB_TOMB;
            --jb->map_count;
            return;
        }
    }
}

// 取出槽位但不销毁包（所有权转移给调用方）；未找到返回 NULL。
XrtcRtpPacket *xrtc_jb_map_take(XrtcJitterBuffer *jb, uint16_t seq) {
    uint32_t idx = map_hash(seq);
    for (uint32_t i = 0; i < JB_MAP_CAP; ++i) {
        XrtcRtpPacket **slot = &jb->map[(idx + i) & (JB_MAP_CAP - 1)];
        if (*slot == NULL)
            return NULL;
        if (*slot != JB_TOMB &&
            (*slot)->header.sequence_number == seq) {
            XrtcRtpPacket *pkt = *slot;
            *slot = JB_TOMB;
            --jb->map_count;
            return pkt;
        }
    }
    return NULL;
}

void xrtc_jb_map_erase_slot(XrtcJitterBuffer *jb, XrtcRtpPacket *pkt) {
    xrtc_jb_map_erase(jb, pkt->header.sequence_number);
}

// ---- 创建 / 销毁 ----

XrtcJitterBuffer *xrtc_jb_create(XrtcJbKind kind, uint32_t clock_rate,
                                 uint64_t max_latency_ms,
                                 XrtcJbPacketDestroyFn packet_destroy,
                                 void *destroy_user) {
    XrtcJitterBuffer *jb =
        (XrtcJitterBuffer *)calloc(1, sizeof(XrtcJitterBuffer));
    if (jb == NULL)
        return NULL;
    jb->kind = kind;
    if (kind == XRTC_JB_AUDIO) {
        jb->clock_rate = clock_rate == 0 ? 48000u : clock_rate;
        jb->max_latency_ms = max_latency_ms == 0 ? 200 : max_latency_ms;
        jb->log_tag = "audio";
        jb->drain_frames = xrtc_jb_audio_drain;
        jb->on_window_reset = NULL;
    } else {
        jb->clock_rate = clock_rate == 0 ? 90000u : clock_rate;
        jb->max_latency_ms = max_latency_ms == 0 ? 1000 : max_latency_ms;
        jb->log_tag = "video";
        jb->drain_frames = xrtc_jb_video_drain;
        jb->on_window_reset = xrtc_jb_video_on_window_reset;
    }
    jb->packet_destroy =
        packet_destroy != NULL ? packet_destroy : default_packet_destroy;
    jb->destroy_user = destroy_user;
    xrtc_plat_mutex_init(&jb->mu);
    return jb;
}

void xrtc_jb_destroy(XrtcJitterBuffer *jb) {
    if (jb == NULL)
        return;
    // 销毁窗口内未出帧的包。
    for (uint32_t i = 0; i < JB_MAP_CAP; ++i) {
        if (jb->map[i] != NULL && jb->map[i] != JB_TOMB) {
            xrtc_rtp_packet_deinit(jb->map[i]);
            jb->packet_destroy(jb->map[i], jb->destroy_user);
        }
    }
    // 销毁未派发的事件。
    for (uint32_t i = 0; i < jb->event_count; ++i) {
        free(jb->events[i].frame);
        if (jb->events[i].packet != NULL) {
            xrtc_rtp_packet_deinit(jb->events[i].packet);
            jb->packet_destroy(jb->events[i].packet, jb->destroy_user);
        }
    }
    xrtc_plat_mutex_deinit(&jb->mu);
    free(jb);
}

void xrtc_jb_set_on_frame_ready(XrtcJitterBuffer *jb,
                                XrtcJbOnFrameReadyFn fn, void *user) {
    xrtc_plat_mutex_lock(&jb->mu);
    jb->on_ready = fn;
    jb->on_ready_user = user;
    xrtc_plat_mutex_unlock(&jb->mu);
}

void xrtc_jb_set_on_frame_dropped(XrtcJitterBuffer *jb,
                                  XrtcJbOnFrameDroppedFn fn, void *user) {
    xrtc_plat_mutex_lock(&jb->mu);
    jb->on_dropped = fn;
    jb->on_dropped_user = user;
    xrtc_plat_mutex_unlock(&jb->mu);
}

// ---- 抖动估计（RFC 3550 §A.8） ----

static void update_jitter(XrtcJitterBuffer *jb, uint32_t rtp_timestamp) {
    // 单调时钟：墙钟（NTP 校时）跳变会瞬间产生巨大的假 |D|。
    const uint64_t now = xrtc_plat_time_ms();
    if (!jb->have_last_arrival) {
        jb->have_last_arrival = true;
        jb->last_rtp_timestamp = rtp_timestamp;
        jb->last_arrival_ms = now;
        return;
    }
    // arrival 差转换到与 RTP 时间戳相同的时钟。
    const int64_t arrival_delta_ticks =
        (int64_t)(((now - jb->last_arrival_ms) * jb->clock_rate) / 1000ULL);
    const int64_t rtp_delta =
        (int64_t)(int32_t)(rtp_timestamp - jb->last_rtp_timestamp);
    const int64_t d = arrival_delta_ticks - rtp_delta;
    const double abs_d = d < 0 ? (double)(-d) : (double)d;
    jb->jitter += (abs_d - jb->jitter) / 16.0;

    jb->last_rtp_timestamp = rtp_timestamp;
    jb->last_arrival_ms = now;
}

// ---- 窗口守卫与过期清理 ----

void xrtc_jb_base_reset_window(XrtcJitterBuffer *jb) {
    // 调用方须持 mu。
    for (uint32_t i = 0; i < JB_MAP_CAP; ++i) {
        if (jb->map[i] != NULL && jb->map[i] != JB_TOMB) {
            xrtc_rtp_packet_deinit(jb->map[i]);
            jb->packet_destroy(jb->map[i], jb->destroy_user);
            jb->map[i] = NULL;
        }
    }
    jb->map_count = 0;
    jb->started = false;
    if (jb->on_window_reset != NULL) {
        jb->on_window_reset(jb);
    }
}

void xrtc_jb_base_expire_old_packets(XrtcJitterBuffer *jb) {
    // 以真实驻留时间为准，而不是 RTP 时间戳差。时间戳可暂停、跳变或回绕，
    // 不能用于判断网络中的包是否超时。
    while (jb->started && jb->map_count > 0) {
        const uint64_t now = xrtc_plat_time_ms();
        if (jb->head_arrival_ms == 0 ||
            now - jb->head_arrival_ms <= jb->max_latency_ms) {
            return;
        }

        // head 包永久丢失时，直接返回会导致后续帧永久阻塞。跳到当前
        // 缓冲中最早的可用序列号，并把缺口报告为丢帧。
        XrtcRtpPacket *head_pkt = xrtc_jb_map_find(jb, jb->head_seq);
        if (head_pkt == NULL) {
            uint16_t next = jb->head_seq;
            bool found = false;
            while (next != jb->tail_seq) {
                next = (uint16_t)(next + 1);
                if (xrtc_jb_map_find(jb, next) != NULL) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                return;
            }
            xrtc_jb_base_drop_range(jb, jb->head_seq,
                                    (uint16_t)(next - 1), 0);
            jb->head_seq = next;
            jb->head_arrival_ms = now;
            continue;
        }
        const uint32_t expire_ts = head_pkt->header.timestamp;
        xrtc_jb_base_drop_range(jb, jb->head_seq, jb->head_seq, expire_ts);
        jb->head_seq = (uint16_t)(jb->head_seq + 1);
        jb->head_arrival_ms = now;
    }
}

void xrtc_jb_base_drop_range(XrtcJitterBuffer *jb, uint16_t first_seq,
                             uint16_t last_seq, uint32_t rtp_timestamp) {
    // 调用方须持 mu。
    uint16_t seq = first_seq;
    while (true) {
        xrtc_jb_map_erase(jb, seq);
        if (seq == last_seq)
            break;
        seq = (uint16_t)(seq + 1);
    }
    if (jb->event_count >= JB_EVENT_CAP) {
        XRTC_LOGW("%s jb: event queue full, drop drop-event seq=[%u,%u]",
                  jb->log_tag, first_seq, last_seq);
        return;
    }
    XrtcJbEvent *e = &jb->events[jb->event_count++];
    memset(e, 0, sizeof(*e));
    e->is_ready = false;
    e->first_seq = first_seq;
    e->last_seq = last_seq;
    e->rtp_ts = rtp_timestamp;
    XRTC_LOGD("%s jb: drop range seq=[%u,%u] ts=%u", jb->log_tag, first_seq,
              last_seq, rtp_timestamp);
}

bool xrtc_jb_base_queue_ready_packet(XrtcJitterBuffer *jb,
                                     XrtcRtpPacket *packet) {
    // 调用方须持 mu。音频事件直接引用原包（所有权转移给事件）。
    if (jb->event_count >= JB_EVENT_CAP) {
        XRTC_LOGW("%s jb: event queue full, drop ready seq=%u", jb->log_tag,
                  packet->header.sequence_number);
        return false;
    }
    XrtcJbEvent *e = &jb->events[jb->event_count++];
    memset(e, 0, sizeof(*e));
    e->is_ready = true;
    e->packet = packet;
    e->rtp_ts = packet->header.timestamp;
    return true;
}

// ---- Push ----

// Push 的锁内实现（窗口守卫 + 入窗 + 过期清理 + 组帧）。
static bool push_locked(XrtcJitterBuffer *jb, XrtcRtpPacket *packet) {
    const uint16_t seq = packet->header.sequence_number;
    const uint32_t ts = packet->header.timestamp;

    // 窗口守卫（须在 stale 判定之前）：
    //  - seq 大幅超前 tail：发送端重启/SSRC 重用/坏包，旧窗口整体失效；
    //  - seq 大幅落后 head 且缓冲已排空：发送端 seq 重启变小，旧 head
    //    永远不会被越过，不重置会永久冻结。
    if (jb->started) {
        if (xrtc_rtp_seq_newer(seq, jb->tail_seq) &&
            (uint16_t)(seq - jb->tail_seq) > JB_MAX_WINDOW_SPAN) {
            XRTC_LOGW("%s jitter: seq jump tail=%u seq=%u, reset window",
                      jb->log_tag, jb->tail_seq, seq);
            xrtc_jb_base_reset_window(jb);
        } else if (jb->map_count == 0 &&
                   xrtc_rtp_seq_newer(jb->head_seq, seq) &&
                   (uint16_t)(jb->head_seq - seq) > JB_MAX_STALE_SPAN) {
            XRTC_LOGW("%s jitter: seq restart head=%u seq=%u, reset window",
                      jb->log_tag, jb->head_seq, seq);
            xrtc_jb_base_reset_window(jb);
        }
    }

    if (!jb->started) {
        jb->started = true;
        jb->head_seq = seq;
        jb->tail_seq = seq;
        jb->head_arrival_ms = xrtc_plat_time_ms();
    }

    // 已过期：seq 落在 head 之前。
    if (xrtc_rtp_seq_newer(jb->head_seq, seq)) {
        XRTC_LOGD("%s jitter: drop stale seq=%u head=%u", jb->log_tag, seq,
                  jb->head_seq);
        return false;
    }

    // 重复。
    if (xrtc_jb_map_find(jb, seq) != NULL) {
        return false;
    }

    // 抖动统计在去重之后：重传副本（同 timestamp 不同到达时刻）和 padding
    // 探测包都会污染估计，不计入。
    if (packet->payload_length > 0) {
        update_jitter(jb, ts);
    }

    if (!xrtc_jb_map_insert(jb, packet)) {
        return false;
    }

    // 推进 tail。
    if (xrtc_rtp_seq_newer(seq, jb->tail_seq)) {
        jb->tail_seq = seq;
    }

    // 先按时间窗口过期，再尝试出帧。
    xrtc_jb_base_expire_old_packets(jb);
    jb->drain_frames(jb);
    return true;
}

// 将积压的就绪/丢弃事件在锁外派发给回调；公开方法在释放 mu 后调用。
static void flush_callbacks(XrtcJitterBuffer *jb) {
    XrtcJbEvent events[JB_EVENT_CAP];
    uint32_t event_count;
    XrtcJbOnFrameReadyFn on_ready;
    void *on_ready_user;
    XrtcJbOnFrameDroppedFn on_dropped;
    void *on_dropped_user;

    xrtc_plat_mutex_lock(&jb->mu);
    event_count = jb->event_count;
    memcpy(events, jb->events, event_count * sizeof(events[0]));
    jb->event_count = 0;
    on_ready = jb->on_ready;
    on_ready_user = jb->on_ready_user;
    on_dropped = jb->on_dropped;
    on_dropped_user = jb->on_dropped_user;
    xrtc_plat_mutex_unlock(&jb->mu);

    // 锁外派发：回调可安全重入本类方法。
    for (uint32_t i = 0; i < event_count; ++i) {
        XrtcJbEvent *e = &events[i];
        if (e->is_ready) {
            if (on_ready == NULL) {
                // 无人接收也要释放事件持有的资源。
            } else if (e->packet != NULL) {
                on_ready(e->packet->payload, e->packet->payload_length,
                         e->rtp_ts, e->is_keyframe, on_ready_user);
            } else if (e->frame != NULL) {
                on_ready(e->frame, e->frame_len, e->rtp_ts, e->is_keyframe,
                         on_ready_user);
            }
            // 事件所有权出清。
            free(e->frame);
            if (e->packet != NULL) {
                xrtc_rtp_packet_deinit(e->packet);
                jb->packet_destroy(e->packet, jb->destroy_user);
            }
        } else if (on_dropped != NULL) {
            on_dropped(e->first_seq, e->last_seq, e->rtp_ts, on_dropped_user);
        }
    }
}

bool xrtc_jb_push(XrtcJitterBuffer *jb, XrtcRtpPacket *packet) {
    if (packet == NULL)
        return false;
    bool accepted;
    xrtc_plat_mutex_lock(&jb->mu);
    accepted = push_locked(jb, packet);
    xrtc_plat_mutex_unlock(&jb->mu);
    flush_callbacks(jb);
    return accepted;
}

void xrtc_jb_get_missing_seqs(XrtcJitterBuffer *jb, uint16_t *out_seqs,
                              uint32_t max_count, uint32_t *out_count) {
    if (out_count == NULL)
        return;
    *out_count = 0;
    if (out_seqs == NULL || max_count == 0)
        return;

    xrtc_plat_mutex_lock(&jb->mu);
    xrtc_jb_base_expire_old_packets(jb);
    if (jb->started && jb->head_seq != jb->tail_seq) {
        uint16_t seq = jb->head_seq;
        while (xrtc_rtp_seq_newer(jb->tail_seq, seq) &&
               *out_count < max_count) {
            if (xrtc_jb_map_find(jb, seq) == NULL) {
                out_seqs[(*out_count)++] = seq;
            }
            seq = (uint16_t)(seq + 1);
        }
    }
    xrtc_plat_mutex_unlock(&jb->mu);
    flush_callbacks(jb); // Expire 可能产生了丢弃事件
}

double xrtc_jb_jitter(XrtcJitterBuffer *jb) {
    xrtc_plat_mutex_lock(&jb->mu);
    const double j = jb->jitter;
    xrtc_plat_mutex_unlock(&jb->mu);
    return j;
}

uint64_t xrtc_jb_max_latency_ms(XrtcJitterBuffer *jb) {
    return jb->max_latency_ms;
}
