#ifdef _WIN32
#include <winsock2.h>
#endif

#include "rtc/xrtc_api.h"

#include <mutex>
#include <utility>

#include "net/logger.h"
#include "net/mem_track.h"

#include <psa/crypto.h>
#include <srtp2/srtp.h>

namespace xrtc {

namespace {

// 引用计数与全局资源初始化在同一互斥锁内完成：并发 Init 时，后到线程
// 必须等首个线程完成（或回滚）初始化后才能返回成功，否则会在 PSA/SRTP
// 尚未就绪时放行连接创建。Deinit 与 Init 同样互斥，避免状态交错。
std::mutex g_init_mu;
int g_init_ref = 0;

constexpr const char* kVersion = "1.0.0";

}  // namespace

bool Library::Init() {
    std::lock_guard<std::mutex> lk(g_init_mu);
    if (g_init_ref > 0) {
        ++g_init_ref;
        return true;
    }

    // 默认日志级别 INFO，调用方可在 Init 后通过 SetLogLevel 调整。
    // 成员函数名遮蔽自由函数，需显式限定到内部 logger。
    xrtc::SetLogLevel(LogLevel::kInfo);

#ifdef _WIN32
    // Winsock 进程级初始化，与 Deinit 中的 WSACleanup 按引用计数配对。
    WSADATA wsa_data;
    if (WSAStartup(MAKEWORD(2, 2), &wsa_data) != 0) {
        XRTC_LOGE("WSAStartup failed: %d", WSAGetLastError());
        return false;
    }
#endif

    // mbedTLS 4.x：所有加密操作（含 DTLS 握手、证书生成）前必须初始化
    // PSA Crypto 子系统（内部自带 RNG，无需再配置 entropy/DRBG）。
    if (psa_crypto_init() != PSA_SUCCESS) {
        XRTC_LOGE("psa_crypto_init failed");
#ifdef _WIN32
        WSACleanup();
#endif
        return false;
    }

    // libsrtp2 进程级初始化
    const srtp_err_status_t rc = srtp_init();
    if (rc != srtp_err_status_ok) {
        XRTC_LOGE("srtp_init failed: %d", static_cast<int>(rc));
#ifdef _WIN32
        WSACleanup();
#endif
        return false;
    }

    g_init_ref = 1;
    XRTC_LOGI("xrtc %s initialized", kVersion);
    return true;
}

void Library::Deinit() {
    std::lock_guard<std::mutex> lk(g_init_mu);
    if (g_init_ref <= 0) {
        return;  // 多次反初始化保护
    }
    if (--g_init_ref > 0) {
        return;  // 还有引用
    }

    srtp_shutdown();
#ifdef _WIN32
    WSACleanup();
#endif
    XRTC_LOGI("xrtc deinitialized");
}

const char* Library::GetVersion() {
    return kVersion;
}

XrtcMemStats Library::GetMemStats() {
    return GetMemTrackSnapshot();
}

void Library::SetLogLevel(XrtcLogLevel level) {
    // 公开枚举与内部 LogLevel 取值一一对应。
    xrtc::SetLogLevel(static_cast<LogLevel>(static_cast<int>(level)));
}

void Library::SetLogSink(LogSinkCallback cb) {
    if (!cb) {
        xrtc::SetLogPrinter(nullptr);
        return;
    }
    xrtc::SetLogPrinter(
        [cb = std::move(cb)](LogLevel level, std::string_view line) {
            cb(static_cast<XrtcLogLevel>(static_cast<int>(level)), line);
        });
}

}  // namespace xrtc
