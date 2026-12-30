// rtcp_packet.h — RTCP 基础包零拷贝解析与构造（RFC 3550 / 4585 / 5104）。

#ifndef XRTC_RTCP_RTCP_PACKET_H_
#define XRTC_RTCP_RTCP_PACKET_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- 头部布局常量（RFC 3550 §6） ----
#define XRTC_RTCP_PACKET_LEN_OFFSET   2u
#define XRTC_RTCP_PACKET_TYPE_OFFSET  1u
#define XRTC_RTCP_PACKET_RRC_BITMASK  0x1Fu
#define XRTC_RTCP_PACKET_HEADER_LEN   4u
#define XRTC_RTCP_NACK_LIST_LEN       8u
#define XRTC_RTCP_PACKET_VERSION_VAL  2u
#define XRTC_RTCP_PACKET_LEN_WORD_SIZE 4u

// 时间戳工具相关常量。
#define XRTC_NTP_OFFSET_SECONDS 2208988800ULL
#define XRTC_NTP_TIMESCALE      4294967296ULL
#define XRTC_DLSR_TIMESCALE     65536ULL

/// @brief 本实现处理的 RTCP packet type。
typedef enum XrtcRtcpPacketType {
    XRTC_RTCP_FIR                      = 192, // RFC 5104
    XRTC_RTCP_SENDER_REPORT            = 200,
    XRTC_RTCP_RECEIVER_REPORT          = 201,
    XRTC_RTCP_SOURCE_DESCRIPTION       = 202,
    XRTC_RTCP_GENERIC_RTP_FEEDBACK     = 205, // NACK / TWCC
    XRTC_RTCP_PAYLOAD_SPECIFIC_FEEDBACK = 206, // PLI / SLI
    XRTC_RTCP_EXTENDED_REPORT          = 207, // XR (RRT / DLRR)
} XrtcRtcpPacketType;

/// @brief RTCP 公共头的主机字节序表示。
typedef struct XrtcRtcpPacketHeader {
    uint8_t version;                ///< 默认 2
    uint8_t reception_report_count; ///< RC 或 FMT
    uint8_t packet_type;            ///< XrtcRtcpPacketType
} XrtcRtcpPacketHeader;

/// @brief 一条零拷贝 RTCP 包视图；payload 由调用方持有。
typedef struct XrtcRtcpPacket {
    XrtcRtcpPacketHeader header;
    const uint8_t *payload;  ///< 零拷贝指针；指向 raw + 4
    uint32_t payload_length; ///< = RFC length 字段值 * 4（已剥离 padding）
} XrtcRtcpPacket;

/// @brief XR DLRR 报告项。
typedef struct XrtcRtcpDlrrReport {
    uint32_t receiver_ssrc;
    uint32_t last_rr;
    uint32_t delay_since_last_rr;
} XrtcRtcpDlrrReport;

/// @brief 从 wire 数据解析单条 RTCP 包的零拷贝视图。
/// @return 包头、长度和版本有效时为 true。
bool xrtc_rtcp_parse_packet(const uint8_t *raw, uint32_t raw_len,
                            XrtcRtcpPacket *out);

/// @brief 从 RTPFB NACK payload 展开 PID/BLP 丢失序号。
/// @param out_seqs 可为 NULL（仅校验）；容量不足时截断。
/// @param out_count 实际写入条数。
bool xrtc_rtcp_nack_list_get(const uint8_t *payload, uint32_t payload_len,
                             uint32_t *sender_ssrc, uint32_t *receiver_ssrc,
                             uint16_t *out_seqs, uint32_t out_cap,
                             uint32_t *out_count);

/// @brief 构造 RTPFB NACK（PT=205、FMT=1）。
/// @pre sequence_numbers 已升序且无重复。
/// @param[in,out] out_len 输入 buffer 容量，输出实际字节数。
bool xrtc_rtcp_nack_packet_create(uint32_t sender_ssrc, uint32_t receiver_ssrc,
                                  const uint16_t *sequence_numbers,
                                  uint32_t sequence_count,
                                  uint8_t *buffer, uint32_t *out_len);

/// @brief 构造 PSFB REMB（PT=206、FMT=15，draft-alvestrand-rmcat-remb）。
/// @details 接收方向发送方声明可用接收带宽（mantissa 18bit + exp 6bit）。
bool xrtc_rtcp_remb_packet_create(uint32_t sender_ssrc, uint64_t bitrate_bps,
                                  const uint32_t *media_ssrcs,
                                  uint32_t ssrc_count,
                                  uint8_t *buffer, uint32_t *out_len);

/// @brief 构造 PSFB PLI（PT=206、FMT=1，RFC 4585 §6.3.1）。
/// @details 定长 12 字节、无 FCI；请求发送方立即产出一个关键帧。
bool xrtc_rtcp_pli_packet_create(uint32_t sender_ssrc, uint32_t media_ssrc,
                                 uint8_t *buffer, uint32_t *out_len);

/// @brief 构造 Extended Report DLRR（PT=207、BT=5）。
bool xrtc_rtcp_xr_dlrr_packet_create(uint32_t sender_ssrc,
                                     const XrtcRtcpDlrrReport *reports,
                                     uint32_t report_count,
                                     uint8_t *buffer, uint32_t *out_len);

/// @brief 将 Unix 墙钟毫秒转换为 NTP64。
uint64_t xrtc_rtcp_timestamp_to_ntp(uint64_t time_ms);

/// @brief 将相对毫秒时长转换为 DLRR/DLSR 的 1/65536 秒单位。
uint32_t xrtc_rtcp_dlrr_from_delay_ms(uint64_t delay_ms);

#ifdef __cplusplus
}
#endif

#endif // XRTC_RTCP_RTCP_PACKET_H_
