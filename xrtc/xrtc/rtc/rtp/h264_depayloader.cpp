// H264Depayloader：同一帧的连续 RTP 包 → Annex-B（RFC 6184）。
//
//  - Single NALU（type 1-23）：起始码 + payload 直拷；
//  - STAP-A/B（24/25）：解 [size:2][nal] 子单元序列（STAP-B 多 2 字节 DON）；
//  - FU-A/B（28/29）：S 片用 (p[0]&0xE0)|inner_type 重建 NAL 头，逐片追加，
//    E 片拼齐输出（FU-B 首片多 2 字节 DON）；
//  - MTAP / 未识别类型：记日志丢弃。

#include "rtc/rtp/h264_depayloader.h"

#include "net/logger.h"
#include "rtc/rtp/h264_payloader.h"

namespace xrtc {

namespace {

// H.264 FU header bits（FU-A / FU-B 通用，RFC 6184 §5.8）。
constexpr std::uint8_t kFuStartBit = 0x80;
constexpr std::uint8_t kFuEndBit   = 0x40;
constexpr std::uint8_t kFuTypeMask = 0x1F;

// FU-B 头：FU indicator(1) + FU header(1) + DON(2) = 4 字节（仅首片包含 DON）。
constexpr std::uint8_t kFuBHeaderSizeWithDon = 4;
// STAP-B 头：STAP-B indicator(1) + DON(2) = 3 字节。
constexpr std::uint8_t kStapBHeaderSize = 3;

// Annex-B 起始码 4 字节。
constexpr std::uint8_t kAnnexBStartCode[4] = {0x00, 0x00, 0x00, 0x01};

}  // namespace

bool H264Depayloader::IsKeyframe(const std::uint8_t* nalu_bytes,
                                 std::uint32_t len) {
    if (nalu_bytes == nullptr || len == 0) return false;
    const std::uint8_t nal_type = nalu_bytes[0] & kFuTypeMask;
    return nal_type == 5 || nal_type == 7 || nal_type == 8;
}

bool H264Depayloader::Depayload(
        const std::vector<std::shared_ptr<RtpPacket>>& packets,
        std::vector<std::uint8_t>* out_frame,
        bool* out_is_keyframe) {
    if (out_frame == nullptr || out_is_keyframe == nullptr) return false;
    out_frame->clear();
    *out_is_keyframe = false;

    bool fua_in_progress = false;
    std::uint8_t fua_nal_header = 0;  // F | NRI | Type
    std::vector<std::uint8_t> fua_buf;

    for (const auto& pkt : packets) {
        const std::uint8_t* p = pkt->Payload();
        const std::uint32_t n = pkt->PayloadLength();
        if (p == nullptr || n == 0) continue;

        const std::uint8_t nal_type = p[0] & kFuTypeMask;
        if (nal_type == kFuAIndicator || nal_type == kFuBIndicator) {
            // FU-A / FU-B 共用拼装路径；区别仅在首片是否多 2 字节 DON。
            const bool is_fub = (nal_type == kFuBIndicator);
            if (n < kFuAHeaderSize) continue;
            const std::uint8_t fu_hdr = p[1];
            const bool s_bit = (fu_hdr & kFuStartBit) != 0;
            const bool e_bit = (fu_hdr & kFuEndBit)   != 0;
            const std::uint8_t inner_type = fu_hdr & kFuTypeMask;
            // 仅首片 FU-B 携带 DON，需要在 payload 中跳过 2 字节。
            const std::uint32_t header_skip =
                static_cast<std::uint32_t>(kFuAHeaderSize)
              + (is_fub && s_bit ? 2u : 0u);
            if (n < header_skip) continue;
            if (s_bit) {
                fua_in_progress = true;
                fua_nal_header = (p[0] & 0xE0u) | inner_type;
                fua_buf.clear();
                fua_buf.push_back(fua_nal_header);
            }
            if (fua_in_progress) {
                fua_buf.insert(fua_buf.end(), p + header_skip, p + n);
            }
            if (e_bit && fua_in_progress) {
                out_frame->insert(out_frame->end(), kAnnexBStartCode, kAnnexBStartCode + 4);
                out_frame->insert(out_frame->end(), fua_buf.begin(), fua_buf.end());
                if (IsKeyframe(fua_buf.data(),
                               static_cast<std::uint32_t>(fua_buf.size()))) {
                    *out_is_keyframe = true;
                }
                fua_in_progress = false;
                fua_buf.clear();
            }
        } else if (nal_type >= 1 && nal_type <= 23) {
            // Single NALU。
            out_frame->insert(out_frame->end(), kAnnexBStartCode, kAnnexBStartCode + 4);
            out_frame->insert(out_frame->end(), p, p + n);
            if (IsKeyframe(p, n)) {
                *out_is_keyframe = true;
            }
        } else if (nal_type == kStapAIndicator || nal_type == kStapBIndicator) {
            // STAP-A / STAP-B：后者多 2 字节 DON；子单元格式 [size:2][nal:size] 一致。
            const std::uint32_t off_init = (nal_type == kStapBIndicator)
                ? static_cast<std::uint32_t>(kStapBHeaderSize)
                : 1u;
            std::uint32_t off = off_init;
            while (off + 2 <= n) {
                const std::uint16_t sub_len = static_cast<std::uint16_t>(
                    (static_cast<std::uint32_t>(p[off]) << 8) | p[off + 1]);
                off += 2;
                if (sub_len == 0 || off + sub_len > n) break;
                out_frame->insert(out_frame->end(), kAnnexBStartCode, kAnnexBStartCode + 4);
                out_frame->insert(out_frame->end(), p + off, p + off + sub_len);
                if (IsKeyframe(p + off, sub_len)) {
                    *out_is_keyframe = true;
                }
                off += sub_len;
            }
        } else {
            // MTAP / 未识别类型一阶段不展开；保留以便排查。
            XRTC_LOGD("h264 depayload: unsupported NAL type=%u, dropped", nal_type);
        }
    }
    return !out_frame->empty();
}

}  // namespace xrtc
