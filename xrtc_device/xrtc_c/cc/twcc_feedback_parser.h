// twcc_feedback_parser.h — 发送侧 TWCC 反馈解析器。
// 依据 draft-holmer-rmcat-transport-wide-cc-extensions §3.1 解析 RTCP
// PT=205/FMT=15 报文，还原逐包序号与到达时刻（64ms 基准 + 250µs 增量）。
// 无堆分配、无全局状态，越界输入安全截断。

#ifndef XRTC_CC_TWCC_FEEDBACK_PARSER_H_
#define XRTC_CC_TWCC_FEEDBACK_PARSER_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/// @brief 单条解析出的包记录。
typedef struct XrtcTwccFeedbackPacket {
    uint16_t sequence;  ///< transport-wide 序号（回绕自然处理）
    bool received;      ///< false = not received（对端未收到）
    int64_t arrival_us; ///< received 时的到达时刻（µs，TWCC 参考时钟域）
} XrtcTwccFeedbackPacket;

/// @brief 解析一条完整 TWCC feedback 报文。
/// @param data 含 4 字节 RTCP 公共头的完整单包视图（与
/// XrtcRtcpOnTwccRawFn 的输入格式一致）。
/// @param len data 长度。
/// @param out 调用方提供的记录数组（可空，仅探测记录数）。
/// @param capacity out 数组容量；展开记录数超过容量时安全截断。
/// @return 展开的记录数（含丢失包）；报文非法/为空返回 0。
uint32_t xrtc_twcc_feedback_parse(const uint8_t *data, uint32_t len,
                                  XrtcTwccFeedbackPacket *out,
                                  uint32_t capacity);

/// @brief 从报文头读取 packet status count（含恶意值上限钳制），
/// 供调用方预估输出缓冲大小。报文过短返回 0。
uint32_t xrtc_twcc_feedback_status_count(const uint8_t *data, uint32_t len);

/// @brief 读取原始 reference time（µs，24 位有符号 ×64ms）。
/// 控制器据此做跨反馈回绕展开。
int64_t xrtc_twcc_feedback_reference_us(const uint8_t *data, uint32_t len);

/// @brief 迭代解析状态：大反馈可分批消费，避免栈上大数组。
typedef struct XrtcTwccParseIter {
    uint32_t chunk_off;   ///< 下一 chunk 的偏移
    uint32_t delta_off;   ///< 当前 delta 偏移
    uint32_t delta_start; ///< delta 区起点（第一遍定位）
    uint32_t remaining;   ///< 尚未展开的 status 数
    uint16_t next_seq;
    int64_t clock_us;
    uint16_t chunk;      ///< 当前展开中的 chunk
    uint32_t cur_index;  ///< 当前 chunk 内已展开数
    uint32_t cur_count;  ///< 当前 chunk 应展开总数（0=需取下一块）
    bool started;
    bool done; ///< 全部展开完成（或截断终止）
} XrtcTwccParseIter;

/// @brief 迭代展开反馈记录。首次调用传入 started=false 的迭代器。
/// @return 本次写入 out 的记录数；返回 0 且 it->done 为 true 表示结束。
uint32_t xrtc_twcc_feedback_parse_next(const uint8_t *data, uint32_t len,
                                       XrtcTwccParseIter *it,
                                       XrtcTwccFeedbackPacket *out,
                                       uint32_t cap);

#ifdef __cplusplus
}
#endif

#endif // XRTC_CC_TWCC_FEEDBACK_PARSER_H_
