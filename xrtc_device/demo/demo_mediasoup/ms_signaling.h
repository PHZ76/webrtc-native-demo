// ms_signaling.h — mediasoup SFU JSON-over-WebSocket 信令客户端。
// 支持同步请求-响应（按 id 匹配，可多线程并发调用）与服务端主动通知。
// 线程模型：connect 后启动 WS 读线程；通知回调在读线程触发，回调内禁止调用
// ms_signaling_request（会自死锁），需投递到业务线程处理。
// 所有权：create 返回 owned，与 destroy 配对。

#ifndef MS_SIGNALING_H_
#define MS_SIGNALING_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MsSignaling MsSignaling;

/// @brief 服务端主动通知；data_json 为 data 字段的原始 JSON 文本（可能为
/// NULL 表示无 data 字段），仅回调期间有效。
typedef void (*MsSignalingNotifyFn)(const char *event, const char *data_json,
                                    void *user);

/// @brief 创建信令客户端（owned）。url 形如 "ws://127.0.0.1:28000/ws"
/// （host 仅支持 IPv4 文本或 localhost；本 demo 不引入 DNS 解析）。
MsSignaling *ms_signaling_create(const char *url);
void ms_signaling_destroy(MsSignaling *s);

/// @brief 建立 TCP + WS 握手并启动读线程。
bool ms_signaling_connect(MsSignaling *s, char *err, uint32_t err_cap);
/// @brief 幂等关闭：关连接、停读线程、唤醒全部等待中的请求（返回失败）。
void ms_signaling_close(MsSignaling *s);
bool ms_signaling_is_open(MsSignaling *s);

/// @brief 同步请求-响应。
/// @param data_json data 字段的已序列化 JSON 对象（"{}" 表空对象），
///        调用方保证合法。
/// @param out_data 非 NULL 时接收响应 data 的原始 JSON 文本副本
///        （malloc'd，调用方负责 free；无 data 字段时为 "{}"）。
/// @return 超时/连接失败/服务端 ok=false 时返回 false，原因写入 err。
bool ms_signaling_request(MsSignaling *s, const char *method,
                          const char *data_json, char **out_data, char *err,
                          uint32_t err_cap, int timeout_ms);

/// @brief 注册/替换通知回调。
void ms_signaling_on_notification(MsSignaling *s, MsSignalingNotifyFn fn,
                                  void *user);
/// @brief 置空通知回调并等待在途回调全部返回；销毁回调目标对象前必须先调
/// 本方法（防 UAF）。
void ms_signaling_clear_notification(MsSignaling *s);

#ifdef __cplusplus
}
#endif

#endif // MS_SIGNALING_H_
