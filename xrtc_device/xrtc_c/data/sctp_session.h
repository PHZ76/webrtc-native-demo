// sctp_session.h — 基于 usrsctp 的单 SCTP association 与 DCEP 传输。
//
// 通过全局生命周期网关（gate）与 inflight 计数同步 usrsctp 内部线程回调与
// 会话销毁：Close 置关闭标志并等待在飞回调排空后返回，防止回调访问已销毁对象。
// 线程模型：调用线程固定为 rtc_queue 线程，内部使用递归互斥锁支持 conninput 重入。

#ifndef XRTC_DATA_SCTP_SESSION_H_
#define XRTC_DATA_SCTP_SESSION_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct XrtcSctpSession XrtcSctpSession;

/// @brief 将 SCTP 数据报交给 DTLS application-data 下层的回调。
typedef bool (*XrtcSctpOutboundFn)(const uint8_t *data, uint32_t len,
                                   void *user);
/// @brief 收到远端 DCEP OPEN（WebRTC 远端开通道）。
typedef void (*XrtcSctpOnOpenFn)(uint16_t stream_id, const char *label,
                                 void *user);
/// @brief 本端 DCEP OPEN 被对端 ACK。
typedef void (*XrtcSctpOnAckFn)(uint16_t stream_id, void *user);
/// @brief association 建立 / 丢失（SCTP_COMM_LOST/CANT_STR_ASSOC：超长中断
/// 超过心跳/重传阈值，关联不可恢复）。
typedef void (*XrtcSctpOnAssocFn)(void *user);
/// @brief 收到数据消息。
typedef void (*XrtcSctpOnMessageFn)(uint16_t stream_id, bool binary,
                                    const uint8_t *data, uint32_t len,
                                    void *user);

/// @brief 创建会话（未初始化）；owned。
XrtcSctpSession *xrtc_sctp_create(void);
/// @brief = Close + 释放本体。
void xrtc_sctp_destroy(XrtcSctpSession *s);

/// @brief 注入出站通道并建立 SCTP association；重复调用安全。
bool xrtc_sctp_init(XrtcSctpSession *s, XrtcSctpOutboundFn outbound,
                    void *user);
/// @brief 关闭 association；可安全重复调用（排空在飞回调后返回）。
void xrtc_sctp_close(XrtcSctpSession *s);
/// @brief 输入 DTLS 解出的 SCTP 数据（在 rtc_queue 线程调用）。
bool xrtc_sctp_process_packet(XrtcSctpSession *s, const uint8_t *data,
                              uint32_t len);

/// @brief 发送 DCEP OPEN 开通数据通道。
bool xrtc_sctp_send_dcep(XrtcSctpSession *s, uint16_t stream_id,
                         const char *label, bool ordered);
/// @brief 发送数据消息（文本/二进制由 PPID 区分）。
bool xrtc_sctp_send_data(XrtcSctpSession *s, uint16_t stream_id, bool binary,
                         const uint8_t *data, uint32_t len);

void xrtc_sctp_set_on_open(XrtcSctpSession *s, XrtcSctpOnOpenFn fn,
                           void *user);
void xrtc_sctp_set_on_ack(XrtcSctpSession *s, XrtcSctpOnAckFn fn, void *user);
void xrtc_sctp_set_on_assoc_up(XrtcSctpSession *s, XrtcSctpOnAssocFn fn,
                               void *user);
void xrtc_sctp_set_on_assoc_down(XrtcSctpSession *s, XrtcSctpOnAssocFn fn,
                                 void *user);
void xrtc_sctp_set_on_message(XrtcSctpSession *s, XrtcSctpOnMessageFn fn,
                              void *user);

#ifdef __cplusplus
}
#endif

#endif // XRTC_DATA_SCTP_SESSION_H_
