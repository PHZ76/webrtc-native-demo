// RTCP 基础包编解码实现，包括 NACK PID/BLP 展开与 DLRR 时间换算。

#include "rtc/rtcp/rtcp_packet.h"

#include "net/io_buffer.h"

namespace xrtc {

namespace {

constexpr std::uint8_t  kVersionShiftLocal = 6;
constexpr std::uint8_t  kVersionMaskLocal  = 0x3;
constexpr std::uint8_t  kPaddingMaskLocal  = 0x20;

}  // namespace

bool SetRtcpPacketFromBytes(const std::uint8_t* raw,
                            std::uint32_t raw_len,
                            RtcpPacket* out) {
    if (raw == nullptr || out == nullptr || raw_len < kRtcpPacketHeaderLen) {
        return false;
    }
    const std::uint16_t packet_len = ReadU16Be(raw + kRtcpPacketLenOffset);
    if ((static_cast<std::uint32_t>(packet_len) + 1u) * kRtcpPacketLenWordSize >
        raw_len) {
        return false;
    }
    out->header.version =
        (raw[0] >> kVersionShiftLocal) & kVersionMaskLocal;
    if (out->header.version != kRtcpPacketVersionVal) {
        return false;
    }
    out->header.reception_report_count = raw[0] & kRtcpPacketRrcBitmask;
    out->header.packet_type =
        static_cast<RtcpPacketType>(raw[kRtcpPacketTypeOffset]);
    std::uint32_t payload_len = static_cast<std::uint32_t>(packet_len) *
                                kRtcpPacketLenWordSize;
    if ((raw[0] & kPaddingMaskLocal) != 0) {
        // RFC 3550：P=1 时末字节为 padding 总字节数（含自身），length 字段
        // 已包含 padding。剥离 padding，避免被误解析为额外的反馈项。
        const std::uint32_t total =
            (static_cast<std::uint32_t>(packet_len) + 1u) * kRtcpPacketLenWordSize;
        const std::uint8_t pad = raw[total - 1];
        if (pad == 0 || pad > payload_len) {
            return false;
        }
        payload_len -= pad;
    }
    out->payload_length = payload_len;
    out->payload        = raw + kRtcpPacketLenWordSize;
    return true;
}

bool RtcpNackListGet(const std::uint8_t* payload,
                     std::uint32_t payload_len,
                     std::uint32_t* sender_ssrc,
                     std::uint32_t* receiver_ssrc,
                     std::vector<std::uint16_t>* out_seqs) {
    if (payload == nullptr || sender_ssrc == nullptr ||
        receiver_ssrc == nullptr) {
        return false;
    }
    if (payload_len < kRtcpNackListLen || (payload_len % 4u) != 0u) {
        return false;
    }
    *sender_ssrc   = ReadU32Be(payload);
    *receiver_ssrc = ReadU32Be(payload + 4);
    for (std::uint32_t i = kRtcpNackListLen; i + 4u <= payload_len; i += 4u) {
        const std::uint16_t pid = ReadU16Be(payload + i);
        const std::uint16_t blp = ReadU16Be(payload + i + 2);
        if (out_seqs != nullptr) {
            out_seqs->push_back(pid);
        }
        for (int j = 0; j < 16; ++j) {
            if (((blp >> j) & 1u) != 0u) {
                if (out_seqs != nullptr) {
                    out_seqs->push_back(static_cast<std::uint16_t>(pid + j + 1));
                }
            }
        }
    }
    return true;
}

bool RtcpNackPacketCreate(std::uint32_t sender_ssrc,
                          std::uint32_t receiver_ssrc,
                          const std::uint16_t* sequence_numbers,
                          std::uint32_t sequence_count,
                          std::uint8_t* buffer,
                          std::uint32_t* out_len) {
    if (buffer == nullptr || out_len == nullptr ||
        sequence_numbers == nullptr || sequence_count == 0) {
        return false;
    }
    if (*out_len < kRtcpPacketHeaderLen + kRtcpNackListLen + 4u) {
        return false;
    }
    const std::uint32_t buffer_size = *out_len;
    std::uint32_t nack_item_count = 0;
    std::uint32_t i = 0;
    while (i < sequence_count) {
        const std::uint32_t item_off = kRtcpPacketHeaderLen + kRtcpNackListLen +
                                       nack_item_count * 4u;
        if (item_off + 4u > buffer_size) {
            return false;
        }
        const std::uint16_t pid = sequence_numbers[i];
        std::uint16_t blp = 0;
        std::uint32_t j = i + 1;
        while (j < sequence_count) {
            const std::uint16_t delta = static_cast<std::uint16_t>(
                sequence_numbers[j] - pid);
            if (delta >= 1 && delta <= 16) {
                blp |= static_cast<std::uint16_t>(1u << (delta - 1));
                ++j;
            } else {
                break;
            }
        }
        WriteU16Be(buffer + item_off, pid);
        WriteU16Be(buffer + item_off + 2, blp);
        ++nack_item_count;
        i = j;
    }

    buffer[0] = static_cast<std::uint8_t>(
        (kRtcpPacketVersionVal << 6) | 1u);  // V=2, FMT=1
    buffer[1] = static_cast<std::uint8_t>(RtcpPacketType::kGenericRtpFeedback);
    const std::uint32_t payload_words = 2u + nack_item_count;
    WriteU16Be(buffer + 2, static_cast<std::uint16_t>(payload_words));

    WriteU32Be(buffer + kRtcpPacketHeaderLen,     sender_ssrc);
    WriteU32Be(buffer + kRtcpPacketHeaderLen + 4, receiver_ssrc);

    *out_len = kRtcpPacketHeaderLen + kRtcpNackListLen + nack_item_count * 4u;
    return true;
}

bool RtcpRembPacketCreate(std::uint32_t sender_ssrc,
                          std::uint64_t bitrate_bps,
                          const std::uint32_t* media_ssrcs,
                          std::uint32_t ssrc_count,
                          std::uint8_t* buffer,
                          std::uint32_t* out_len) {
    if (buffer == nullptr || out_len == nullptr ||
        media_ssrcs == nullptr || ssrc_count == 0 || bitrate_bps == 0) {
        return false;
    }
    // payload = sender(4) + media(4) + "REMB"(4) + num(1) + exp/mantissa(3) + 4N
    const std::uint32_t payload_len = 16u + ssrc_count * 4u;
    if (*out_len < kRtcpPacketHeaderLen + payload_len) {
        return false;
    }

    buffer[0] = static_cast<std::uint8_t>(
        (kRtcpPacketVersionVal << 6) | 15u);  // V=2, FMT=15
    buffer[1] = static_cast<std::uint8_t>(RtcpPacketType::kPayloadSpecificFeedback);
    WriteU16Be(buffer + 2, static_cast<std::uint16_t>(payload_len / 4u));

    WriteU32Be(buffer + kRtcpPacketHeaderLen, sender_ssrc);
    WriteU32Be(buffer + kRtcpPacketHeaderLen + 4, 0);  // media source 恒 0
    buffer[kRtcpPacketHeaderLen + 8]  = 'R';
    buffer[kRtcpPacketHeaderLen + 9]  = 'E';
    buffer[kRtcpPacketHeaderLen + 10] = 'M';
    buffer[kRtcpPacketHeaderLen + 11] = 'B';
    buffer[kRtcpPacketHeaderLen + 12] = static_cast<std::uint8_t>(ssrc_count);

    // 码率编码：mantissa 18bit，exp 6bit，bitrate = mantissa << exp。
    std::uint8_t exp = 0;
    while (exp < 63u && (bitrate_bps >> exp) > 0x3FFFFu) {
        ++exp;
    }
    const std::uint32_t mantissa =
        static_cast<std::uint32_t>(bitrate_bps >> exp) & 0x3FFFFu;
    buffer[kRtcpPacketHeaderLen + 13] =
        static_cast<std::uint8_t>((exp << 2) | (mantissa >> 16u));
    buffer[kRtcpPacketHeaderLen + 14] = static_cast<std::uint8_t>(mantissa >> 8u);
    buffer[kRtcpPacketHeaderLen + 15] = static_cast<std::uint8_t>(mantissa);

    for (std::uint32_t i = 0; i < ssrc_count; ++i) {
        WriteU32Be(buffer + kRtcpPacketHeaderLen + 16u + i * 4u, media_ssrcs[i]);
    }

    *out_len = kRtcpPacketHeaderLen + payload_len;
    return true;
}

bool RtcpPliPacketCreate(std::uint32_t sender_ssrc,
                         std::uint32_t media_ssrc,
                         std::uint8_t* buffer,
                         std::uint32_t* out_len) {
    if (buffer == nullptr || out_len == nullptr || media_ssrc == 0) {
        return false;
    }
    // RFC 4585 §6.3.1：PLI 为定长 PSFB 包，公共头 + sender SSRC + media SSRC，
    // 无 FCI，共 12 字节，length 字段固定为 2。
    constexpr std::uint32_t kPliPacketLen = 12u;
    if (*out_len < kPliPacketLen) {
        return false;
    }
    buffer[0] = static_cast<std::uint8_t>(kRtcpPacketVersionVal << 6 | 1u);  // V=2, FMT=1
    buffer[1] = static_cast<std::uint8_t>(
        RtcpPacketType::kPayloadSpecificFeedback);  // PT=206
    WriteU16Be(buffer + 2, 2);                      // length = 2（3 个 32bit 字 - 1）
    WriteU32Be(buffer + 4, sender_ssrc);
    WriteU32Be(buffer + 8, media_ssrc);
    *out_len = kPliPacketLen;
    return true;
}

bool RtcpXrDlrrPacketCreate(std::uint32_t sender_ssrc,
                            const RtcpDlrrReport* reports,
                            std::uint32_t report_count,
                            std::uint8_t* buffer,
                            std::uint32_t* out_len) {
    if (reports == nullptr || report_count == 0 ||
        buffer == nullptr || out_len == nullptr) {
        return false;
    }
    const std::uint32_t block_bytes = 4u + report_count * 12u;
    const std::uint32_t packet_bytes = kRtcpPacketHeaderLen + 4u + block_bytes;
    if (*out_len < packet_bytes) {
        return false;
    }

    buffer[0] = static_cast<std::uint8_t>(kRtcpPacketVersionVal << 6);
    buffer[1] = static_cast<std::uint8_t>(RtcpPacketType::kExtendedReport);
    WriteU16Be(buffer + 2, static_cast<std::uint16_t>(packet_bytes / 4u - 1u));
    WriteU32Be(buffer + 4, sender_ssrc);

    std::uint32_t off = 8;
    buffer[off + 0] = 5;  // DLRR block.
    buffer[off + 1] = 0;
    WriteU16Be(buffer + off + 2, static_cast<std::uint16_t>(report_count * 3u));
    off += 4;

    for (std::uint32_t i = 0; i < report_count; ++i) {
        WriteU32Be(buffer + off + 0, reports[i].receiver_ssrc);
        WriteU32Be(buffer + off + 4, reports[i].last_rr);
        WriteU32Be(buffer + off + 8, reports[i].delay_since_last_rr);
        off += 12;
    }

    *out_len = packet_bytes;
    return true;
}

std::uint64_t ConvertTimestampToNtp(std::uint64_t time_ms) {
    const std::uint64_t sec    = time_ms / 1000ULL;
    const std::uint64_t sub_ms = time_ms % 1000ULL;
    const std::uint64_t ntp_sec  = sec + kNtpOffsetSeconds;
    // sub_ms / 1000 * NTP_TIMESCALE。
    const std::uint64_t ntp_frac =
        (sub_ms * kNtpTimescale) / 1000ULL;
    return (ntp_sec << 32) | ntp_frac;
}

std::uint32_t RtcpDlrrFromDelayMs(std::uint64_t delay_ms) {
    std::uint32_t dlrr = static_cast<std::uint32_t>(delay_ms / 1000u) << 16;
    dlrr |= static_cast<std::uint32_t>((delay_ms % 1000u) * 65536u / 1000u);
    if (dlrr == 0u) {
        dlrr = 1u;  // mediasoup 兼容。
    }
    return dlrr;
}

}  // namespace xrtc
