// random.c — splitmix64 线程本地 PRNG 实现。
//
// 种子来源：地址熵 + 单调时钟 + 线程序号的混合。线程安全：每线程独立状态。

#include "util/random.h"

#include "platform/plat_thread.h"
#include "platform/plat_time.h"

// MSVC 的 C 编译器尚不支持标准 _Thread_local，用 declspec 兼容。
#if defined(_MSC_VER)
#define XRTC_TLS __declspec(thread)
#else
#define XRTC_TLS _Thread_local
#endif

static XRTC_TLS uint64_t g_state = 0;
static XRTC_TLS int g_seeded = 0;
static XrtcPlatMutex g_seed_mu;
static int g_seed_mu_ready = 0;
static uint64_t g_thread_seq = 0;

static void seed_once(void) {
    if (g_seeded)
        return;
    if (!g_seed_mu_ready) {
        xrtc_plat_mutex_init(&g_seed_mu);
        g_seed_mu_ready = 1;
    }
    xrtc_plat_mutex_lock(&g_seed_mu);
    uint64_t seq = ++g_thread_seq;
    xrtc_plat_mutex_unlock(&g_seed_mu);

    uint64_t z = (uint64_t)xrtc_plat_time_ms() * 0x9E3779B97F4A7C15ull;
    z ^= (uint64_t)(uintptr_t)&z * 0xBF58476D1CE4E5B9ull;
    z += seq * 0x2545F4914F6CDD1Dull + 0x9E3779B97F4A7C15ull;
    g_state = z;
    g_seeded = 1;
}

uint64_t xrtc_random_u64(void) {
    seed_once();
    // splitmix64
    g_state += 0x9E3779B97F4A7C15ull;
    uint64_t z = g_state;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

uint32_t xrtc_random_u32(void) {
    return (uint32_t)xrtc_random_u64();
}

uint32_t xrtc_random_alphanum(char *out, uint32_t length) {
    static const char kAlphanum[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    for (uint32_t i = 0; i < length; ++i) {
        out[i] = kAlphanum[xrtc_random_u32() % (uint32_t)(sizeof(kAlphanum) - 1)];
    }
    return length;
}
