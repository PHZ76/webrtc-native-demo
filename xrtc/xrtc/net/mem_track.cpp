// mem_track.cpp — 进程级内存统计（XRTC_MEM_TRACK 编译开关，见 mem_track.h）。
//
// 实现要点：
//  - 每个分配块前置 32 字节头 {magic, size, base, reserved}，delete/free 时
//    从 user 指针前 32 字节读回；base 记录传给 free 的基址（aligned new
//    时头不位于 malloc 返回地址）；magic 校验用于识别「.so 内部分配、经被
//    wrap 的代码释放」的异域指针，校验失败直通 __real_free 不计数。
//  - 计数器全部 relaxed atomic：new/delete 是热路径，不加锁；32 字节头
//    保持 user 指针 16 字节对齐（64 位），且是 32 位平台最大对齐的倍数。
//  - operator new 内不得再触发被统计的分配：本文件只走 RealMalloc/RealFree
//    与 memcpy，不使用任何 STL 容器，不存在递归。

#include "net/mem_track.h"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>

#ifdef XRTC_MEM_TRACK_WRAP_MALLOC
// GNU ld --wrap 语义：本对象内对 malloc/free 的引用也会被重定向到
// __wrap_*，因此计数路径必须显式走 __real_* 绕开。
extern "C" {
void* __real_malloc(std::size_t);
void* __real_realloc(void*, std::size_t);
void __real_free(void*);
}
#endif

namespace xrtc {
namespace {

struct Counters {
    std::atomic<std::uint64_t> live{0};
    std::atomic<std::uint64_t> peak{0};
    std::atomic<std::uint64_t> allocs{0};
    std::atomic<std::uint64_t> frees{0};
};

Counters g_cxx;
Counters g_c;

constexpr std::uint64_t kMagic = 0x4D454D54524B0001ULL;  // "MEMTRK\0\1"
constexpr std::size_t kHeaderSize = 32;

struct AllocHeader {
    std::uint64_t magic;
    std::uint64_t size;
    void* base;      // 传给 free 的基址（aligned new 时与头地址不同）
    std::uint64_t reserved;
};

void* RealMalloc(std::size_t n) {
#ifdef XRTC_MEM_TRACK_WRAP_MALLOC
    return __real_malloc(n);
#else
    return std::malloc(n);
#endif
}

void RealFree(void* p) {
#ifdef XRTC_MEM_TRACK_WRAP_MALLOC
    __real_free(p);
#else
    std::free(p);
#endif
}

void AddBytes(Counters& c, std::uint64_t n) {
    const std::uint64_t cur =
        c.live.fetch_add(n, std::memory_order_relaxed) + n;
    c.allocs.fetch_add(1, std::memory_order_relaxed);
    std::uint64_t p = c.peak.load(std::memory_order_relaxed);
    while (cur > p &&
           !c.peak.compare_exchange_weak(p, cur, std::memory_order_relaxed)) {
    }
}

void SubBytes(Counters& c, std::uint64_t n) {
    c.live.fetch_sub(n, std::memory_order_relaxed);
    c.frees.fetch_add(1, std::memory_order_relaxed);
}

void* TrackAlloc(Counters& c, std::size_t n) {
    if (n > static_cast<std::size_t>(-1) - kHeaderSize) {
        return nullptr;
    }
    void* raw = RealMalloc(n + kHeaderSize);
    if (raw == nullptr) {
        return nullptr;
    }
    auto* hdr = static_cast<AllocHeader*>(raw);
    hdr->magic = kMagic;
    hdr->size = n;
    hdr->base = raw;
    hdr->reserved = 0;
    AddBytes(c, n);
    return static_cast<char*>(raw) + kHeaderSize;
}

void TrackFree(Counters& c, void* user) noexcept {
    if (user == nullptr) {
        return;
    }
    auto* hdr = reinterpret_cast<AllocHeader*>(
        static_cast<char*>(user) - kHeaderSize);
    if (hdr->magic != kMagic) {
        // 异域指针（.so 内部分配经被 wrap 的代码释放）：不计数直接释放。
        RealFree(user);
        return;
    }
    const std::uint64_t size = hdr->size;
    void* base = hdr->base;
    SubBytes(c, size);
    RealFree(base);
}

}  // namespace

bool IsMemTrackEnabled() {
#ifdef XRTC_MEM_TRACK
    return true;
#else
    return false;
#endif
}

XrtcMemStats GetMemTrackSnapshot() {
    XrtcMemStats s;
    s.enabled = IsMemTrackEnabled();
#ifdef XRTC_MEM_TRACK
    s.cxx_live_bytes = g_cxx.live.load(std::memory_order_relaxed);
    s.cxx_peak_bytes = g_cxx.peak.load(std::memory_order_relaxed);
    s.cxx_alloc_calls = g_cxx.allocs.load(std::memory_order_relaxed);
    s.cxx_free_calls = g_cxx.frees.load(std::memory_order_relaxed);
    s.c_live_bytes = g_c.live.load(std::memory_order_relaxed);
    s.c_peak_bytes = g_c.peak.load(std::memory_order_relaxed);
    s.c_alloc_calls = g_c.allocs.load(std::memory_order_relaxed);
    s.c_free_calls = g_c.frees.load(std::memory_order_relaxed);
#endif
    return s;
}

}  // namespace xrtc

#ifdef XRTC_MEM_TRACK

namespace xrtc {
namespace {

void* CxxAlloc(std::size_t n) {
    return TrackAlloc(g_cxx, n);
}

void CxxFree(void* user) noexcept {
    TrackFree(g_cxx, user);
}

void* CxxAllocAligned(std::size_t n, std::size_t align) {
    // 保证对齐步长至少容纳并对齐 AllocHeader，且加法不溢出。
    if (align < alignof(AllocHeader)) {
        align = alignof(AllocHeader);
    }
    if (n > static_cast<std::size_t>(-1) - kHeaderSize - align) {
        return nullptr;
    }
    // 额外 align 字节保证能找到对齐的 user 位置；头仍紧贴 user 前 32 字节。
    void* raw = RealMalloc(n + kHeaderSize + align);
    if (raw == nullptr) {
        return nullptr;
    }
    auto addr = reinterpret_cast<std::uintptr_t>(raw) + kHeaderSize;
    addr = (addr + align - 1) & ~static_cast<std::uintptr_t>(align - 1);
    void* user = reinterpret_cast<void*>(addr);
    auto* hdr = reinterpret_cast<AllocHeader*>(addr - kHeaderSize);
    hdr->magic = kMagic;
    hdr->size = n;
    hdr->base = raw;
    hdr->reserved = 0;
    AddBytes(g_cxx, n);
    return user;
}

}  // namespace
}  // namespace xrtc

// ---------------------------------------------------------------------------
// C++ 桶：全局 operator new/delete 替换（进程内所有 C++ 分配都走这里）。
// 强符号替换标准库的 weak 定义；静态库场景由 xrtc_api.cpp 对
// GetMemTrackSnapshot 的引用保证本对象文件被链接进来。
// ---------------------------------------------------------------------------

void* operator new(std::size_t n) {
    if (void* p = xrtc::CxxAlloc(n)) {
        return p;
    }
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
    throw std::bad_alloc();
#else
    std::abort();
#endif
}

void* operator new[](std::size_t n) {
    return operator new(n);
}

void* operator new(std::size_t n, const std::nothrow_t&) noexcept {
    return xrtc::CxxAlloc(n);
}

void* operator new[](std::size_t n, const std::nothrow_t&) noexcept {
    return xrtc::CxxAlloc(n);
}

void operator delete(void* p) noexcept {
    xrtc::CxxFree(p);
}

void operator delete[](void* p) noexcept {
    xrtc::CxxFree(p);
}

void operator delete(void* p, std::size_t) noexcept {
    xrtc::CxxFree(p);
}

void operator delete[](void* p, std::size_t) noexcept {
    xrtc::CxxFree(p);
}

void operator delete(void* p, const std::nothrow_t&) noexcept {
    xrtc::CxxFree(p);
}

void operator delete[](void* p, const std::nothrow_t&) noexcept {
    xrtc::CxxFree(p);
}

#if defined(__cpp_aligned_new) || (defined(_MSC_VER) && _MSC_VER >= 1912)

void* operator new(std::size_t n, std::align_val_t align) {
    if (void* p = xrtc::CxxAllocAligned(n, static_cast<std::size_t>(align))) {
        return p;
    }
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
    throw std::bad_alloc();
#else
    std::abort();
#endif
}

void* operator new[](std::size_t n, std::align_val_t align) {
    return operator new(n, align);
}

void* operator new(std::size_t n, std::align_val_t align,
                   const std::nothrow_t&) noexcept {
    return xrtc::CxxAllocAligned(n, static_cast<std::size_t>(align));
}

void* operator new[](std::size_t n, std::align_val_t align,
                     const std::nothrow_t&) noexcept {
    return xrtc::CxxAllocAligned(n, static_cast<std::size_t>(align));
}

void operator delete(void* p, std::align_val_t) noexcept {
    xrtc::CxxFree(p);
}

void operator delete[](void* p, std::align_val_t) noexcept {
    xrtc::CxxFree(p);
}

void operator delete(void* p, std::size_t, std::align_val_t) noexcept {
    xrtc::CxxFree(p);
}

void operator delete[](void* p, std::size_t, std::align_val_t) noexcept {
    xrtc::CxxFree(p);
}

void operator delete(void* p, std::align_val_t, const std::nothrow_t&) noexcept {
    xrtc::CxxFree(p);
}

void operator delete[](void* p, std::align_val_t, const std::nothrow_t&) noexcept {
    xrtc::CxxFree(p);
}

#endif  // aligned new

// ---------------------------------------------------------------------------
// C 桶：GNU ld --wrap=malloc/calloc/realloc/free 拦截（仅 demo_ipc 等
// Linux Makefile 构建启用；覆盖 mbedtls/libsrtp/usrsctp 等 C 库）。
// operator new 已绕开（走 __real_malloc），不会产生重复计数。
// ---------------------------------------------------------------------------

#ifdef XRTC_MEM_TRACK_WRAP_MALLOC

extern "C" {

void* __wrap_malloc(std::size_t n) {
    return xrtc::TrackAlloc(xrtc::g_c, n);
}

void* __wrap_calloc(std::size_t nelem, std::size_t size) {
    // calloc 溢出语义：nelem*size 溢出返回 nullptr，且分配结果必须清零。
    if (size != 0 && nelem > static_cast<std::size_t>(-1) / size) {
        return nullptr;
    }
    const std::size_t total = nelem * size;
    void* p = xrtc::TrackAlloc(xrtc::g_c, total);
    if (p != nullptr && total > 0) {
        std::memset(p, 0, total);
    }
    return p;
}

void* __wrap_realloc(void* user, std::size_t n) {
    if (user == nullptr) {
        return xrtc::TrackAlloc(xrtc::g_c, n);
    }
    auto* hdr = reinterpret_cast<xrtc::AllocHeader*>(
        static_cast<char*>(user) - xrtc::kHeaderSize);
    if (hdr->magic != xrtc::kMagic) {
        // 异域指针：直通，不做计数。
        return __real_realloc(user, n);
    }
    const std::uint64_t old_size = hdr->size;
    void* base = hdr->base;
    void* np = xrtc::TrackAlloc(xrtc::g_c, n);
    if (np == nullptr) {
        return nullptr;
    }
    std::memcpy(np, user, old_size < n ? old_size : n);
    xrtc::SubBytes(xrtc::g_c, old_size);
    __real_free(base);
    return np;
}

void __wrap_free(void* user) {
    if (user == nullptr) {
        return;
    }
    auto* hdr = reinterpret_cast<xrtc::AllocHeader*>(
        static_cast<char*>(user) - xrtc::kHeaderSize);
    if (hdr->magic != xrtc::kMagic) {
        __real_free(user);
        return;
    }
    const std::uint64_t size = hdr->size;
    void* base = hdr->base;
    xrtc::SubBytes(xrtc::g_c, size);
    __real_free(base);
}

}  // extern "C"

#endif  // XRTC_MEM_TRACK_WRAP_MALLOC

#endif  // XRTC_MEM_TRACK
