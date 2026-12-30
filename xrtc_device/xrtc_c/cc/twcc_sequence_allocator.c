// twcc_sequence_allocator.c — transport-wide 序号分配器实现。

#include "cc/twcc_sequence_allocator.h"

void xrtc_twcc_seq_alloc_init(XrtcTwccSeqAllocator *a) {
    xrtc_plat_mutex_init(&a->mu);
    a->next = 0;
}

void xrtc_twcc_seq_alloc_deinit(XrtcTwccSeqAllocator *a) {
    xrtc_plat_mutex_deinit(&a->mu);
}

uint16_t xrtc_twcc_seq_alloc_next(XrtcTwccSeqAllocator *a) {
    xrtc_plat_mutex_lock(&a->mu);
    const uint16_t v = a->next++;
    xrtc_plat_mutex_unlock(&a->mu);
    return v;
}
