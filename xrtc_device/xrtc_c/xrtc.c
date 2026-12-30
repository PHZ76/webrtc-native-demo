// xrtc.c — 公开 API 的进程级生命周期实现。
//
// 线程模型：Init/Deinit 引用计数与全局资源初始化在同一互斥锁内完成；
// 并发 Init 时后到线程等待首个线程完成（或回滚）后才能返回成功。

#include "xrtc.h"

#include <stdlib.h>
#include <string.h>

#include <mbedtls/threading.h>
#include <psa/crypto.h>
#include <psa/crypto_extra.h>
#include <srtp2/srtp.h>

#include "platform/plat_socket.h"
#include "platform/plat_thread.h"
#include "util/log.h"
#include "util/mem_track.h"

static XrtcPlatMutex g_init_mu;
static bool g_init_mu_ready = false;
static int g_init_ref = 0;

static const char *kVersion = "0.1.0";

static int crypto_mutex_init(mbedtls_platform_mutex_t *mu) {
    xrtc_plat_mutex_init(mu);
    return 0;
}

static void crypto_mutex_destroy(mbedtls_platform_mutex_t *mu) {
    xrtc_plat_mutex_deinit(mu);
}

static int crypto_mutex_lock(mbedtls_platform_mutex_t *mu) {
    xrtc_plat_mutex_lock(mu);
    return 0;
}

static int crypto_mutex_unlock(mbedtls_platform_mutex_t *mu) {
    xrtc_plat_mutex_unlock(mu);
    return 0;
}

static int crypto_cond_init(mbedtls_platform_condition_variable_t *cv) {
    xrtc_plat_cv_init(cv);
    return 0;
}

static void crypto_cond_destroy(mbedtls_platform_condition_variable_t *cv) {
    xrtc_plat_cv_deinit(cv);
}

static int crypto_cond_signal(mbedtls_platform_condition_variable_t *cv) {
    xrtc_plat_cv_signal(cv);
    return 0;
}

static int crypto_cond_broadcast(mbedtls_platform_condition_variable_t *cv) {
    xrtc_plat_cv_broadcast(cv);
    return 0;
}

static int crypto_cond_wait(mbedtls_platform_condition_variable_t *cv,
                            mbedtls_platform_mutex_t *mu) {
    xrtc_plat_cv_wait(cv, mu);
    return 0;
}

bool xrtc_init(void) {
    if (!g_init_mu_ready) {
        xrtc_plat_mutex_init(&g_init_mu);
        g_init_mu_ready = true;
    }
    xrtc_plat_mutex_lock(&g_init_mu);
    if (g_init_ref > 0) {
        ++g_init_ref;
        xrtc_plat_mutex_unlock(&g_init_mu);
        return true;
    }

    xrtc_log_backend_init();
    xrtc_log_set_level(XRTC_LOG_INFO);
    // 诊断开关：XRTC_LOG_LEVEL=debug/info/warn/error 覆盖默认级别。
    {
        const char *lvl = getenv("XRTC_LOG_LEVEL");
        if (lvl != NULL) {
            if (strcmp(lvl, "debug") == 0)
                xrtc_log_set_level(XRTC_LOG_DEBUG);
            else if (strcmp(lvl, "warn") == 0)
                xrtc_log_set_level(XRTC_LOG_WARN);
            else if (strcmp(lvl, "error") == 0)
                xrtc_log_set_level(XRTC_LOG_ERROR);
        }
    }

    if (!xrtc_plat_net_init()) {
        xrtc_plat_mutex_unlock(&g_init_mu);
        return false;
    }

    // 多个 PC 的 STUN/DTLS 并发访问 PSA 全局 key slots，须先安装线程保护。
    mbedtls_threading_set_alt(crypto_mutex_init, crypto_mutex_destroy,
        crypto_mutex_lock, crypto_mutex_unlock, crypto_cond_init,
        crypto_cond_destroy, crypto_cond_signal, crypto_cond_broadcast,
        crypto_cond_wait);
    if (psa_crypto_init() != PSA_SUCCESS) {
        mbedtls_psa_crypto_free();
        mbedtls_threading_free_alt();
        xrtc_plat_net_deinit();
        xrtc_plat_mutex_unlock(&g_init_mu);
        return false;
    }
    if (srtp_init() != srtp_err_status_ok) {
        mbedtls_psa_crypto_free();
        mbedtls_threading_free_alt();
        xrtc_plat_net_deinit();
        xrtc_plat_mutex_unlock(&g_init_mu);
        return false;
    }

    g_init_ref = 1;
    xrtc_plat_mutex_unlock(&g_init_mu);
    XRTC_LOGI("xrtc_device %s initialized", kVersion);
    return true;
}

void xrtc_deinit(void) {
    if (!g_init_mu_ready)
        return;
    xrtc_plat_mutex_lock(&g_init_mu);
    if (g_init_ref <= 0) {
        xrtc_plat_mutex_unlock(&g_init_mu);
        return; // 多次反初始化保护
    }
    if (--g_init_ref > 0) {
        xrtc_plat_mutex_unlock(&g_init_mu);
        return; // 还有引用
    }
    srtp_shutdown();
    mbedtls_psa_crypto_free();
    mbedtls_threading_free_alt();
    xrtc_plat_net_deinit();
    xrtc_plat_mutex_unlock(&g_init_mu);
    XRTC_LOGI("xrtc_device deinitialized");
}

const char *xrtc_version(void) {
    return kVersion;
}

void xrtc_set_log_level(XrtcLogLevel level) {
    xrtc_log_set_level(level);
}

void xrtc_set_log_sink(XrtcLogSink cb, void *user) {
    xrtc_log_set_sink(cb, user);
}

XrtcMemStats xrtc_get_mem_stats(void) {
    return xrtc_mem_track_snapshot();
}
