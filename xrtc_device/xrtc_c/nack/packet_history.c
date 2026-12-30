// packet_history.c — RTP 重传历史实现。
//
// 缓存维护发送顺序而非按完整 16 位序号建表：窗口小于半个序号空间时，
// RFC 1982 回绕比较能够可靠地限定二分查找范围。保存的是深拷贝 wire 包，
// 原发送缓冲可立即复用。

#include "nack/packet_history.h"

#include <stdlib.h>
#include <string.h>

#include "platform/plat_thread.h"
#include "platform/plat_time.h"

// 容量 clamp 上下限。
#define XRTC_PH_CAP_MIN 1u
#define XRTC_PH_CAP_MAX 16384u

// 环形缓冲条目：grabbed 引用（refs > 0）延迟到最后一次 release 才释放。
typedef struct XrtcPhEntry {
    XrtcRtpPacket pkt;   // 必须是首成员：release 由包指针回算条目地址。
    uint64_t insert_ms;  // 单调毫秒，用于按存活期淘汰。
    uint32_t refs;       // 1 = 仅历史持有；lookup grab 后 +1。
} XrtcPhEntry;

struct XrtcPacketHistory {
    uint32_t capacity;    // 窗口最大条数（clamp 后）。
    uint64_t max_age_ms;  // 最大存活毫秒，0 表示不按时间淘汰。
    XrtcPlatMutex mu;
    XrtcPhEntry **ring;   // 固定容量环形数组，head 最老。
    uint32_t ring_cap;
    uint32_t head;
    uint32_t count;
};

// 窗口头尾序号（RFC 1982 半序空间）的范围检查。
static bool ph_within_window(uint16_t seq, uint16_t first, uint16_t last) {
    return !xrtc_rtp_seq_newer(first, seq) && !xrtc_rtp_seq_newer(seq, last);
}

static uint16_t ph_seq_of(const XrtcPhEntry *e) {
    return e->pkt.header.sequence_number;
}

// 释放条目内存（pkt 深拷贝缓冲 + 条目本体）。
static void ph_entry_free(XrtcPhEntry *e) {
    xrtc_rtp_packet_deinit(&e->pkt);
    free(e);
}

// 引用计数 -1；归零时真正释放。必须持锁调用。
static void ph_entry_unref(XrtcPhEntry *e) {
    if (--e->refs == 0)
        ph_entry_free(e);
}

// 从环形头持续淘汰超龄或超容量条目；必须持锁调用。
static void ph_update_window(XrtcPacketHistory *h, uint64_t now_ms) {
    while (h->count > 0) {
        XrtcPhEntry *front = h->ring[h->head];
        if (h->count <= h->capacity &&
            (h->max_age_ms == 0 ||
             now_ms - front->insert_ms <= h->max_age_ms)) {
            break;
        }
        ph_entry_unref(front);
        h->head = (h->head + 1) % h->ring_cap;
        --h->count;
    }
}

XrtcPacketHistory *xrtc_ph_create(uint32_t capacity, uint64_t max_age_ms) {
    XrtcPacketHistory *h = (XrtcPacketHistory *)calloc(1, sizeof(*h));
    if (h == NULL)
        return NULL;
    if (capacity < XRTC_PH_CAP_MIN)
        capacity = XRTC_PH_CAP_MIN;
    if (capacity > XRTC_PH_CAP_MAX)
        capacity = XRTC_PH_CAP_MAX;
    h->capacity = capacity;
    h->max_age_ms = max_age_ms;
    // 环形槽位按容量上限预分配；超时淘汰只移动 head，不发生内存抖动。
    h->ring_cap = capacity;
    h->ring = (XrtcPhEntry **)calloc(h->ring_cap, sizeof(XrtcPhEntry *));
    if (h->ring == NULL) {
        free(h);
        return NULL;
    }
    xrtc_plat_mutex_init(&h->mu);
    return h;
}

void xrtc_ph_destroy(XrtcPacketHistory *h) {
    if (h == NULL)
        return;
    for (uint32_t i = 0; i < h->count; ++i) {
        XrtcPhEntry *e = h->ring[(h->head + i) % h->ring_cap];
        ph_entry_free(e); // 销毁路径上不存在未归还的 grab 引用。
    }
    free(h->ring);
    xrtc_plat_mutex_deinit(&h->mu);
    free(h);
}

bool xrtc_ph_store(XrtcPacketHistory *h, const XrtcRtpPacket *packet) {
    if (h == NULL || packet == NULL)
        return false;
    // 深拷贝 wire 字节：优先用已持有的 raw 视图，否则现序列化一份。
    const uint8_t *src_raw = packet->raw;
    uint32_t src_len = packet->raw_len;
    uint8_t *tmp = NULL;
    if (src_raw == NULL) {
        src_len = xrtc_rtp_packet_serialized_size(packet);
        if (src_len == 0)
            return false;
        tmp = (uint8_t *)malloc(src_len);
        if (tmp == NULL)
            return false;
        if (!xrtc_rtp_packet_write(packet, tmp, &src_len)) {
            free(tmp);
            return false;
        }
        src_raw = tmp;
    }
    uint8_t *copy = (uint8_t *)malloc(src_len);
    if (copy == NULL) {
        free(tmp);
        return false;
    }
    memcpy(copy, src_raw, src_len);
    free(tmp);

    XrtcPhEntry *e = (XrtcPhEntry *)calloc(1, sizeof(*e));
    if (e == NULL) {
        free(copy);
        return false;
    }
    xrtc_rtp_packet_init(&e->pkt);
    if (!xrtc_rtp_packet_take_raw(&e->pkt, copy, src_len)) {
        free(copy);
        free(e);
        return false;
    }
    e->refs = 1;
    e->insert_ms = xrtc_plat_time_ms();

    xrtc_plat_mutex_lock(&h->mu);
    // 满环防写穿：写入前先把窗口收到 capacity 以内。先按龄淘汰，再按容量
    // 弹出最老一条——否则 count == ring_cap 时写入位置 (head+count) 回绕
    // 覆盖 head 槽位（旧条目泄漏 + 新条目立刻被淘汰释放 + 尾槽留悬垂指针，
    // 下一次 store 的尾序号比较即 use-after-free）。
    ph_update_window(h, e->insert_ms);
    if (h->count == h->capacity) {
        ph_entry_unref(h->ring[h->head]);
        h->head = (h->head + 1) % h->ring_cap;
        --h->count;
    }
    // 正常路径 sequence 严格递增。若底层发送失败后调用方复用 sequence，
    // 替换尾部同序号条目，避免破坏二分前提。
    if (h->count > 0 &&
        ph_seq_of(h->ring[(h->head + h->count - 1) % h->ring_cap]) ==
            e->pkt.header.sequence_number) {
        XrtcPhEntry *tail = h->ring[(h->head + h->count - 1) % h->ring_cap];
        ph_entry_unref(tail); // 若已被 grab 则仅减引用，最后 release 才释放。
        h->ring[(h->head + h->count - 1) % h->ring_cap] = e;
    } else {
        h->ring[(h->head + h->count) % h->ring_cap] = e;
        ++h->count;
    }
    ph_update_window(h, e->insert_ms);
    xrtc_plat_mutex_unlock(&h->mu);
    return true;
}

uint32_t xrtc_ph_lookup(XrtcPacketHistory *h,
                        const uint16_t *seq_list, uint32_t seq_count,
                        XrtcRtpPacket **out, uint32_t out_cap,
                        uint32_t *out_misses) {
    if (h == NULL || seq_list == NULL || out == NULL || out_cap == 0)
        return 0;
    if (out_misses != NULL)
        *out_misses = 0;
    uint32_t found = 0;

    xrtc_plat_mutex_lock(&h->mu);
    ph_update_window(h, xrtc_plat_time_ms());
    if (h->count == 0) {
        if (out_misses != NULL)
            *out_misses = seq_count;
        xrtc_plat_mutex_unlock(&h->mu);
        return 0;
    }
    const uint16_t first = ph_seq_of(h->ring[h->head]);
    const uint16_t last =
        ph_seq_of(h->ring[(h->head + h->count - 1) % h->ring_cap]);
    for (uint32_t i = 0; i < seq_count && found < out_cap; ++i) {
        const uint16_t seq = seq_list[i];
        if (!ph_within_window(seq, first, last)) {
            if (out_misses != NULL)
                ++*out_misses;
            continue;
        }
        // 二分查找首个不旧于目标 seq 的条目（RFC 1982 比较）。
        uint32_t lo = 0, hi = h->count;
        while (lo < hi) {
            const uint32_t mid = lo + (hi - lo) / 2;
            if (xrtc_rtp_seq_newer(
                    seq, ph_seq_of(h->ring[(h->head + mid) % h->ring_cap])))
                lo = mid + 1;
            else
                hi = mid;
        }
        if (lo == h->count ||
            ph_seq_of(h->ring[(h->head + lo) % h->ring_cap]) != seq) {
            if (out_misses != NULL)
                ++*out_misses;
            continue;
        }
        XrtcPhEntry *e = h->ring[(h->head + lo) % h->ring_cap];
        ++e->refs; // grab：归还前淘汰不会释放。
        out[found++] = &e->pkt;
    }
    xrtc_plat_mutex_unlock(&h->mu);
    return found;
}

void xrtc_ph_release(XrtcPacketHistory *h, XrtcRtpPacket **pkt_ptr) {
    if (h == NULL || pkt_ptr == NULL || *pkt_ptr == NULL)
        return;
    // pkt 是条目首成员，指针回算条目地址（offsetof 恒为 0）。
    XrtcPhEntry *e = (XrtcPhEntry *)(void *)*pkt_ptr;
    xrtc_plat_mutex_lock(&h->mu);
    ph_entry_unref(e);
    xrtc_plat_mutex_unlock(&h->mu);
    *pkt_ptr = NULL;
}

uint32_t xrtc_ph_size(XrtcPacketHistory *h) {
    if (h == NULL)
        return 0;
    xrtc_plat_mutex_lock(&h->mu);
    const uint32_t n = h->count;
    xrtc_plat_mutex_unlock(&h->mu);
    return n;
}
