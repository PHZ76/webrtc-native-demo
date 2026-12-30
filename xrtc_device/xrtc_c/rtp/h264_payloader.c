// h264_payloader.c — RFC 6184 H.264 Annex-B RTP 打包实现。
// 大 NAL 使用 FU-A 分片，避免单 RTP 数据报超过 MTU。

#include "rtp/h264_payloader.h"

#include <string.h>

/// @brief 在 Annex-B 数据中定位下一个 NAL 单元。
/// @return start 为不含起始码的偏移、nalu_length 为 NAL 长度；未找到返回 false。
static bool get_next_nalu_length(const uint8_t *nalus, uint32_t length,
                                 uint32_t *start, uint32_t *nalu_length) {
    if (nalus == NULL || start == NULL || nalu_length == NULL) {
        return false;
    }
    uint32_t off = 0;
    // Annex-B 起始码：最多 4 个 0x00 + 1 个 0x01。
    while (off < 4 && off < length && nalus[off] == 0) {
        ++off;
    }
    if (off >= length || off >= 4 || off < 2 || nalus[off] != 1) {
        return false;
    }
    *start = ++off;

    const uint8_t *cur = nalus + off;
    bool found = false;
    uint32_t zero_count = 0;
    while (off < length) {
        if (*cur == 0) {
            ++off;
            ++cur;
        } else if (*cur == 1) {
            // 至少前两个字节为 0 才构成新的起始码。
            if (off >= 2 && *(cur - 1) == 0 && *(cur - 2) == 0) {
                zero_count = (off >= 3 && *(cur - 3) == 0) ? 3u : 2u;
                found = true;
                break;
            }
            off += 3;
            cur += 3;
        } else {
            off += 3;
            cur += 3;
        }
    }
    const uint32_t end = off < length ? off : length;
    *nalu_length = end - *start - (found ? zero_count : 0u);
    return true;
}

// 将单个 NAL 单元打包为 Single NALU 或 FU-A 分片；缓冲或 MTU 不足返回 false。
static bool create_payload_from_nalu(uint32_t mtu,
                                     const uint8_t *nalu,
                                     uint32_t nalu_length,
                                     uint8_t *payload_buffer,
                                     uint32_t buffer_capacity,
                                     uint32_t *sub_lengths,
                                     uint32_t sub_capacity,
                                     uint32_t *filled_length,
                                     uint32_t *filled_subcount) {
    *filled_length = 0;
    *filled_subcount = 0;
    if (nalu == NULL || nalu_length == 0 || mtu <= XRTC_H264_FUA_HEADER_SIZE) {
        return false;
    }
    const bool size_only = (payload_buffer == NULL);
    const uint8_t nalu_type = nalu[0] & 0x1F;
    const uint8_t nalu_ref_idc = nalu[0] & 0x60;
    uint8_t *p = payload_buffer;

    if (nalu_length <= mtu) {
        *filled_length = nalu_length;
        *filled_subcount = 1;
        if (!size_only) {
            if (sub_capacity < 1 || buffer_capacity < nalu_length) {
                return false;
            }
            memcpy(p, nalu, nalu_length);
            sub_lengths[0] = nalu_length;
        }
        return true;
    }

    // FU-A：按 (mtu - 2) 切片。
    const uint32_t max_payload_size = mtu - XRTC_H264_FUA_HEADER_SIZE;
    uint32_t remaining = nalu_length - 1; // 跳过原 NAL 头字节。
    const uint8_t *cur = nalu + 1;
    uint32_t total_len = 0;
    uint32_t total_sub = 0;

    while (remaining > 0) {
        const uint32_t cur_size =
            max_payload_size < remaining ? max_payload_size : remaining;
        ++total_sub;
        total_len += XRTC_H264_FUA_HEADER_SIZE + cur_size;
        if (!size_only) {
            if (total_sub > sub_capacity || total_len > buffer_capacity) {
                return false;
            }
            p[0] = (uint8_t)(XRTC_H264_FUA_INDICATOR | nalu_ref_idc);
            p[1] = nalu_type;
            const bool is_first = (remaining == nalu_length - 1);
            const bool is_last = (remaining == cur_size);
            if (is_first) {
                p[1] |= (uint8_t)(1u << 7);
            } else if (is_last) {
                p[1] |= (uint8_t)(1u << 6);
            }
            memcpy(p + XRTC_H264_FUA_HEADER_SIZE, cur, cur_size);
            sub_lengths[total_sub - 1] =
                XRTC_H264_FUA_HEADER_SIZE + cur_size;
            p += XRTC_H264_FUA_HEADER_SIZE + cur_size;
        }
        cur += cur_size;
        remaining -= cur_size;
    }
    *filled_length = total_len;
    *filled_subcount = total_sub;
    return true;
}

bool xrtc_h264_create_payload(uint32_t mtu,
                              const uint8_t *nalus, uint32_t nalus_length,
                              uint8_t *payload_buffer,
                              uint32_t *out_payload_length,
                              uint32_t *out_sub_lengths,
                              uint32_t *out_subcount) {
    if (nalus == NULL || out_payload_length == NULL ||
        out_subcount == NULL) {
        return false;
    }
    if (mtu <= XRTC_H264_FUA_HEADER_SIZE) {
        return false;
    }
    const bool size_only = (payload_buffer == NULL);
    const uint32_t buffer_capacity = size_only ? 0u : *out_payload_length;
    const uint32_t sub_capacity = size_only ? 0u : *out_subcount;
    uint32_t total_len = 0;
    uint32_t total_sub = 0;
    uint8_t *cur_buf = payload_buffer;
    uint32_t *cur_sub = out_sub_lengths;
    const uint8_t *cur_nal = nalus;
    uint32_t remaining = nalus_length;

    while (remaining > 0) {
        uint32_t start = 0;
        uint32_t nalu_length = 0;
        if (!get_next_nalu_length(cur_nal, remaining, &start, &nalu_length)) {
            return false;
        }
        cur_nal += start;
        if (start > remaining) {
            break;
        }
        remaining -= start;
        if (nalu_length == 0) {
            break;
        }

        uint32_t one_len = 0;
        uint32_t one_sub = 0;
        if (size_only) {
            if (!create_payload_from_nalu(mtu, cur_nal, nalu_length,
                                          NULL, 0, NULL, 0,
                                          &one_len, &one_sub)) {
                return false;
            }
        } else {
            if (!create_payload_from_nalu(mtu, cur_nal, nalu_length,
                                          cur_buf, buffer_capacity - total_len,
                                          cur_sub, sub_capacity - total_sub,
                                          &one_len, &one_sub)) {
                return false;
            }
            cur_buf += one_len;
            cur_sub += one_sub;
        }
        total_len += one_len;
        total_sub += one_sub;
        if (nalu_length > remaining) {
            break;
        }
        cur_nal += nalu_length;
        remaining -= nalu_length;
    }

    *out_payload_length = total_len;
    *out_subcount = total_sub;
    return true;
}
