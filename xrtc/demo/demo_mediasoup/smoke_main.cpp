// 阶段 0 冒烟：验证 xrtc_sfu 的三条依赖链可同进程编译链接。
//   1) xrtc 静态库及其全部传递依赖（mbedtls/srtp2/usrsctp/xrtc_goog_cc/ws2_32）；
//   2) cJSON（下沉在 demo/cjson，无异常，解析错误走返回值）；
//   3) cpp-httplib（v0.43.1，含 WebSocketClient 声明）。
// P1 起本文件保留为最小自检，真正客户端逻辑落在 ms_*.{h,cpp}。
#include <cstdio>
#include <string>

#include "rtc/xrtc_api.h"

#include "cjson_util.h"
#include "httplib.h"

namespace {

// 仅做 cJSON 的解析/序列化往返，不抛异常。
bool CJsonRoundTrip() {
    constexpr const char* kJson =
        R"({"id":7,"method":"publish","data":{"room":"test","audio":true}})";

    auto doc = xrtc_json::Parse(kJson);
    if (!doc || !cJSON_IsObject(doc.get())) {
        return false;
    }
    int id = 0;
    if (!xrtc_json::GetInt(doc.get(), "id", &id) || id != 7) {
        return false;
    }
    const cJSON* data = cJSON_GetObjectItemCaseSensitive(doc.get(), "data");
    std::string room;
    if (!xrtc_json::GetString(data, "room", &room) || room != "test") {
        return false;
    }
    return !xrtc_json::Print(doc.get()).empty();
}

// 实例化 httplib 类型即可证明头文件与宏配置（禁 brotli/zlib）可编译。
// 只构造不连接，阶段 0 不产生任何网络流量。
bool HttpLibCompiles() {
    httplib::Client cli("http://127.0.0.1:1");
    (void)cli;
    httplib::ws::WebSocketClient ws("ws://127.0.0.1:1/");
    (void)ws;
    return true;
}

}  // namespace

int main() {
    if (!xrtc::Library::Init()) {
        std::fprintf(stderr, "[smoke] xrtc::Library::Init failed\n");
        return 1;
    }
    std::printf("[smoke] xrtc version: %s\n", xrtc::Library::GetVersion());

    if (!CJsonRoundTrip()) {
        std::fprintf(stderr, "[smoke] cJSON round-trip failed\n");
        xrtc::Library::Deinit();
        return 2;
    }
    std::puts("[smoke] cJSON round-trip OK");

    if (!HttpLibCompiles()) {
        std::fprintf(stderr, "[smoke] cpp-httplib check failed\n");
        xrtc::Library::Deinit();
        return 3;
    }
    std::puts("[smoke] cpp-httplib OK");

    xrtc::Library::Deinit();
    std::puts("[smoke] all phase-0 dependency checks passed");
    return 0;
}
