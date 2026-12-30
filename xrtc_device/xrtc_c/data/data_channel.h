// data_channel.h — DataChannel 对象内部实现。
//
// 采用互斥锁保护的侵入式引用计数，所有字段由对象内嵌互斥锁保护；
// 用户回调在锁外触发（支持回调内重入）。Close 路径先同步迁移状态为 CLOSED，
// 再异步投递 on_close 回调。

#ifndef XRTC_DATA_DATA_CHANNEL_H_
#define XRTC_DATA_DATA_CHANNEL_H_

#include <stdbool.h>
#include <stdint.h>

#include "platform/plat_thread.h"
#include "xrtc.h"

#ifdef __cplusplus
extern "C" {
#endif

/// label 内嵌缓冲容量（超长截断到 127 字符）。
#define XRTC_DC_LABEL_LEN 128

/// @brief 包发送回调（注入底层 SCTP 发送函数）。
typedef bool (*XrtcDcPacketSendFn)(uint16_t stream_id, bool binary,
                                   const uint8_t *data, uint32_t len,
                                   void *user);

struct XrtcDataChannel {
    XrtcPlatMutex mu; // 保护以下全部字段
    uint32_t refs;
    char label[XRTC_DC_LABEL_LEN];
    uint16_t id;
    bool ordered;
    XrtcDataChannelState state;
    XrtcDcOnOpenFn on_open;
    void *on_open_user;
    XrtcDcOnMessageFn on_message;
    void *on_message_user;
    XrtcDcOnCloseFn on_close;
    void *on_close_user;
    /// 底层 SCTP 发送（fn + user 对；user 为 manager，borrowed——Close 后
    /// 通道状态必为 CLOSED，send 不会触碰它）。
    XrtcDcPacketSendFn packet_send;
    void *packet_send_user;
    uint64_t messages_sent;
    uint64_t bytes_sent;
    uint64_t messages_received;
    uint64_t bytes_received;
};

/// @brief 创建通道（refs=1 归调用方；初始状态 CONNECTING）。失败返回 NULL。
XrtcDataChannel *xrtc_dc_create(const char *label, uint16_t id, bool ordered);

// ---- 库内接口（manager / registry / PC 事件派发使用）----

/// @brief 注入底层 SCTP 发送函数。
void xrtc_dc_set_packet_send(XrtcDataChannel *dc, XrtcDcPacketSendFn fn,
                             void *user);
/// @brief 在 CONNECTING 状态按 DTLS 角色重分配 stream id（RFC 8832）。
void xrtc_dc_set_id_for_transport(XrtcDataChannel *dc, uint16_t id);
/// @brief 迁移 CONNECTING → OPEN 并触发 on_open（状态单向，Closed 不复活）。
void xrtc_dc_mark_open(XrtcDataChannel *dc);
/// @brief 幂等迁移为 CLOSED，不触发回调（close 路径的同步收口）。
void xrtc_dc_force_closed(XrtcDataChannel *dc);
/// @brief 触发 on_close 回调（dispatch 线程；与 force_closed 配对）。
void xrtc_dc_notify_closed(XrtcDataChannel *dc);
/// @brief 交付接收消息、更新统计并触发 on_message。
void xrtc_dc_deliver_message(XrtcDataChannel *dc, const uint8_t *data,
                             uint32_t size, bool binary);

#ifdef __cplusplus
}
#endif

#endif // XRTC_DATA_DATA_CHANNEL_H_
