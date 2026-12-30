// data_channel_registry.h — RFC 8832 DataChannel 注册表与 SCTP stream ID 分配器。
//
// 自动 stream ID 奇偶由最终 DTLS 角色决定（client 偶数、server 奇数），
// 协商前创建的通道会在 SCTP 启动前重排。本模块不加锁，由 manager 在统一
// 状态锁下调用；注册表对每条通道持有一份引用，deinit 时统一归还。

#ifndef XRTC_DATA_DATA_CHANNEL_REGISTRY_H_
#define XRTC_DATA_DATA_CHANNEL_REGISTRY_H_

#include <stdbool.h>
#include <stdint.h>

#include "data/data_channel.h"

#ifdef __cplusplus
extern "C" {
#endif

/// 单端通道数上限（固定容量，嵌入式友好）。
#define XRTC_DC_MAX_CHANNELS 32

typedef struct XrtcDcRegistryOptions {
    bool ordered;
    bool negotiated;
    bool auto_id;
    bool dcep_open_sent;
} XrtcDcRegistryOptions;

typedef struct XrtcDcRegistryEntry {
    bool used;
    uint16_t sid;
    XrtcDataChannel *channel; // ref'd（注册表持有一份）
    XrtcDcRegistryOptions options;
} XrtcDcRegistryEntry;

typedef struct XrtcDcRegistry {
    XrtcDcRegistryEntry entries[XRTC_DC_MAX_CHANNELS];
    uint16_t next_id;
    bool id_initialized;
} XrtcDcRegistry;

void xrtc_dc_registry_init(XrtcDcRegistry *reg);
/// @brief 归还全部通道引用（registry deinit；通道对象由引用计数兜底）。
void xrtc_dc_registry_deinit(XrtcDcRegistry *reg);

bool xrtc_dc_registry_empty(const XrtcDcRegistry *reg);
/// @brief 按 DTLS 角色确定自动 ID 奇偶基数；可重复调用（仅首次生效）。
void xrtc_dc_registry_ensure_id_base(XrtcDcRegistry *reg,
                                     bool local_is_dtls_client);

/// @brief 分配或采用指定 SID 并注册本地通道。
/// @param id 仅 negotiated=true 时有效（两端约定的 SID）。
/// @return borrowed（注册表持有一份引用）；negotiated SID 已被占用或通道数
/// 满时返回 NULL。需要跨锁持有时调用方自行 ref。
XrtcDataChannel *xrtc_dc_registry_create_local(XrtcDcRegistry *reg,
                                               const char *label,
                                               bool ordered, bool negotiated,
                                               uint16_t id);

/// @brief 查找或创建远端 DCEP 指定 SID 的通道（created 表示新建）。
/// @return out 为 borrowed；通道数满时返回 false。
bool xrtc_dc_registry_get_or_create_remote(XrtcDcRegistry *reg, uint16_t sid,
                                           const char *label,
                                           XrtcDataChannel **out,
                                           bool *created);

/// @brief 按 SID 查找（borrowed；未注册返回 NULL）。
XrtcDataChannel *xrtc_dc_registry_find(XrtcDcRegistry *reg, uint16_t sid);

/// @brief 在 SCTP 启动前按最终 DTLS 角色重排自动 ID。
void xrtc_dc_registry_reassign_auto_ids(XrtcDcRegistry *reg,
                                        bool local_is_dtls_client);

/// @brief 遍历全部通道（统计/close/open 扫描用）；options 可修改。
typedef void (*XrtcDcRegistryIterFn)(uint16_t sid, XrtcDataChannel *dc,
                                     XrtcDcRegistryOptions *options,
                                     void *user);
void xrtc_dc_registry_for_each(XrtcDcRegistry *reg, XrtcDcRegistryIterFn fn,
                               void *user);

/// @brief DCEP OPEN 发送失败时复位标记，等待下次 open 扫描重试。
void xrtc_dc_registry_clear_dcep_open_sent(XrtcDcRegistry *reg, uint16_t sid);

#ifdef __cplusplus
}
#endif

#endif // XRTC_DATA_DATA_CHANNEL_REGISTRY_H_
