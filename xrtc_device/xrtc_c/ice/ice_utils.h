// ice_utils.h — ICE 候选优先级、foundation、凭据与 STUN URL 辅助函数。
//
// 字符串结果均写入调用方提供的缓冲区，容量不足时返回 false。

#ifndef XRTC_ICE_ICE_UTILS_H_
#define XRTC_ICE_ICE_UTILS_H_

#include <stdbool.h>
#include <stdint.h>

#include "ice/ice_types.h"
#include "platform/plat_socket.h"

#ifdef __cplusplus
extern "C" {
#endif

#define XRTC_ICE_TYPE_PREF_HOST 126
#define XRTC_ICE_TYPE_PREF_PRFLX 110
#define XRTC_ICE_TYPE_PREF_SRFLX 100
#define XRTC_ICE_LOCAL_PREFERENCE 65535

/// @brief 按 RFC 5245 计算候选优先级。
uint32_t xrtc_ice_compute_priority(XrtcIceCandidateType type,
                                   uint16_t local_pref, uint8_t component);

/// @brief 按 RFC 5245 Appendix B.5 计算候选对优先级。
uint64_t xrtc_ice_compute_pair_priority(uint32_t controlling_priority,
                                        uint32_t controlled_priority);

/// @brief 为本地候选生成 foundation 文本（djb2 哈希十进制，写入 out）。
/// @return false 表示 out_cap 不足。
bool xrtc_ice_compute_foundation(char *out, uint32_t out_cap,
                                 XrtcIceCandidateType type,
                                 const XrtcSocketAddress *base_addr);

/// @brief 生成字母数字 ICE ufrag（默认 8）/密码（默认 24）写入 out；
/// length < 4/22 时按 4/22 补齐。out_cap 需 >= length + 1。
bool xrtc_ice_generate_ufrag(char *out, uint32_t out_cap, uint32_t length);
bool xrtc_ice_generate_pwd(char *out, uint32_t out_cap, uint32_t length);

/// @brief 返回 candidate SDP 中 typ 字段使用的类型名称（静态字符串）。
const char *xrtc_ice_candidate_type_name(XrtcIceCandidateType type);

/// @brief 生成 STUN connectivity check 的 USERNAME 属性值
/// （remote_ufrag:local_ufrag）写入 out。
bool xrtc_ice_compute_combined_username(char *out, uint32_t out_cap,
                                        const char *remote_ufrag,
                                        const char *local_ufrag);

/// @brief 拆分 stun:host[:port] URL，默认端口 3478。
/// @note 支持 [IPv6]:port；此函数不执行 DNS 解析。
/// @param[out] out_host 主机文本缓冲；@param[out] out_port 端口。
bool xrtc_ice_parse_stun_url(const char *url, char *out_host,
                             uint32_t out_host_cap, uint16_t *out_port);

#ifdef __cplusplus
}
#endif

#endif // XRTC_ICE_ICE_UTILS_H_
