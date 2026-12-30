// rtcp_packet.c — RTCP 基础包编解码实现，含 NACK PID/BLP 展开与 DLRR 时间换算。

#include "rtcp/rtcp_packet.h"

#include <stddef.h>

#include "util/io_buffer.h"

#define XRTC_RTCP_VERSION_SHIFT 6u
#define XRTC_RTCP_VERSION_MASK  0x3u
#define XRTC_RTCP_PADDING_MASK  0x20u

bool xrtc_rtcp_parse_packet(const uint8_t *raw, uint32_t raw_len,
                            XrtcRtcpPacket *out) {
    if (raw == NULL || out == NULL || raw_len < XRTC_RTCP_PACKET_HEADER_LEN)
        return false;
    const uint16_t packet_len =
        xrtc_read_u16be(raw + XRTC_RTCP_PACKET_LEN_OFFSET);
    if (((uint32_t)packet_len + 1u) * XRTC_RTCP_PACKET_LEN_WORD_SIZE > raw_len)
        return false;
    out->header.version = (raw[0] >> XRTC_RTCP_VERSION_SHIFT) &
                          XRTC_RTCP_VERSION_MASK;
    if (out->header.version != XRTC_RTCP_PACKET_VERSION_VAL)
        return false;
    out->header.reception_report_count = raw[0] & XRTC_RTCP_PACKET_RRC_BITMASK;
    out->header.packet_type = raw[XRTC_RTCP_PACKET_TYPE_OFFSET];
    uint32_t payload_len =
        (uint32_t)packet_len * XRTC_RTCP_PACKET_LEN_WORD_SIZE;
    if ((raw[0] & XRTC_RTCP_PADDING_MASK) != 0u) {
        // RFC 3550：P=1 时末字节为 padding 总字节数（含自身），length 字段
        // 已包含 padding。剥离 padding，避免被误解析为额外的反馈项。
        const uint32_t total =
            ((uint32_t)packet_len + 1u) * XRTC_RTCP_PACKET_LEN_WORD_SIZE;
        const uint8_t pad = raw[total - 1];
        if (pad == 0u || pad > payload_len)
            return false;
        payload_len -= pad;
    }
    out->payload_length = payload_len;
    out->payload = raw + XRTC_RTCP_PACKET_LEN_WORD_SIZE;
    return true;
}

bool xrtc_rtcp_nack_list_get(const uint8_t *payload, uint32_t payload_len,
                             uint32_t *sender_ssrc, uint32_t *receiver_ssrc,
                             uint16_t *out_seqs, uint32_t out_cap,
                             uint32_t *out_count) {
    if (payload == NULL || sender_ssrc == NULL || receiver_ssrc == NULL)
        return false;
    if (payload_len < XRTC_RTCP_NACK_LIST_LEN || (payload_len % 4u) != 0u)
        return false;
    if (out_count != NULL)
        *out_count = 0;
    *sender_ssrc = xrtc_read_u32be(payload);
    *receiver_ssrc = xrtc_read_u32be(payload + 4);
    for (uint32_t i = XRTC_RTCP_NACK_LIST_LEN; i + 4u <= payload_len;
         i += 4u) {
        const uint16_t pid = xrtc_read_u16be(payload + i);
        const uint16_t blp = xrtc_read_u16be(payload + i + 2u);
        if (out_seqs != NULL && *out_count < out_cap)
            out_seqs[(*out_count)++] = pid;
        for (uint32_t j = 0; j < 16u; ++j) {
            if (((blp >> j) & 1u) != 0u &&
                out_seqs != NULL && *out_count < out_cap) {
                out_seqs[(*out_count)++] = (uint16_t)(pid + j + 1u);
            }
        }
    }
    return true;
}

bool xrtc_rtcp_nack_packet_create(uint32_t sender_ssrc, uint32_t receiver_ssrc,
                                  const uint16_t *sequence_numbers,
                                  uint32_t sequence_count,
                                  uint8_t *buffer, uint32_t *out_len) {
    if (buffer == NULL || out_len == NULL ||
        sequence_numbers == NULL || sequence_count == 0u)
        return false;
    if (*out_len < XRTC_RTCP_PACKET_HEADER_LEN + XRTC_RTCP_NACK_LIST_LEN + 4u)
        return false;
    const uint32_t buffer_size = *out_len;
    uint32_t nack_item_count = 0;
    uint32_t i = 0;
    while (i < sequence_count) {
        const uint32_t item_off = XRTC_RTCP_PACKET_HEADER_LEN +
                                  XRTC_RTCP_NACK_LIST_LEN +
                                  nack_item_count * 4u;
        if (item_off + 4u > buffer_size)
            return false;
        const uint16_t pid = sequence_numbers[i];
        uint16_t blp = 0;
        uint32_t j = i + 1u;
        while (j < sequence_count) {
            const uint16_t delta =
                (uint16_t)(sequence_numbers[j] - pid);
            if (delta >= 1u && delta <= 16u) {
                blp |= (uint16_t)(1u << (delta - 1u));
                ++j;
            } else {
                break;
            }
        }
        xrtc_write_u16be(buffer + item_off, pid);
        xrtc_write_u16be(buffer + item_off + 2u, blp);
        ++nack_item_count;
        i = j;
    }

    buffer[0] = (uint8_t)((XRTC_RTCP_PACKET_VERSION_VAL << 6) | 1u); // V=2, FMT=1
    buffer[1] = (uint8_t)XRTC_RTCP_GENERIC_RTP_FEEDBACK;
    const uint32_t payload_words = 2u + nack_item_count;
    xrtc_write_u16be(buffer + 2u, (uint16_t)payload_words);

    xrtc_write_u32be(buffer + XRTC_RTCP_PACKET_HEADER_LEN, sender_ssrc);
    xrtc_write_u32be(buffer + XRTC_RTCP_PACKET_HEADER_LEN + 4u,
                     receiver_ssrc);

    *out_len = XRTC_RTCP_PACKET_HEADER_LEN + XRTC_RTCP_NACK_LIST_LEN +
               nack_item_count * 4u;
    return true;
}

bool xrtc_rtcp_remb_packet_create(uint32_t sender_ssrc, uint64_t bitrate_bps,
                                  const uint32_t *media_ssrcs,
                                  uint32_t ssrc_count,
                                  uint8_t *buffer, uint32_t *out_len) {
    if (buffer == NULL || out_len == NULL ||
        media_ssrcs == NULL || ssrc_count == 0u || bitrate_bps == 0u)
        return false;
    // payload = sender(4) + media(4) + "REMB"(4) + num(1) + exp/mantissa(3) + 4N
    const uint32_t payload_len = 16u + ssrc_count * 4u;
    if (*out_len < XRTC_RTCP_PACKET_HEADER_LEN + payload_len)
        return false;

    buffer[0] = (uint8_t)((XRTC_RTCP_PACKET_VERSION_VAL << 6) | 15u); // V=2, FMT=15
    buffer[1] = (uint8_t)XRTC_RTCP_PAYLOAD_SPECIFIC_FEEDBACK;
    xrtc_write_u16be(buffer + 2u, (uint16_t)(payload_len / 4u));

    xrtc_write_u32be(buffer + XRTC_RTCP_PACKET_HEADER_LEN, sender_ssrc);
    xrtc_write_u32be(buffer + XRTC_RTCP_PACKET_HEADER_LEN + 4u, 0u); // media source 恒 0
    buffer[XRTC_RTCP_PACKET_HEADER_LEN + 8u]  = 'R';
    buffer[XRTC_RTCP_PACKET_HEADER_LEN + 9u]  = 'E';
    buffer[XRTC_RTCP_PACKET_HEADER_LEN + 10u] = 'M';
    buffer[XRTC_RTCP_PACKET_HEADER_LEN + 11u] = 'B';
    buffer[XRTC_RTCP_PACKET_HEADER_LEN + 12u] = (uint8_t)ssrc_count;

    // 码率编码：mantissa 18bit，exp 6bit，bitrate = mantissa << exp。
    uint8_t exp = 0;
    while (exp < 63u && (bitrate_bps >> exp) > 0x3FFFFu)
        ++exp;
    const uint32_t mantissa = (uint32_t)(bitrate_bps >> exp) & 0x3FFFFu;
    buffer[XRTC_RTCP_PACKET_HEADER_LEN + 13u] =
        (uint8_t)((exp << 2) | (mantissa >> 16u));
    buffer[XRTC_RTCP_PACKET_HEADER_LEN + 14u] = (uint8_t)(mantissa >> 8u);
    buffer[XRTC_RTCP_PACKET_HEADER_LEN + 15u] = (uint8_t)mantissa;

    for (uint32_t i = 0; i < ssrc_count; ++i) {
        xrtc_write_u32be(buffer + XRTC_RTCP_PACKET_HEADER_LEN + 16u + i * 4u,
                         media_ssrcs[i]);
    }

    *out_len = XRTC_RTCP_PACKET_HEADER_LEN + payload_len;
    return true;
}

bool xrtc_rtcp_pli_packet_create(uint32_t sender_ssrc, uint32_t media_ssrc,
                                 uint8_t *buffer, uint32_t *out_len) {
    if (buffer == NULL || out_len == NULL || media_ssrc == 0u)
        return false;
    // RFC 4585 §6.3.1：PLI 为定长 PSFB 包，公共头 + sender SSRC + media
    // SSRC，无 FCI，共 12 字节，length 字段固定为 2。
    const uint32_t kPliPacketLen = 12u;
    if (*out_len < kPliPacketLen)
        return false;
    buffer[0] = (uint8_t)(XRTC_RTCP_PACKET_VERSION_VAL << 6 | 1u); // V=2, FMT=1
    buffer[1] = (uint8_t)XRTC_RTCP_PAYLOAD_SPECIFIC_FEEDBACK;      // PT=206
    xrtc_write_u16be(buffer + 2u, 2u); // length = 2（3 个 32bit 字 - 1）
    xrtc_write_u32be(buffer + 4u, sender_ssrc);
    xrtc_write_u32be(buffer + 8u, media_ssrc);
    *out_len = kPliPacketLen;
    return true;
}

bool xrtc_rtcp_xr_dlrr_packet_create(uint32_t sender_ssrc,
                                     const XrtcRtcpDlrrReport *reports,
                                     uint32_t report_count,
                                     uint8_t *buffer, uint32_t *out_len) {
    if (reports == NULL || report_count == 0u ||
        buffer == NULL || out_len == NULL)
        return false;
    const uint32_t block_bytes = 4u + report_count * 12u;
    const uint32_t packet_bytes =
        XRTC_RTCP_PACKET_HEADER_LEN + 4u + block_bytes;
    if (*out_len < packet_bytes)
        return false;

    buffer[0] = (uint8_t)(XRTC_RTCP_PACKET_VERSION_VAL << 6);
    buffer[1] = (uint8_t)XRTC_RTCP_EXTENDED_REPORT;
    xrtc_write_u16be(buffer + 2u, (uint16_t)(packet_bytes / 4u - 1u));
    xrtc_write_u32be(buffer + 4u, sender_ssrc);

    uint32_t off = 8u;
    buffer[off + 0u] = 5u; // DLRR block.
    buffer[off + 1u] = 0u;
    xrtc_write_u16be(buffer + off + 2u, (uint16_t)(report_count * 3u));
    off += 4u;

    for (uint32_t i = 0; i < report_count; ++i) {
        xrtc_write_u32be(buffer + off + 0u, reports[i].receiver_ssrc);
        xrtc_write_u32be(buffer + off + 4u, reports[i].last_rr);
        xrtc_write_u32be(buffer + off + 8u,
                         reports[i].delay_since_last_rr);
        off += 12u;
    }

    *out_len = packet_bytes;
    return true;
}

uint64_t xrtc_rtcp_timestamp_to_ntp(uint64_t time_ms) {
    const uint64_t sec = time_ms / 1000ULL;
    const uint64_t sub_ms = time_ms % 1000ULL;
    const uint64_t ntp_sec = sec + XRTC_NTP_OFFSET_SECONDS;
    // sub_ms / 1000 * NTP_TIMESCALE。
    const uint64_t ntp_frac = (sub_ms * XRTC_NTP_TIMESCALE) / 1000ULL;
    return (ntp_sec << 32) | ntp_frac;
}

uint32_t xrtc_rtcp_dlrr_from_delay_ms(uint64_t delay_ms) {
    uint32_t dlrr = (uint32_t)(delay_ms / 1000u) << 16;
    dlrr |= (uint32_t)((delay_ms % 1000u) * 65536u / 1000u);
    if (dlrr == 0u)
        dlrr = 1u; // mediasoup 兼容。
    return dlrr;
}
