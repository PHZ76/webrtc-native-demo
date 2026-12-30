// mem_track.h — 进程级 C 堆内存分配统计。
//
// 经 GNU ld --wrap=malloc/calloc/realloc/free 拦截统计（MSVC 无等价机制，
// enabled=false 并返回全零）。

#ifndef XRTC_UTIL_MEM_TRACK_H_
#define XRTC_UTIL_MEM_TRACK_H_

#include <stdbool.h>

#include "xrtc.h"

// 读取统计快照；未开启时返回全零且 enabled=false。线程安全。
XrtcMemStats xrtc_mem_track_snapshot(void);

#endif // XRTC_UTIL_MEM_TRACK_H_
