// ice_types.h — ICE 候选数据类型。
//
// 纯数据类型头，不含第三方依赖。foundation 以固定容量内嵌存储（无堆分配）。

#ifndef XRTC_ICE_ICE_TYPES_H_
#define XRTC_ICE_ICE_TYPES_H_

#include <stdint.h>

#include "platform/plat_socket.h"

#ifdef __cplusplus
extern "C" {
#endif

/// @brief ICE 候选类型；当前不支持 relay。
typedef enum XrtcIceCandidateType {
    XRTC_ICE_CANDIDATE_HOST = 0,
    XRTC_ICE_CANDIDATE_SRFLX = 1,
    XRTC_ICE_CANDIDATE_PRFLX = 2,
} XrtcIceCandidateType;

/// @brief foundation 文本的固定容量（djb2 十进制哈希最长 10 位 + NUL）。
#define XRTC_ICE_FOUNDATION_LEN 16

/// @brief 本地或远端 ICE 候选。
typedef struct XrtcIceCandidateInfo {
    XrtcIceCandidateType type;
    char foundation[XRTC_ICE_FOUNDATION_LEN];
    uint32_t priority;
    XrtcSocketAddress address;
    uint8_t component;
    /// ICE 代际标记（当前固定为 0）。
    uint32_t generation;
} XrtcIceCandidateInfo;

#ifdef __cplusplus
}
#endif

#endif // XRTC_ICE_ICE_TYPES_H_
