// rtp_packet.c — RTP wire 包解析、序列化和 RTX 重封装实现。
// 扩展字段保留字节长度，序列化时转换为 RFC 3550 要求的 32 位字数量。

#include "rtp/rtp_packet.h"

#include <stdlib.h>
#include <string.h>

#include "util/io_buffer.h"

// ---- 头部字节偏移与位域（RFC 3550 §5.1） ----

#define VERSION_SHIFT 6
#define VERSION_MASK 0x3
#define PADDING_SHIFT 5
#define PADDING_MASK 0x1
#define EXTENSION_SHIFT 4
#define EXTENSION_MASK 0x1
#define CSRC_COUNT_MASK 0xF
#define MARKER_SHIFT 7
#define MARKER_MASK 0x1
#define PAYLOAD_TYPE_MASK 0x7F
#define SEQ_NUMBER_OFFSET 2
#define TIMESTAMP_OFFSET 4
#define SSRC_OFFSET 8
#define CSRC_OFFSET 12
#define CSRC_LENGTH 4

void xrtc_rtp_packet_init(XrtcRtpPacket *pkt) {
    memset(pkt, 0, sizeof(*pkt));
    pkt->header.version = 2;
}

void xrtc_rtp_packet_deinit(XrtcRtpPacket *pkt) {
    free(pkt->raw);
    pkt->raw = NULL;
    pkt->raw_len = 0;
}

bool xrtc_rtp_packet_set(XrtcRtpPacket *pkt,
                         const XrtcRtpPacketHeader *header,
                         const uint8_t *payload, uint32_t payload_length) {
    if (header->extension && header->extension_payload == NULL) {
        return false;
    }
    pkt->header = *header;
    if (!header->extension) {
        pkt->header.extension_profile = 0;
        pkt->header.extension_payload = NULL;
        pkt->header.extension_length = 0;
    }
    pkt->payload = payload;
    pkt->payload_length = payload_length;
    return true;
}

bool xrtc_rtp_packet_parse(XrtcRtpPacket *pkt, const uint8_t *data,
                           uint32_t length) {
    if (data == NULL || length < XRTC_RTP_MIN_HEADER_LEN) {
        return false;
    }
    XrtcRtpPacketHeader hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.version = (data[0] >> VERSION_SHIFT) & VERSION_MASK;
    hdr.padding = ((data[0] >> PADDING_SHIFT) & PADDING_MASK) != 0;
    hdr.extension = ((data[0] >> EXTENSION_SHIFT) & EXTENSION_MASK) != 0;
    hdr.csrc_count = data[0] & CSRC_COUNT_MASK;
    hdr.marker = ((data[1] >> MARKER_SHIFT) & MARKER_MASK) != 0;
    hdr.payload_type = data[1] & PAYLOAD_TYPE_MASK;
    hdr.sequence_number = xrtc_read_u16be(data + SEQ_NUMBER_OFFSET);
    hdr.timestamp = xrtc_read_u32be(data + TIMESTAMP_OFFSET);
    hdr.ssrc = xrtc_read_u32be(data + SSRC_OFFSET);

    uint32_t off = CSRC_OFFSET + (uint32_t)hdr.csrc_count * CSRC_LENGTH;
    if (length < off) {
        return false;
    }
    if (hdr.csrc_count > 0) {
        // 按大端解码为主机字节序值，存到本对象持有的数组。
        for (uint8_t i = 0; i < hdr.csrc_count; ++i) {
            pkt->csrc_values[i] = xrtc_read_u32be(
                data + CSRC_OFFSET + (uint32_t)i * CSRC_LENGTH);
        }
    }

    if (hdr.extension) {
        if (length < off + 4) {
            return false;
        }
        hdr.extension_profile = xrtc_read_u16be(data + off);
        const uint16_t len_wire = xrtc_read_u16be(data + off + 2);
        off += 4;
        const uint32_t ext_len_bytes = (uint32_t)len_wire * 4u;
        if (length < off + ext_len_bytes) {
            return false;
        }
        hdr.extension_payload = data + off;
        hdr.extension_length = ext_len_bytes;
        off += ext_len_bytes;
    }

    uint32_t payload_len = length - off;
    if (hdr.padding) {
        // RFC 3550：末字节为 padding 总字节数（含自身），取值必须 ≥1 且不
        // 超过 payload 区。剥离 padding 并清除标志，保证本对象再序列化时
        // 一致性。
        if (payload_len == 0) {
            return false;
        }
        const uint8_t pad = data[length - 1];
        if (pad == 0 || pad > payload_len) {
            return false;
        }
        payload_len -= pad;
        hdr.padding = false;
    }

    pkt->header = hdr;
    if (hdr.csrc_count > 0) {
        pkt->header.csrc_array = pkt->csrc_values;
    }
    pkt->payload = data + off;
    pkt->payload_length = payload_len;
    return true;
}

uint32_t xrtc_rtp_packet_serialized_size(const XrtcRtpPacket *pkt) {
    return XRTC_RTP_MIN_HEADER_LEN +
           (uint32_t)pkt->header.csrc_count * CSRC_LENGTH +
           (pkt->header.extension ? 4 + pkt->header.extension_length : 0) +
           pkt->payload_length;
}

bool xrtc_rtp_packet_write(const XrtcRtpPacket *pkt, uint8_t *output,
                           uint32_t *out_length) {
    if (out_length == NULL) {
        return false;
    }
    const uint32_t need = xrtc_rtp_packet_serialized_size(pkt);
    if (output == NULL) {
        *out_length = need;
        return true;
    }
    if (*out_length < need) {
        return false;
    }

    uint8_t *p = output;
    uint8_t b0 = (uint8_t)((pkt->header.version << VERSION_SHIFT) |
                           pkt->header.csrc_count);
    if (pkt->header.padding) {
        b0 |= (uint8_t)(1u << PADDING_SHIFT);
    }
    if (pkt->header.extension) {
        b0 |= (uint8_t)(1u << EXTENSION_SHIFT);
    }
    *p++ = b0;

    uint8_t b1 = pkt->header.payload_type;
    if (pkt->header.marker) {
        b1 |= (uint8_t)(1u << MARKER_SHIFT);
    }
    *p++ = b1;

    xrtc_write_u16be(p, pkt->header.sequence_number);
    p += 2;
    xrtc_write_u32be(p, pkt->header.timestamp);
    p += 4;
    xrtc_write_u32be(p, pkt->header.ssrc);
    p += 4;

    for (uint8_t i = 0; i < pkt->header.csrc_count; ++i) {
        const uint32_t v = pkt->header.csrc_array != NULL
                               ? pkt->header.csrc_array[i]
                               : 0u;
        xrtc_write_u32be(p, v);
        p += 4;
    }

    if (pkt->header.extension) {
        if (pkt->header.extension_payload == NULL ||
            (pkt->header.extension_length % 4u) != 0u ||
            pkt->header.extension_length == 0u) {
            return false;
        }
        const uint32_t ext_words = pkt->header.extension_length / 4u;
        if (ext_words > 0xFFFFu) {
            return false;
        }
        xrtc_write_u16be(p, pkt->header.extension_profile);
        p += 2;
        xrtc_write_u16be(p, (uint16_t)ext_words);
        p += 2;
        memcpy(p, pkt->header.extension_payload,
               pkt->header.extension_length);
        p += pkt->header.extension_length;
    }

    if (pkt->payload != NULL && pkt->payload_length > 0) {
        memcpy(p, pkt->payload, pkt->payload_length);
        p += pkt->payload_length;
    }
    *out_length = (uint32_t)(p - output);
    return *out_length == need;
}

bool xrtc_rtp_packet_take_raw(XrtcRtpPacket *pkt, uint8_t *raw,
                              uint32_t length) {
    if (raw == NULL || length == 0) {
        return false;
    }
    free(pkt->raw);
    pkt->raw = raw;
    pkt->raw_len = length;
    return xrtc_rtp_packet_parse(pkt, raw, length);
}

bool xrtc_rtp_construct_rtx(XrtcRtpPacket *pkt,
                            const uint8_t *raw_packet, uint32_t length,
                            uint16_t new_sequence, uint8_t new_payload_type,
                            uint32_t new_ssrc,
                            uint8_t twcc_ext_id, uint16_t twcc_seq) {
    if (raw_packet == NULL || length < XRTC_RTP_MIN_HEADER_LEN) {
        return false;
    }
    if (!xrtc_rtp_packet_parse(pkt, raw_packet, length)) {
        return false;
    }

    // 1. payload 前面注入 OSN（原序号），形成 RTX 子包负载。
    const uint16_t osn = pkt->header.sequence_number;
    uint8_t new_payload[2048];
    if (pkt->payload_length + 2 > sizeof(new_payload)) {
        return false;
    }
    xrtc_write_u16be(new_payload, osn);
    if (pkt->payload_length > 0) {
        memcpy(new_payload + 2, pkt->payload, pkt->payload_length);
    }
    const uint32_t new_payload_len = pkt->payload_length + 2;

    // 2. 修改头部字段。
    pkt->header.sequence_number = new_sequence;
    pkt->header.ssrc = new_ssrc;
    pkt->header.payload_type = new_payload_type;
    pkt->header.padding = false;

    // 3. TWCC 扩展（可选）。
    uint8_t twcc_ext[4];
    if (twcc_ext_id != 0) {
        const uint32_t word = xrtc_rtp_make_twcc_payload(twcc_ext_id, twcc_seq);
        xrtc_write_u32be(twcc_ext, word);
        pkt->header.extension = true;
        pkt->header.extension_profile = XRTC_RTP_TWCC_EXT_PROFILE;
        pkt->header.extension_length = 4;
        pkt->header.extension_payload = twcc_ext;
    } else {
        pkt->header.extension = false;
        pkt->header.extension_profile = 0;
        pkt->header.extension_length = 0;
        pkt->header.extension_payload = NULL;
    }

    pkt->payload = new_payload;
    pkt->payload_length = new_payload_len;

    // 4. 序列化到自己持有的 raw 缓冲。
    uint32_t need = 0;
    if (!xrtc_rtp_packet_write(pkt, NULL, &need)) {
        return false;
    }
    uint8_t *raw = (uint8_t *)malloc(need);
    if (raw == NULL) {
        return false;
    }
    uint32_t actual = need;
    if (!xrtc_rtp_packet_write(pkt, raw, &actual) || actual != need) {
        free(raw);
        return false;
    }
    return xrtc_rtp_packet_take_raw(pkt, raw, actual);
}

uint32_t xrtc_rtp_build_abs_send_time24(uint64_t wall_clock_ms) {
    const uint64_t sec = wall_clock_ms / 1000ULL;
    const uint64_t frac = wall_clock_ms % 1000ULL;
    const uint32_t v = (uint32_t)((sec & 0x3FULL) << 18) +
                       (uint32_t)((frac << 18) / 1000ULL);
    return v & 0x00FFFFFFu;
}

void xrtc_rtp_bede_append_abs_capture_time(uint8_t *bede_buf,
                                           uint32_t *bede_len,
                                           uint8_t ext_id, uint64_t ntp64) {
    if (bede_buf == NULL || bede_len == NULL) {
        return;
    }
    uint32_t off = *bede_len;
    bede_buf[off++] = (uint8_t)(((ext_id & 0xFu) << 4) | 7u);
    xrtc_write_u64be(bede_buf + off, ntp64);
    off += 8;
    while ((off & 3u) != 0u) {
        bede_buf[off++] = 0;
    }
    *bede_len = off;
}

// 在 BEDE one-byte 扩展块中查找指定 id 且长度匹配的元素，返回其数据指针。
static const uint8_t *find_bede_element(const uint8_t *data, uint32_t length,
                                        uint8_t ext_id, uint32_t elem_len) {
    if (data == NULL || ext_id == 0 || length < XRTC_RTP_MIN_HEADER_LEN) {
        return NULL;
    }
    if (((data[0] >> EXTENSION_SHIFT) & EXTENSION_MASK) == 0) {
        return NULL;
    }
    const uint32_t cc = data[0] & CSRC_COUNT_MASK;
    const uint32_t ext_off = CSRC_OFFSET + cc * CSRC_LENGTH;
    if (length < ext_off + 4) {
        return NULL;
    }
    if (xrtc_read_u16be(data + ext_off) != XRTC_RTP_TWCC_EXT_PROFILE) {
        return NULL; // 仅支持 BEDE one-byte 格式
    }
    const uint32_t ext_bytes =
        (uint32_t)xrtc_read_u16be(data + ext_off + 2) * 4u;
    if (length < ext_off + 4 + ext_bytes) {
        return NULL;
    }
    const uint8_t *p = data + ext_off + 4;
    const uint8_t *const end = p + ext_bytes;
    while (p < end) {
        const uint8_t b = *p++;
        if (b == 0) {
            continue; // 元素 id=0 表示 1 字节补齐
        }
        const uint8_t id = (uint8_t)(b >> 4);
        const uint32_t n = (uint32_t)(b & 0xFu) + 1u;
        if (id == 15 || p + n > end) {
            break;
        }
        if (id == ext_id && n == elem_len) {
            return p;
        }
        p += n;
    }
    return NULL;
}

bool xrtc_rtp_parse_twcc_seq(const uint8_t *data, uint32_t length,
                             uint8_t ext_id, uint16_t *out_seq) {
    if (out_seq == NULL) {
        return false;
    }
    const uint8_t *elem = find_bede_element(data, length, ext_id, 2);
    if (elem == NULL) {
        return false;
    }
    *out_seq = xrtc_read_u16be(elem);
    return true;
}

bool xrtc_rtp_parse_abs_send_time24(const uint8_t *data, uint32_t length,
                                    uint8_t ext_id, uint32_t *out_abs24) {
    if (out_abs24 == NULL) {
        return false;
    }
    const uint8_t *elem = find_bede_element(data, length, ext_id, 3);
    if (elem == NULL) {
        return false;
    }
    *out_abs24 = ((uint32_t)elem[0] << 16) | ((uint32_t)elem[1] << 8) |
                 (uint32_t)elem[2];
    return true;
}
