// twcc_sequence_allocator.h — 会话级 transport-wide 序号分配器。
// 同一传输上的所有 RTP 流（媒体/RTX/探测包）共享单调递增的 16 位序号空间。

#ifndef XRTC_CC_TWCC_SEQUENCE_ALLOCATOR_H_
#define XRTC_CC_TWCC_SEQUENCE_ALLOCATOR_H_

#include <stdint.h>

#include "platform/plat_thread.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct XrtcTwccSeqAllocator {
    XrtcPlatMutex mu;
    uint16_t next;
} XrtcTwccSeqAllocator;

void xrtc_twcc_seq_alloc_init(XrtcTwccSeqAllocator *a);
void xrtc_twcc_seq_alloc_deinit(XrtcTwccSeqAllocator *a);
/// @brief 分配下一个 transport-wide 序号（16 位自然回绕）。
uint16_t xrtc_twcc_seq_alloc_next(XrtcTwccSeqAllocator *a);

#ifdef __cplusplus
}
#endif

#endif // XRTC_CC_TWCC_SEQUENCE_ALLOCATOR_H_
