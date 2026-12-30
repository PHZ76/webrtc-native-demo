// packet_send_record.h — 发送侧发包元数据环形记录（GCC 配对用）。
// 按 transport-wide 序号直接映射到固定容量环形缓冲，记录发送时刻与包长，
// 供 TWCC 反馈配对还原 (发送时刻, 到达时刻)。O(1) 读写、零堆分配、外部串行化。

#ifndef XRTC_CC_PACKET_SEND_RECORD_H_
#define XRTC_CC_PACKET_SEND_RECORD_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/// 容量（2 的幂）。2048 条约覆盖 800kbps 音视频 13 秒 / 10Mbps 约 2 秒，
/// 远大于 50ms 级 feedback 周期，槽位淘汰只发生在反馈长期缺失时。
#define XRTC_PACKET_SEND_RECORD_CAPACITY 2048u

#define XRTC_PROBE_ID_NONE 0u

typedef struct XrtcSentPacket {
    uint16_t sequence;    ///< transport-wide 序号
    uint16_t probe_id;
    uint32_t size_bytes;  ///< 发包字节数（RTP 包全长）
    uint64_t send_time_us;///< 发送时刻（µs 精度单调钟）
    bool is_padding;
    bool valid;           ///< 槽位占用标记
    bool reported_lost;    ///< 首次报丢后可由迟到确认纠正一次
    uint32_t loss_window;   ///< 首次报丢的反馈窗口编号
} XrtcSentPacket;

typedef struct XrtcPacketSendRecord {
    XrtcSentPacket entries[XRTC_PACKET_SEND_RECORD_CAPACITY];
    uint32_t added;   ///< 累计记录数（统计用）
    uint32_t evicted; ///< 有效条目被同槽新包覆盖的次数（反馈缺失指示）
    uint32_t misses;  ///< take 未命中次数（序号未知/已配对/已淘汰）
} XrtcPacketSendRecord;

/// @brief 初始化（清零全部槽位与统计）。
void xrtc_psr_init(XrtcPacketSendRecord *log);

/// @brief 记录一个已发出的包。同槽旧条目被覆盖（计入 evicted）。
void xrtc_psr_add(XrtcPacketSendRecord *log, uint16_t sequence,
                  uint32_t size_bytes, uint64_t send_time_us,
                  uint16_t probe_id, bool is_padding);

/// @brief 首次报丢保留窗口编号。迟到确认返回 reported_lost=true，重复报丢忽略。
bool xrtc_psr_feedback(XrtcPacketSendRecord *log, uint16_t sequence,
                       bool received, uint32_t window, XrtcSentPacket *out);

/// @brief 按序号配对取出记录（取出即清除，二次取出返回 false）。
/// @param out 命中时填入记录内容（可为 NULL，仅探测存在性）。
/// @return 是否命中。
bool xrtc_psr_take(XrtcPacketSendRecord *log, uint16_t sequence,
                   XrtcSentPacket *out);

#ifdef __cplusplus
}
#endif

#endif // XRTC_CC_PACKET_SEND_RECORD_H_
