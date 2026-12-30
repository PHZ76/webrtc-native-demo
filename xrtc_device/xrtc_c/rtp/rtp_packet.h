// rtp_packet.h — RFC 3550 RTP 数据包解析、序列化与 RTX 重封装。
// 默认 payload 与扩展字段为非拥有视图；调用 xrtc_rtp_packet_take_raw 后
// 由本对象持有 wire 缓冲（deinit 时释放），适合重传和异步保存。

#ifndef XRTC_RTP_RTP_PACKET_H_
#define XRTC_RTP_RTP_PACKET_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/// @brief 判断首字节是否落在 RFC 5764 RTP/RTCP 多路复用区间。
static inline bool xrtc_is_rtp_or_rtcp_packet(uint8_t b0) {
    return b0 >= 128 && b0 <= 191;
}

/// @brief 判断第二字节是否为 RFC 5761 的 RTCP payload type 区间。
static inline bool xrtc_is_rtcp_payload_type(uint8_t pt_byte) {
    return pt_byte >= 192 && pt_byte <= 223;
}

// ----- 头部字节布局常量（RFC 3550 §5.1） -----
#define XRTC_RTP_MIN_HEADER_LEN 12
#define XRTC_RTP_MAX_CSRC_COUNT 15

/// @brief 在 16 位回绕空间中判断 sequence 是否比 previous 更新。
static inline bool xrtc_rtp_seq_newer(uint16_t sequence, uint16_t previous) {
    if (sequence == previous)
        return false;
    if (sequence > previous)
        return (uint16_t)(sequence - previous) < 0x8000u;
    return (uint16_t)(previous - sequence) > 0x8000u;
}

// BEDE one-byte header profile（RFC 5285）。
#define XRTC_RTP_TWCC_EXT_PROFILE 0xBEDE

// 头扩展 word：高 4 位 id；接 4 位 L；接 16 位 transport-wide seq；末 8 位零填。
static inline uint32_t xrtc_rtp_make_twcc_payload(uint8_t ext_id,
                                                  uint16_t seq) {
    return (((uint32_t)ext_id & 0xFu) << 28u) | (1u << 24u) |
           ((uint32_t)seq << 8u);
}

/// @brief RTP 固定头、CSRC 和扩展头的非拥有视图。
/// @note extension_length 以字节为单位；wire 格式以 32 位字为单位。
typedef struct XrtcRtpPacketHeader {
    uint8_t version;
    bool padding;
    bool extension;
    bool marker;
    uint8_t csrc_count;
    uint8_t payload_type;
    uint16_t sequence_number;
    uint32_t timestamp;
    uint32_t ssrc;
    const uint32_t *csrc_array;     // borrowed；主机字节序 CSRC 值
    uint16_t extension_profile;
    const uint8_t *extension_payload; // borrowed
    uint32_t extension_length;        // 字节单位
} XrtcRtpPacketHeader;

typedef struct XrtcRtpPacket {
    XrtcRtpPacketHeader header;
    // parse 将 CSRC 按主机字节序解码到此，header.csrc_array 指向它；
    // 避免把 wire 字节直接 cast 为 uint32_t*（小端反转 + 未对齐访问）。
    uint32_t csrc_values[XRTC_RTP_MAX_CSRC_COUNT];
    const uint8_t *payload; // borrowed（take_raw 后指向 raw）
    uint32_t payload_length;
    uint8_t *raw;     // owned（NULL 表示未接管）
    uint32_t raw_len;
    // NACK 重传统计。
    uint64_t resent_at_ms;
    uint8_t resent_count;
} XrtcRtpPacket;

/// @brief 清零初始化（内嵌语义；deinit 配对释放 raw）。
void xrtc_rtp_packet_init(XrtcRtpPacket *pkt);
/// @brief 释放 owned raw 缓冲（幂等）。
void xrtc_rtp_packet_deinit(XrtcRtpPacket *pkt);

/// @brief 设置非拥有的头部和载荷视图。
bool xrtc_rtp_packet_set(XrtcRtpPacket *pkt,
                         const XrtcRtpPacketHeader *header,
                         const uint8_t *payload, uint32_t payload_length);

/// @brief 从 wire 字节解析非拥有视图；调用方须保持 data 存活。
bool xrtc_rtp_packet_parse(XrtcRtpPacket *pkt, const uint8_t *data,
                           uint32_t length);

/// @brief 序列化为 wire RTP；output 为 NULL 时仅计算所需长度。
bool xrtc_rtp_packet_write(const XrtcRtpPacket *pkt, uint8_t *output,
                           uint32_t *out_length);

/// @brief 接管 wire 缓冲（所有权转移给本对象）并重新解析，
/// 使包长期持有全部数据。
bool xrtc_rtp_packet_take_raw(XrtcRtpPacket *pkt, uint8_t *raw,
                              uint32_t length);

/// @brief 序列化所需长度。
uint32_t xrtc_rtp_packet_serialized_size(const XrtcRtpPacket *pkt);

/// @brief 将原 RTP 包转换为携带 OSN 的 RTX 重传包，写入 pkt（已 init）。
/// @return false 表示参数不合法；成功后 pkt 持有独立 wire 缓冲，
/// 用 xrtc_rtp_packet_deinit 配对释放。
bool xrtc_rtp_construct_rtx(XrtcRtpPacket *pkt,
                            const uint8_t *raw_packet, uint32_t length,
                            uint16_t new_sequence, uint8_t new_payload_type,
                            uint32_t new_ssrc,
                            uint8_t twcc_ext_id, uint16_t twcc_seq);

/// @brief 将墙钟毫秒编码为 abs-send-time 24 位 RTP 扩展。
uint32_t xrtc_rtp_build_abs_send_time24(uint64_t wall_clock_ms);

/// @brief 向 BEDE 扩展块追加 8 字节 NTP abs-capture-time。
void xrtc_rtp_bede_append_abs_capture_time(uint8_t *bede_buf,
                                           uint32_t *bede_len,
                                           uint8_t ext_id, uint64_t ntp64);

/// @brief 从 wire RTP 的 BEDE one-byte 扩展块提取 2 字节 transport-wide 序号。
bool xrtc_rtp_parse_twcc_seq(const uint8_t *data, uint32_t length,
                             uint8_t ext_id, uint16_t *out_seq);

/// @brief 从 wire RTP 的 BEDE one-byte 扩展块提取 3 字节 abs-send-time。
bool xrtc_rtp_parse_abs_send_time24(const uint8_t *data, uint32_t length,
                                    uint8_t ext_id, uint32_t *out_abs24);

#ifdef __cplusplus
}
#endif

#endif // XRTC_RTP_RTP_PACKET_H_
