// RTCP 明文处理实现。
//
// 复合包按 RTCP length 字段逐条推进；解析层不持有输入缓冲，所有需要异步使用的
// 信息都会转换为值类型后回调。发送方向构造明文 RTCP，再由 IceAgent 统一执行
// SRTCP 保护，避免在多个模块重复实现加密边界。

#include "rtc/rtcp/rtcp_handler.h"

#include <algorithm>
#include <cstring>
#include <vector>

#include "net/io_buffer.h"
#include "net/logger.h"
#include "net/random_utils.h"
#include "net/time_utils.h"
#include "rtc/rtcp/rtcp_packet.h"

namespace xrtc {

RtcpHandler::RtcpHandler() {
    // PC 级本地 RTCP ssrc：接收侧 NACK/RR 的 sender_ssrc。SSRC 0 非法，兜底为 1。
    local_ssrc_ = RandomU32();
    if (local_ssrc_ == 0) {
        local_ssrc_ = 1;
    }
}

bool RtcpHandler::Transmit(std::uint8_t* buf, std::uint32_t len) {
    if (buf == nullptr || len == 0 || !packet_send_callback_) {
        return false;
    }
    // 明文 RTCP 直接交发送通道；SRTCP 加密在 ICE 边界完成。
    return packet_send_callback_(buf, len);
}

void RtcpHandler::SendNack(std::uint32_t media_ssrc,
                           const std::uint16_t* seqs,
                           std::uint32_t count) {
    if (count == 0) {
        return;
    }
    // 预留 SRTP 尾部空间（index + auth tag）。
    std::uint8_t buf[1024] = {};
    std::uint32_t out_len = 1024 - 32;
    if (!RtcpNackPacketCreate(local_ssrc_, media_ssrc, seqs, count,
                              buf, &out_len)) {
        return;
    }
    Transmit(buf, out_len);
}

std::uint32_t RtcpHandler::AppendSdesCname(std::uint8_t* buf, std::uint32_t off,
                                           std::uint32_t ssrc) {
    static constexpr char kCname[] = "xrtc";
    buf[off + 0] = 0x81;
    buf[off + 1] = static_cast<std::uint8_t>(RtcpPacketType::kSourceDescription);
    WriteU32Be(buf + off + 4, ssrc);
    buf[off + 8] = 1;
    buf[off + 9] = static_cast<std::uint8_t>(sizeof(kCname) - 1u);
    std::memcpy(buf + off + 10, kCname, sizeof(kCname) - 1u);
    std::uint32_t sdes_len = 10u + static_cast<std::uint32_t>(sizeof(kCname) - 1u) + 1u;
    while ((sdes_len % 4u) != 0u) {
        buf[off + sdes_len++] = 0;
    }
    WriteU16Be(buf + off + 2, static_cast<std::uint16_t>(sdes_len / 4u - 1u));
    return off + sdes_len;
}

void RtcpHandler::SendReceiverReport(const RtcpReceiverReportInfo& info) {
    if (info.media_ssrc == 0) {
        return;
    }
    // libsrtp 会在包尾追加 index + auth tag，必须预留 SRTP_MAX_TRAILER_LEN。
    std::uint8_t compound[128] = {};
    std::uint32_t off = AppendSdesCname(compound, 0, local_ssrc_);
    compound[off + 0] = 0x81;  // V=2, RC=1
    compound[off + 1] = static_cast<std::uint8_t>(RtcpPacketType::kReceiverReport);
    WriteU16Be(compound + off + 2, 7);  // 32 bytes plaintext
    WriteU32Be(compound + off + 4, local_ssrc_);
    WriteU32Be(compound + off + 8, info.media_ssrc);
    compound[off + 12] = info.fraction_lost;
    const std::uint32_t lost24 =
        static_cast<std::uint32_t>(info.cumulative_packets_lost) & 0x00FFFFFFu;
    compound[off + 13] = static_cast<std::uint8_t>((lost24 >> 16u) & 0xFFu);
    compound[off + 14] = static_cast<std::uint8_t>((lost24 >> 8u) & 0xFFu);
    compound[off + 15] = static_cast<std::uint8_t>(lost24 & 0xFFu);
    WriteU32Be(compound + off + 16, info.extended_highest_sequence);
    WriteU32Be(compound + off + 20, info.jitter);
    WriteU32Be(compound + off + 24, info.last_sr);
    WriteU32Be(compound + off + 28, info.delay_since_last_sr);
    Transmit(compound, off + 32);
}

void RtcpHandler::SendRemb(std::uint64_t bitrate_bps,
                           const std::vector<std::uint32_t>& media_ssrcs) {
    if (media_ssrcs.empty() || bitrate_bps == 0) {
        return;
    }
    // 预留 SRTP 尾部空间（index + auth tag）。
    std::uint8_t buf[256] = {};
    std::uint32_t out_len = sizeof(buf) - 32;
    if (!RtcpRembPacketCreate(local_ssrc_, bitrate_bps, media_ssrcs.data(),
                              static_cast<std::uint32_t>(media_ssrcs.size()),
                              buf, &out_len)) {
        return;
    }
    Transmit(buf, out_len);
}

void RtcpHandler::SendPli(std::uint32_t media_ssrc) {
    if (media_ssrc == 0) {
        return;
    }
    // 预留 SRTP 尾部空间（index + auth tag）。
    std::uint8_t buf[64] = {};
    std::uint32_t out_len = sizeof(buf) - 32;
    if (!RtcpPliPacketCreate(local_ssrc_, media_ssrc, buf, &out_len)) {
        return;
    }
    Transmit(buf, out_len);
}

void RtcpHandler::SendSenderReport(
        const RtcpSenderReportInfo& info,
        const std::vector<RtcpDlrrReport>& dlrr_reports) {
    if (info.ssrc == 0) {
        return;
    }
    std::uint8_t compound[512] = {};
    std::uint32_t off = 0;

    const std::uint64_t ntp = ConvertTimestampToNtp(NowWallClockMs());
    compound[off + 0] = 0x80;
    compound[off + 1] = static_cast<std::uint8_t>(RtcpPacketType::kSenderReport);
    WriteU16Be(compound + off + 2, 6);
    WriteU32Be(compound + off + 4, info.ssrc);
    WriteU32Be(compound + off + 8, static_cast<std::uint32_t>(ntp >> 32u));
    WriteU32Be(compound + off + 12, static_cast<std::uint32_t>(ntp));
    WriteU32Be(compound + off + 16, info.rtp_timestamp);
    WriteU32Be(compound + off + 20, info.packet_count);
    WriteU32Be(compound + off + 24, info.octet_count);
    off += 28;

    off = AppendSdesCname(compound, off, info.ssrc);

    if (!dlrr_reports.empty()) {
        std::uint32_t out_len = static_cast<std::uint32_t>(sizeof(compound)) - off;
        if (!RtcpXrDlrrPacketCreate(info.ssrc,
                dlrr_reports.data(),
                static_cast<std::uint32_t>(dlrr_reports.size()),
                compound + off,
                &out_len)) {
            XRTC_LOGW("rtcp: skip XR DLRR, compound buffer too small");
        } else {
            off += out_len;
        }
    }

    Transmit(compound, off);
}

void RtcpHandler::HandleDecrypted(const std::uint8_t* data, std::uint32_t len) {
    if (data == nullptr || len < 4) {
        return;
    }
    ParseCompound(data, len);
}

void RtcpHandler::ParseCompound(const std::uint8_t* data, std::uint32_t len) {
    std::uint32_t off = 0;
    while (off + 4 <= len) {
        RtcpPacket pkt;
        if (!SetRtcpPacketFromBytes(data + off, len - off, &pkt)) {
            break;
        }
        ProcessOnePacket(pkt);
        off += pkt.payload_length + 4;
    }
}

void RtcpHandler::ProcessOnePacket(const RtcpPacket& pkt) {
    switch (pkt.header.packet_type) {
        case RtcpPacketType::kGenericRtpFeedback: {
            // FMT=1: NACK
            if (pkt.header.reception_report_count == 15u) {
                ProcessTwccFeedback(pkt);
            } else if (pkt.header.reception_report_count == 1u) {
                std::uint32_t s_ssrc = 0;
                std::uint32_t r_ssrc = 0;
                std::vector<std::uint16_t> seqs;
                if (RtcpNackListGet(pkt.payload, pkt.payload_length,
                                    &s_ssrc, &r_ssrc, &seqs) &&
                    nack_handler_) {
                    const std::uint32_t resent = nack_handler_(r_ssrc, seqs);
                    XRTC_LOGD("rtcp: NACK media_ssrc=%u seqs=%zu resent=%u",
                              r_ssrc, seqs.size(), resent);
                    if (on_nack_) {
                        on_nack_(r_ssrc, static_cast<std::uint32_t>(seqs.size()));
                    }
                }
            }
            break;
        }
        case RtcpPacketType::kPayloadSpecificFeedback:
            ProcessPayloadSpecificFeedback(pkt);
            break;
        case RtcpPacketType::kReceiverReport:
            ProcessReceiverReport(pkt);
            break;
        case RtcpPacketType::kFir: {
            if (pkt.payload_length >= 8 && on_pli_) {
                on_pli_(ReadU32Be(pkt.payload + 4));
            }
            break;
        }
        case RtcpPacketType::kExtendedReport:
            ProcessExtendedReport(pkt);
            break;
        case RtcpPacketType::kSenderReport:
            ProcessSenderReport(pkt);
            break;
        case RtcpPacketType::kSourceDescription:
        default:
            break;
    }
}

void RtcpHandler::ProcessPayloadSpecificFeedback(const RtcpPacket& pkt) {
    // FMT=1: PLI（请求关键帧）。payload[0..3] = sender SSRC，
    // payload[4..7] = media SSRC。
    if (pkt.header.reception_report_count != 1u || on_pli_ == nullptr) {
        return;
    }
    std::uint32_t media_ssrc = 0;
    if (pkt.payload_length >= 8) {
        media_ssrc = ReadU32Be(pkt.payload + 4);
    }
    on_pli_(media_ssrc);
}

void RtcpHandler::ProcessSenderReport(const RtcpPacket& pkt) {
    // SR sender info（RFC 3550 §6.4.1）：sender_ssrc + 5×4 字节 sender info。
    if (pkt.payload == nullptr || pkt.payload_length < 24) {
        return;
    }
    const std::uint32_t sender_ssrc   = ReadU32Be(pkt.payload);
    const std::uint64_t ntp_hi        = ReadU32Be(pkt.payload + 4);
    const std::uint64_t ntp_lo        = ReadU32Be(pkt.payload + 8);
    const std::uint32_t rtp_timestamp = ReadU32Be(pkt.payload + 12);
    const std::uint32_t packet_count  = ReadU32Be(pkt.payload + 16);
    const std::uint32_t octet_count   = ReadU32Be(pkt.payload + 20);
    const std::uint64_t ntp = (ntp_hi << 32) | ntp_lo;
    XRTC_LOGD("rtcp: SR sender=%u ntp=%llu rtp_ts=%u pkts=%u octets=%u",
              sender_ssrc, static_cast<unsigned long long>(ntp),
              rtp_timestamp, packet_count, octet_count);
    if (on_sr_) {
        on_sr_(sender_ssrc, ntp, rtp_timestamp, packet_count, octet_count);
    }
}

void RtcpHandler::ProcessReceiverReport(const RtcpPacket& pkt) {
    constexpr std::uint32_t kReportBlockLen = 24;
    const std::uint32_t rc = pkt.header.reception_report_count;
    if (pkt.payload == nullptr || pkt.payload_length < 4u + rc * kReportBlockLen) {
        return;
    }
    const std::uint32_t sender_ssrc = ReadU32Be(pkt.payload);
    const std::uint64_t now_ntp = ConvertTimestampToNtp(NowWallClockMs());
    const std::uint32_t mid_now = static_cast<std::uint32_t>((now_ntp >> 16u) & 0xFFFFFFFFu);
    for (std::uint32_t i = 0; i < rc; ++i) {
        const std::uint8_t* base = pkt.payload + 4u + i * kReportBlockLen;
        const std::uint32_t source_ssrc = ReadU32Be(base);
        const std::uint32_t loss_word = ReadU32Be(base + 4);
        const std::uint8_t fraction_lost = static_cast<std::uint8_t>(loss_word >> 24u);
        std::int32_t packets_lost = static_cast<std::int32_t>(loss_word & 0x00FFFFFFu);
        if ((loss_word & 0x00800000u) != 0) {
            packets_lost |= static_cast<std::int32_t>(0xFF000000u);
        }
        const std::uint32_t highest_seq = ReadU32Be(base + 8);
        const std::uint32_t jitter = ReadU32Be(base + 12);
        const std::uint32_t lsr = ReadU32Be(base + 16);
        const std::uint32_t dlsr = ReadU32Be(base + 20);
        std::uint32_t rtt_ms = 0;
        if (lsr != 0 && dlsr != 0 && mid_now - dlsr >= lsr) {
            const std::uint32_t rtt_ticks = mid_now - lsr - dlsr;
            const std::uint64_t ms = static_cast<std::uint64_t>(rtt_ticks) * 1000ULL / 65536ULL;
            rtt_ms = static_cast<std::uint32_t>(std::min<std::uint64_t>(ms == 0 ? 1 : ms, 30000ULL));
        }
        XRTC_LOGD("rtcp: RR sender=%u source=%u loss=%u lost=%d highest=%u jitter=%u rtt_ms=%u",
                  sender_ssrc, source_ssrc, fraction_lost, packets_lost,
                  highest_seq, jitter, rtt_ms);
        if (on_rr_) {
            RtcpReceiverReportStats stats;
            stats.source_ssrc = source_ssrc;
            stats.fraction_lost = fraction_lost;
            stats.packets_lost = packets_lost < 0
                ? 0u
                : static_cast<std::uint32_t>(packets_lost);
            stats.highest_sequence = highest_seq;
            stats.jitter = jitter;
            stats.rtt_ms = rtt_ms;
            on_rr_(stats);
        }
    }
}

void RtcpHandler::ProcessTwccFeedback(const RtcpPacket& pkt) {
    if (pkt.payload == nullptr || pkt.payload_length < 16) {
        return;
    }
    const std::uint32_t sender_ssrc = ReadU32Be(pkt.payload);
    const std::uint32_t media_ssrc = ReadU32Be(pkt.payload + 4);
    const std::uint16_t base_seq = ReadU16Be(pkt.payload + 8);
    const std::uint16_t status_count = ReadU16Be(pkt.payload + 10);
    XRTC_LOGD("rtcp: TWCC sender=%u media=%u base=%u count=%u",
              sender_ssrc, media_ssrc, base_seq, status_count);
    // 拥塞控制模块（GCC）需要完整原始报文自行解析 chunk/delta；
    // payload 零拷贝指向 raw + 4，回退 4 字节即含公共头的完整单包视图。
    if (on_twcc_raw_) {
        on_twcc_raw_(pkt.payload - kRtcpPacketHeaderLen,
                     pkt.payload_length + kRtcpPacketHeaderLen);
    }
}

void RtcpHandler::ProcessExtendedReport(const RtcpPacket& pkt) {
    if (pkt.payload == nullptr || pkt.payload_length < 8) {
        return;
    }
    std::uint32_t off = 4;
    while (off + 4 <= pkt.payload_length) {
        const std::uint32_t block_bytes =
            (static_cast<std::uint32_t>(ReadU16Be(pkt.payload + off + 2)) + 1u) * 4u;
        if (block_bytes < 4 || off + block_bytes > pkt.payload_length) {
            break;
        }
        off += block_bytes;
    }
}

}  // namespace xrtc
