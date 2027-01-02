// RTP wire 包解析、序列化和 RTX 重封装实现；扩展字段保留字节长度，序列化时
// 才转换为 RFC 3550 要求的 32 位字数量。

#include "rtc/rtp/rtp_packet.h"

#include <cstring>

#include "net/io_buffer.h"
#include "net/logger.h"
#include "net/time_utils.h"

namespace xrtc {

bool RtpPacket::Set(const RtpPacketHeader& header,
                    const std::uint8_t* payload,
                    std::uint32_t payload_length) {
    if (header.extension && header.extension_payload == nullptr) {
        return false;
    }
    header_ = header;
    if (!header.extension) {
        header_.extension_profile = 0;
        header_.extension_payload = nullptr;
        header_.extension_length = 0;
    }
    payload_ = payload;
    payload_length_ = payload_length;
    return true;
}

bool RtpPacket::ParseFromBytes(const std::uint8_t* data, std::uint32_t length) {
    if (data == nullptr || length < kMinRtpHeaderLen) {
        return false;
    }
    RtpPacketHeader hdr;
    hdr.version       = (data[0] >> kVersionShift) & kVersionMask;
    hdr.padding       = ((data[0] >> kPaddingShift) & kPaddingMask) != 0;
    hdr.extension     = ((data[0] >> kExtensionShift) & kExtensionMask) != 0;
    hdr.csrc_count    = data[0] & kCsrcCountMask;
    hdr.marker        = ((data[1] >> kMarkerShift) & kMarkerMask) != 0;
    hdr.payload_type  = data[1] & kPayloadTypeMask;
    hdr.sequence_number = ReadU16Be(data + kSeqNumberOffset);
    hdr.timestamp     = ReadU32Be(data + kTimestampOffset);
    hdr.ssrc          = ReadU32Be(data + kSsrcOffset);

    std::uint32_t off = kCsrcOffset
                      + static_cast<std::uint32_t>(hdr.csrc_count) * kCsrcLength;
    if (length < off) {
        return false;
    }
    if (hdr.csrc_count > 0) {
        // 按大端解码为主机字节序值，存到本对象持有的数组。
        for (std::uint8_t i = 0; i < hdr.csrc_count; ++i) {
            csrc_values_[i] = ReadU32Be(
                data + kCsrcOffset + static_cast<std::uint32_t>(i) * kCsrcLength);
        }
    }

    if (hdr.extension) {
        if (length < off + 4) {
            return false;
        }
        hdr.extension_profile = ReadU16Be(data + off);
        const std::uint16_t len_wire = ReadU16Be(data + off + 2);
        off += 4;
        const std::uint32_t ext_len_bytes =
            static_cast<std::uint32_t>(len_wire) * 4u;
        if (length < off + ext_len_bytes) {
            return false;
        }
        hdr.extension_payload = data + off;
        hdr.extension_length  = ext_len_bytes;
        off += ext_len_bytes;
    }

    std::uint32_t payload_len = length - off;
    if (hdr.padding) {
        // RFC 3550：末字节为 padding 总字节数（含自身），取值必须 ≥1 且不超过
        // payload 区。剥离 padding 并清除标志，保证本对象再序列化时一致性。
        if (payload_len == 0) {
            return false;
        }
        const std::uint8_t pad = data[length - 1];
        if (pad == 0 || pad > payload_len) {
            return false;
        }
        payload_len -= pad;
        hdr.padding = false;
    }

    header_         = hdr;
    if (hdr.csrc_count > 0) {
        header_.csrc_array = csrc_values_.data();
    }
    payload_        = data + off;
    payload_length_ = payload_len;
    return true;
}

bool RtpPacket::WriteToBytes(std::uint8_t* output,
                             std::uint32_t* out_length) const {
    if (out_length == nullptr) {
        return false;
    }
    const std::uint32_t need = SerializedSize();
    if (output == nullptr) {
        *out_length = need;
        return true;
    }
    if (*out_length < need) {
        return false;
    }

    std::uint8_t* p = output;
    std::uint8_t b0 = static_cast<std::uint8_t>(
        (header_.version << kVersionShift) | header_.csrc_count);
    if (header_.padding) {
        b0 |= static_cast<std::uint8_t>(1u << kPaddingShift);
    }
    if (header_.extension) {
        b0 |= static_cast<std::uint8_t>(1u << kExtensionShift);
    }
    *p++ = b0;

    std::uint8_t b1 = header_.payload_type;
    if (header_.marker) {
        b1 |= static_cast<std::uint8_t>(1u << kMarkerShift);
    }
    *p++ = b1;

    WriteU16Be(p, header_.sequence_number); p += 2;
    WriteU32Be(p, header_.timestamp);       p += 4;
    WriteU32Be(p, header_.ssrc);            p += 4;

    for (std::uint8_t i = 0; i < header_.csrc_count; ++i) {
        const std::uint32_t v = header_.csrc_array != nullptr
            ? header_.csrc_array[i] : 0u;
        WriteU32Be(p, v);
        p += 4;
    }

    if (header_.extension) {
        if (header_.extension_payload == nullptr ||
            (header_.extension_length % 4u) != 0u ||
            header_.extension_length == 0u) {
            return false;
        }
        const std::uint32_t ext_words = header_.extension_length / 4u;
        if (ext_words > 0xFFFFu) {
            return false;
        }
        WriteU16Be(p, header_.extension_profile); p += 2;
        WriteU16Be(p, static_cast<std::uint16_t>(ext_words)); p += 2;
        std::memcpy(p, header_.extension_payload, header_.extension_length);
        p += header_.extension_length;
    }

    if (payload_ != nullptr && payload_length_ > 0) {
        std::memcpy(p, payload_, payload_length_);
        p += payload_length_;
    }
    *out_length = static_cast<std::uint32_t>(p - output);
    return *out_length == need;
}

bool RtpPacket::TakeRawPacket(std::vector<std::uint8_t> raw) {
    raw_packet_ = std::move(raw);
    if (raw_packet_.empty()) {
        return false;
    }
    return ParseFromBytes(raw_packet_.data(),
                          static_cast<std::uint32_t>(raw_packet_.size()));
}

std::unique_ptr<RtpPacket> ConstructRetransmitRtpPacketFromBytes(
        const std::uint8_t* raw_packet,
        std::uint32_t length,
        std::uint16_t new_sequence,
        std::uint8_t  new_payload_type,
        std::uint32_t new_ssrc,
        std::uint8_t  twcc_ext_id,
        std::uint16_t twcc_seq) {
    if (raw_packet == nullptr || length < kMinRtpHeaderLen) {
        return nullptr;
    }
    auto pkt = std::make_unique<RtpPacket>();
    if (!pkt->ParseFromBytes(raw_packet, length)) {
        return nullptr;
    }

    // 1. payload 前面注入 OSN（原序号），形成 RTX 子包负载。
    const std::uint16_t osn = pkt->Header().sequence_number;
    std::vector<std::uint8_t> new_payload;
    new_payload.resize(pkt->PayloadLength() + 2);
    WriteU16Be(new_payload.data(), osn);
    if (pkt->PayloadLength() > 0) {
        std::memcpy(new_payload.data() + 2, pkt->Payload(),
                    pkt->PayloadLength());
    }

    // 2. 修改头部字段。
    auto& hdr = pkt->MutableHeader();
    hdr.sequence_number = new_sequence;
    hdr.ssrc            = new_ssrc;
    hdr.payload_type    = new_payload_type;
    hdr.padding         = false;

    // 3. TWCC 扩展（可选）。
    std::vector<std::uint8_t> twcc_ext;
    if (twcc_ext_id != 0) {
        twcc_ext.resize(4);
        const std::uint32_t word = MakeTwccPayload(twcc_ext_id, twcc_seq);
        WriteU32Be(twcc_ext.data(), word);
        hdr.extension         = true;
        hdr.extension_profile = kTwccExtProfile;
        hdr.extension_length  = 4;
        hdr.extension_payload = twcc_ext.data();
    } else {
        hdr.extension         = false;
        hdr.extension_profile = 0;
        hdr.extension_length  = 0;
        hdr.extension_payload = nullptr;
    }

    pkt->SetPayload(new_payload.data(),
                    static_cast<std::uint32_t>(new_payload.size()));

    // 4. 序列化到自己持有的 raw 缓冲。
    std::uint32_t need = 0;
    if (!pkt->WriteToBytes(nullptr, &need)) {
        return nullptr;
    }
    std::vector<std::uint8_t> raw(need);
    std::uint32_t actual = need;
    if (!pkt->WriteToBytes(raw.data(), &actual) || actual != need) {
        return nullptr;
    }
    if (!pkt->TakeRawPacket(std::move(raw))) {
        return nullptr;
    }
    return pkt;
}

std::uint32_t RtpBuildAbsSendTime24FromMs(std::uint64_t wall_clock_ms) {
    return BuildAbsSendTime24FromMs(wall_clock_ms);
}

void RtpBedeAppendAbsCaptureTime(std::uint8_t* bede_buf,
                                 std::uint32_t* bede_len,
                                 std::uint8_t ext_id,
                                 std::uint64_t ntp64) {
    if (bede_buf == nullptr || bede_len == nullptr) {
        return;
    }
    std::uint32_t off = *bede_len;
    bede_buf[off++] = static_cast<std::uint8_t>(((ext_id & 0xFu) << 4) | 7u);
    WriteU64Be(bede_buf + off, ntp64);
    off += 8;
    while ((off & 3u) != 0u) {
        bede_buf[off++] = 0;
    }
    *bede_len = off;
}

namespace {

// 在 BEDE one-byte 扩展块中查找指定 id 且长度匹配的元素，返回其数据指针。
const std::uint8_t* FindBedeElement(const std::uint8_t* data,
                                    std::uint32_t length,
                                    std::uint8_t ext_id,
                                    std::uint32_t elem_len) {
    if (data == nullptr || ext_id == 0 || length < kMinRtpHeaderLen) {
        return nullptr;
    }
    if (((data[0] >> kExtensionShift) & kExtensionMask) == 0) {
        return nullptr;
    }
    const std::uint32_t cc = data[0] & kCsrcCountMask;
    const std::uint32_t ext_off = kCsrcOffset + cc * kCsrcLength;
    if (length < ext_off + 4) {
        return nullptr;
    }
    if (ReadU16Be(data + ext_off) != kTwccExtProfile) {
        return nullptr;  // 仅支持 BEDE one-byte 格式
    }
    const std::uint32_t ext_bytes =
        static_cast<std::uint32_t>(ReadU16Be(data + ext_off + 2)) * 4u;
    if (length < ext_off + 4 + ext_bytes) {
        return nullptr;
    }
    const std::uint8_t* p = data + ext_off + 4;
    const std::uint8_t* const end = p + ext_bytes;
    while (p < end) {
        const std::uint8_t b = *p++;
        if (b == 0) {
            continue;  // 元素 id=0 表示 1 字节补齐
        }
        const std::uint8_t id = static_cast<std::uint8_t>(b >> 4);
        const std::uint32_t n = (b & 0xFu) + 1u;
        if (id == 15 || p + n > end) {
            break;
        }
        if (id == ext_id && n == elem_len) {
            return p;
        }
        p += n;
    }
    return nullptr;
}

}  // namespace

bool RtpParseTransportWideSeq(const std::uint8_t* data,
                              std::uint32_t length,
                              std::uint8_t ext_id,
                              std::uint16_t* out_seq) {
    if (out_seq == nullptr) {
        return false;
    }
    const std::uint8_t* elem = FindBedeElement(data, length, ext_id, 2);
    if (elem == nullptr) {
        return false;
    }
    *out_seq = ReadU16Be(elem);
    return true;
}

bool RtpParseAbsSendTime24(const std::uint8_t* data,
                           std::uint32_t length,
                           std::uint8_t ext_id,
                           std::uint32_t* out_abs24) {
    if (out_abs24 == nullptr) {
        return false;
    }
    const std::uint8_t* elem = FindBedeElement(data, length, ext_id, 3);
    if (elem == nullptr) {
        return false;
    }
    *out_abs24 = (static_cast<std::uint32_t>(elem[0]) << 16) |
                 (static_cast<std::uint32_t>(elem[1]) << 8) |
                  static_cast<std::uint32_t>(elem[2]);
    return true;
}

}  // namespace xrtc
