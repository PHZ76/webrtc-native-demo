#ifndef XRTC_NET_MEM_TRACK_H_
#define XRTC_NET_MEM_TRACK_H_

#include "rtc/xrtc_api.h"

namespace xrtc {

// 进程级内存统计（编译开关 XRTC_MEM_TRACK，默认关闭、零开销）。
//
// 统计口径（粗口径，面向嵌入式内存评估与泄漏检测）：
//  - cxx 桶：替换全局 operator new/delete（含数组/sized/nothrow/aligned
//    变体），统计全部 C++ 堆请求字节。demo 内非 xrtc 的 C++ 分配（信令
//    rapidjson/cpp-httplib 等）占比极小，可近似视作 xrtc C++ 占用。
//  - c 桶：GNU ld --wrap 拦截 malloc/calloc/realloc/free（demo_ipc 的
//    Makefile 在 MEM_TRACK=1 时下发链接参数并定义
//    XRTC_MEM_TRACK_WRAP_MALLOC），覆盖 mbedtls/libsrtp/usrsctp 等 C 库。
//    未启用 --wrap 的平台（如 MSVC）该桶恒为 0。
//
// 精度说明：计数的是「请求字节」，不含 malloc 元数据（每块约 8~16B）、
// 对齐舍入、空闲链表缓存与碎片，也不含线程栈、代码/数据段、内核 socket
// 缓冲，因此进程 RSS 会高于统计值（典型高 20%~50% 另有固定开销），
// 详见 GetMemStats 头注释与 demo_ipc README。
bool IsMemTrackEnabled();

// 读取统计快照；未开启时返回全零且 enabled=false。线程安全（原子读）。
XrtcMemStats GetMemTrackSnapshot();

}  // namespace xrtc

#endif  // XRTC_NET_MEM_TRACK_H_
