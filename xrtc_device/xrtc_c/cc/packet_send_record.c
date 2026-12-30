// packet_send_record.c — 序号直接映射环形缓冲实现。

#include "cc/packet_send_record.h"

#include <string.h>

#define PSR_MASK (XRTC_PACKET_SEND_RECORD_CAPACITY - 1u)

void xrtc_psr_init(XrtcPacketSendRecord *log) {
    if (log != NULL)
        memset(log, 0, sizeof(*log));
}

void xrtc_psr_add(XrtcPacketSendRecord *log, uint16_t sequence,
                  uint32_t size_bytes, uint64_t send_time_us,
                  uint16_t probe_id, bool is_padding) {
    if (log == NULL)
        return;
    XrtcSentPacket *e = &log->entries[sequence & PSR_MASK];
    if (e->valid)
        ++log->evicted;
    e->sequence = sequence;
    e->probe_id = probe_id;
    e->is_padding = is_padding;
    e->size_bytes = size_bytes;
    e->send_time_us = send_time_us;
    e->valid = true;
    e->reported_lost = false;
    ++log->added;
}

bool xrtc_psr_take(XrtcPacketSendRecord *log, uint16_t sequence,
                   XrtcSentPacket *out) {
    return xrtc_psr_feedback(log, sequence, true, 0, out);
}

bool xrtc_psr_feedback(XrtcPacketSendRecord *log, uint16_t sequence,
                       bool received, uint32_t window, XrtcSentPacket *out) {
    if (log == NULL)
        return false;
    XrtcSentPacket *e = &log->entries[sequence & PSR_MASK];
    // 序号校验：同槽可能是其他序号的条目（回绕后复用或已淘汰）。
    const bool late = received && e->reported_lost;
    if (e->sequence != sequence || (!e->valid && !late)) {
        ++log->misses;
        return false;
    }
    if (out != NULL)
        *out = *e;
    e->valid = false;
    e->reported_lost = !received;
    e->loss_window = window;
    return true;
}
