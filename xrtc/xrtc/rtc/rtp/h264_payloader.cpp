// RFC 6184 H.264 Annex-B 打包实现；大 NAL 使用 FU-A，避免单 RTP 数据报超过 MTU。

#include "rtc/rtp/h264_payloader.h"

#include <algorithm>
#include <cstring>

namespace xrtc {

namespace {

/// @brief 在 Annex-B 数据中定位下一个 NAL 单元。
/// @return start 为不含起始码的偏移、nalu_length 为 NAL 长度；未找到时返回 false。
bool GetNextNaluLength(const std::uint8_t* nalus,
                       std::uint32_t length,
                       std::uint32_t* start,
                       std::uint32_t* nalu_length) {
    if (nalus == nullptr || start == nullptr || nalu_length == nullptr) {
        return false;
    }
    std::uint32_t off = 0;
    // Annex-B 起始码：最多 4 个 0x00 + 1 个 0x01。
    while (off < 4 && off < length && nalus[off] == 0) {
        ++off;
    }
    if (off >= length || off >= 4 || off < 2 || nalus[off] != 1) {
        return false;
    }
    *start = ++off;

    const std::uint8_t* cur = nalus + off;
    bool found = false;
    std::uint32_t zero_count = 0;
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
    const std::uint32_t end = std::min<std::uint32_t>(off, length);
    *nalu_length = end - *start - (found ? zero_count : 0u);
    return true;
}

// 按 KVS createPayloadFromNalu 重写：返回 false 表示 buffer 不够 / mtu 不够。
bool CreatePayloadFromNalu(std::uint32_t mtu,
                           const std::uint8_t* nalu,
                           std::uint32_t nalu_length,
                           std::uint8_t* payload_buffer,
                           std::uint32_t buffer_capacity,
                           std::uint32_t* sub_lengths,
                           std::uint32_t sub_capacity,
                           std::uint32_t* filled_length,
                           std::uint32_t* filled_subcount) {
    *filled_length = 0;
    *filled_subcount = 0;
    if (nalu == nullptr || nalu_length == 0 || mtu <= kFuAHeaderSize) {
        return false;
    }
    const bool size_only = (payload_buffer == nullptr);
    const std::uint8_t nalu_type    = nalu[0] & 0x1F;
    const std::uint8_t nalu_ref_idc = nalu[0] & 0x60;
    std::uint8_t* p = payload_buffer;

    if (nalu_length <= mtu) {
        *filled_length = nalu_length;
        *filled_subcount = 1;
        if (!size_only) {
            if (sub_capacity < 1 || buffer_capacity < nalu_length) {
                return false;
            }
            std::memcpy(p, nalu, nalu_length);
            sub_lengths[0] = nalu_length;
        }
        return true;
    }

    // FU-A：按 (mtu - 2) 切片。
    const std::uint32_t max_payload_size = mtu - kFuAHeaderSize;
    std::uint32_t remaining = nalu_length - 1;  // 跳过原 NAL 头字节。
    const std::uint8_t* cur = nalu + 1;
    std::uint32_t total_len = 0;
    std::uint32_t total_sub = 0;

    while (remaining > 0) {
        const std::uint32_t cur_size = std::min(max_payload_size, remaining);
        ++total_sub;
        total_len += kFuAHeaderSize + cur_size;
        if (!size_only) {
            if (total_sub > sub_capacity || total_len > buffer_capacity) {
                return false;
            }
            p[0] = static_cast<std::uint8_t>(kFuAIndicator | nalu_ref_idc);
            p[1] = nalu_type;
            const bool is_first = (remaining == nalu_length - 1);
            const bool is_last  = (remaining == cur_size);
            if (is_first) {
                p[1] |= static_cast<std::uint8_t>(1u << 7);
            } else if (is_last) {
                p[1] |= static_cast<std::uint8_t>(1u << 6);
            }
            std::memcpy(p + kFuAHeaderSize, cur, cur_size);
            sub_lengths[total_sub - 1] = kFuAHeaderSize + cur_size;
            p += kFuAHeaderSize + cur_size;
        }
        cur += cur_size;
        remaining -= cur_size;
    }
    *filled_length = total_len;
    *filled_subcount = total_sub;
    return true;
}

}  // namespace

bool CreatePayloadForH264(std::uint32_t mtu,
                          const std::uint8_t* nalus,
                          std::uint32_t nalus_length,
                          std::uint8_t* payload_buffer,
                          std::uint32_t* out_payload_length,
                          std::uint32_t* out_sub_lengths,
                          std::uint32_t* out_subcount) {
    if (nalus == nullptr || out_payload_length == nullptr ||
        out_subcount == nullptr) {
        return false;
    }
    if (mtu <= kFuAHeaderSize) {
        return false;
    }
    const bool size_only = (payload_buffer == nullptr);
    const std::uint32_t buffer_capacity = size_only ? 0u : *out_payload_length;
    const std::uint32_t sub_capacity    = size_only ? 0u : *out_subcount;
    std::uint32_t total_len = 0;
    std::uint32_t total_sub = 0;
    std::uint8_t* cur_buf = payload_buffer;
    std::uint32_t* cur_sub = out_sub_lengths;
    const std::uint8_t* cur_nal = nalus;
    std::uint32_t remaining = nalus_length;

    while (remaining > 0) {
        std::uint32_t start = 0;
        std::uint32_t nalu_length = 0;
        if (!GetNextNaluLength(cur_nal, remaining, &start, &nalu_length)) {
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

        std::uint32_t one_len = 0;
        std::uint32_t one_sub = 0;
        if (size_only) {
            if (!CreatePayloadFromNalu(mtu, cur_nal, nalu_length,
                                       nullptr, 0, nullptr, 0,
                                       &one_len, &one_sub)) {
                return false;
            }
        } else {
            if (!CreatePayloadFromNalu(
                    mtu, cur_nal, nalu_length,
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
    *out_subcount       = total_sub;
    return true;
}

}  // namespace xrtc
