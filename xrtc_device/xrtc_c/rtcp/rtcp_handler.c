// rtcp_handler.c — 明文 RTCP 处理实现。
//
// 复合包按 RTCP length 字段逐条推进；解析层不持有输入缓冲，所有需要异步
// 使用的信息都会转换为值类型后回调。发送方向构造明文 RTCP，再由 ICE 边界
// 统一执行 SRTCP 保护，避免在多个模块重复实现加密边界。

#include "rtcp/rtcp_handler.h"

#include <stdlib.h>
#include <string.h>

#include "util/io_buffer.h"
#include "util/log.h"
#include "util/random.h"
#include "platform/plat_time.h"

// SRTP 尾部预留空间（index + auth tag）。
#define XRTC_RTCP_SRTP_TRAILER_RESERVE 32u
// 入站 NACK 序号展开栈缓冲容量。
#define XRTC_RTCP_NACK_SEQ_CAP 128u

struct XrtcRtcpHandler {
    XrtcRtcpSendFn send_fn;
    void *send_user;
    uint32_t local_ssrc;
    XrtcRtcpNackHandlerFn nack_handler_fn;
    void *nack_handler_user;
    XrtcRtcpOnPliFn on_pli_fn;
    void *on_pli_user;
    XrtcRtcpOnNackFn on_nack_fn;
    void *on_nack_user;
    XrtcRtcpOnRrFn on_rr_fn;
    void *on_rr_user;
    XrtcRtcpOnTwccRawFn on_twcc_raw_fn;
    void *on_twcc_raw_user;
    XrtcRtcpOnSrFn on_sr_fn;
    void *on_sr_user;
};

XrtcRtcpHandler *xrtc_rtcp_handler_create(void) {
    XrtcRtcpHandler *h = (XrtcRtcpHandler *)calloc(1, sizeof(*h));
    if (h == NULL)
        return NULL;
    // PC 级本地 RTCP ssrc：接收侧 NACK/RR 的 sender_ssrc。SSRC 0 非法，兜底为 1。
    h->local_ssrc = xrtc_random_u32();
    if (h->local_ssrc == 0u)
        h->local_ssrc = 1u;
    return h;
}

void xrtc_rtcp_handler_destroy(XrtcRtcpHandler *h) {
    free(h);
}

void xrtc_rtcp_handler_set_send(XrtcRtcpHandler *h, XrtcRtcpSendFn fn,
                                void *user) {
    h->send_fn = fn;
    h->send_user = user;
}

void xrtc_rtcp_handler_set_nack_handler(XrtcRtcpHandler *h,
                                        XrtcRtcpNackHandlerFn fn,
                                        void *user) {
    h->nack_handler_fn = fn;
    h->nack_handler_user = user;
}

void xrtc_rtcp_handler_set_on_pli(XrtcRtcpHandler *h, XrtcRtcpOnPliFn fn,
                                  void *user) {
    h->on_pli_fn = fn;
    h->on_pli_user = user;
}

void xrtc_rtcp_handler_set_on_nack(XrtcRtcpHandler *h, XrtcRtcpOnNackFn fn,
                                   void *user) {
    h->on_nack_fn = fn;
    h->on_nack_user = user;
}

void xrtc_rtcp_handler_set_on_rr(XrtcRtcpHandler *h, XrtcRtcpOnRrFn fn,
                                 void *user) {
    h->on_rr_fn = fn;
    h->on_rr_user = user;
}

void xrtc_rtcp_handler_set_on_twcc_raw(XrtcRtcpHandler *h,
                                       XrtcRtcpOnTwccRawFn fn, void *user) {
    h->on_twcc_raw_fn = fn;
    h->on_twcc_raw_user = user;
}

void xrtc_rtcp_handler_set_on_sr(XrtcRtcpHandler *h, XrtcRtcpOnSrFn fn,
                                 void *user) {
    h->on_sr_fn = fn;
    h->on_sr_user = user;
}

uint32_t xrtc_rtcp_handler_local_ssrc(const XrtcRtcpHandler *h) {
    return h->local_ssrc;
}

// 明文 RTCP 经 send_fn 发出（SRTCP 加密在 ICE 边界完成）。
static bool rtcp_transmit(XrtcRtcpHandler *h, uint8_t *buf, uint32_t len) {
    if (buf == NULL || len == 0u || h->send_fn == NULL)
        return false;
    return h->send_fn(buf, len, h->send_user);
}

void xrtc_rtcp_handler_send_nack(XrtcRtcpHandler *h, uint32_t media_ssrc,
                                 const uint16_t *seqs, uint32_t count) {
    if (count == 0u)
        return;
    // 预留 SRTP 尾部空间（index + auth tag）。
    uint8_t buf[1024] = {0};
    uint32_t out_len = sizeof(buf) - XRTC_RTCP_SRTP_TRAILER_RESERVE;
    if (!xrtc_rtcp_nack_packet_create(h->local_ssrc, media_ssrc, seqs, count,
                                      buf, &out_len))
        return;
    rtcp_transmit(h, buf, out_len);
}

// 在 buf[off] 处追加 SDES CNAME 项，返回新的偏移。
static uint32_t rtcp_append_sdes_cname(uint8_t *buf, uint32_t off,
                                       uint32_t ssrc) {
    static const char kCname[] = "xrtc";
    buf[off + 0u] = 0x81u;
    buf[off + 1u] = (uint8_t)XRTC_RTCP_SOURCE_DESCRIPTION;
    xrtc_write_u32be(buf + off + 4u, ssrc);
    buf[off + 8u] = 1u;
    buf[off + 9u] = (uint8_t)(sizeof(kCname) - 1u);
    memcpy(buf + off + 10u, kCname, sizeof(kCname) - 1u);
    uint32_t sdes_len = 10u + (uint32_t)(sizeof(kCname) - 1u) + 1u;
    while ((sdes_len % 4u) != 0u)
        buf[off + sdes_len++] = 0u;
    xrtc_write_u16be(buf + off + 2u, (uint16_t)(sdes_len / 4u - 1u));
    return off + sdes_len;
}

void xrtc_rtcp_handler_send_receiver_report(
    XrtcRtcpHandler *h, const XrtcRtcpReceiverReportInfo *info) {
    if (info->media_ssrc == 0u)
        return;
    // libsrtp 会在包尾追加 index + auth tag，必须预留 SRTP 尾部空间。
    uint8_t compound[128] = {0};
    uint32_t off = rtcp_append_sdes_cname(compound, 0u, h->local_ssrc);
    compound[off + 0u] = 0x81u; // V=2, RC=1
    compound[off + 1u] = (uint8_t)XRTC_RTCP_RECEIVER_REPORT;
    xrtc_write_u16be(compound + off + 2u, 7u); // 32 bytes plaintext
    xrtc_write_u32be(compound + off + 4u, h->local_ssrc);
    xrtc_write_u32be(compound + off + 8u, info->media_ssrc);
    compound[off + 12u] = info->fraction_lost;
    const uint32_t lost24 =
        (uint32_t)info->cumulative_packets_lost & 0x00FFFFFFu;
    compound[off + 13u] = (uint8_t)((lost24 >> 16u) & 0xFFu);
    compound[off + 14u] = (uint8_t)((lost24 >> 8u) & 0xFFu);
    compound[off + 15u] = (uint8_t)(lost24 & 0xFFu);
    xrtc_write_u32be(compound + off + 16u, info->extended_highest_sequence);
    xrtc_write_u32be(compound + off + 20u, info->jitter);
    xrtc_write_u32be(compound + off + 24u, info->last_sr);
    xrtc_write_u32be(compound + off + 28u, info->delay_since_last_sr);
    rtcp_transmit(h, compound, off + 32u);
}

void xrtc_rtcp_handler_send_remb(XrtcRtcpHandler *h, uint64_t bitrate_bps,
                                 const uint32_t *media_ssrcs,
                                 uint32_t ssrc_count) {
    if (media_ssrcs == NULL || ssrc_count == 0u || bitrate_bps == 0u)
        return;
    // 预留 SRTP 尾部空间（index + auth tag）。
    uint8_t buf[256] = {0};
    uint32_t out_len = sizeof(buf) - XRTC_RTCP_SRTP_TRAILER_RESERVE;
    if (!xrtc_rtcp_remb_packet_create(h->local_ssrc, bitrate_bps, media_ssrcs,
                                      ssrc_count, buf, &out_len))
        return;
    rtcp_transmit(h, buf, out_len);
}

void xrtc_rtcp_handler_send_pli(XrtcRtcpHandler *h, uint32_t media_ssrc) {
    if (media_ssrc == 0u)
        return;
    // 预留 SRTP 尾部空间（index + auth tag）。
    uint8_t buf[64] = {0};
    uint32_t out_len = sizeof(buf) - XRTC_RTCP_SRTP_TRAILER_RESERVE;
    if (!xrtc_rtcp_pli_packet_create(h->local_ssrc, media_ssrc, buf, &out_len))
        return;
    rtcp_transmit(h, buf, out_len);
}

void xrtc_rtcp_handler_send_sender_report(
    XrtcRtcpHandler *h, const XrtcRtcpSenderReportInfo *info,
    const XrtcRtcpDlrrReport *dlrr_reports, uint32_t dlrr_count) {
    if (info->ssrc == 0u)
        return;
    uint8_t compound[512] = {0};
    uint32_t off = 0u;

    const uint64_t ntp = xrtc_rtcp_timestamp_to_ntp(xrtc_plat_time_wall_ms());
    compound[off + 0u] = 0x80u;
    compound[off + 1u] = (uint8_t)XRTC_RTCP_SENDER_REPORT;
    xrtc_write_u16be(compound + off + 2u, 6u);
    xrtc_write_u32be(compound + off + 4u, info->ssrc);
    xrtc_write_u32be(compound + off + 8u, (uint32_t)(ntp >> 32u));
    xrtc_write_u32be(compound + off + 12u, (uint32_t)ntp);
    xrtc_write_u32be(compound + off + 16u, info->rtp_timestamp);
    xrtc_write_u32be(compound + off + 20u, info->packet_count);
    xrtc_write_u32be(compound + off + 24u, info->octet_count);
    off += 28u;

    off = rtcp_append_sdes_cname(compound, off, info->ssrc);

    if (dlrr_reports != NULL && dlrr_count > 0u) {
        uint32_t out_len = (uint32_t)sizeof(compound) - off;
        if (!xrtc_rtcp_xr_dlrr_packet_create(info->ssrc, dlrr_reports,
                                             dlrr_count, compound + off,
                                             &out_len)) {
            XRTC_LOGW("rtcp: skip XR DLRR, compound buffer too small");
        } else {
            off += out_len;
        }
    }

    rtcp_transmit(h, compound, off);
}

void xrtc_rtcp_handler_handle_decrypted(XrtcRtcpHandler *h,
                                        const uint8_t *data, uint32_t len) {
    if (h == NULL || data == NULL || len < 4u)
        return;
    // 复合包按 length 字段逐条推进。
    uint32_t off = 0u;
    while (off + 4u <= len) {
        XrtcRtcpPacket pkt;
        if (!xrtc_rtcp_parse_packet(data + off, len - off, &pkt))
            break;
        // ProcessOnePacket。
        switch (pkt.header.packet_type) {
            case XRTC_RTCP_GENERIC_RTP_FEEDBACK: {
                // FMT=15: TWCC；FMT=1: NACK。
                if (pkt.header.reception_report_count == 15u) {
                    // ProcessTwccFeedback：payload 零拷贝指向 raw + 4，
                    // 回退 4 字节即含公共头的完整单包视图。
                    if (pkt.payload != NULL &&
                        pkt.payload_length >= 16u &&
                        h->on_twcc_raw_fn != NULL) {
                        XRTC_LOGD("rtcp: TWCC sender=%u base=%u",
                                  xrtc_read_u32be(pkt.payload),
                                  xrtc_read_u16be(pkt.payload + 8u));
                        h->on_twcc_raw_fn(
                            pkt.payload - XRTC_RTCP_PACKET_HEADER_LEN,
                            pkt.payload_length + XRTC_RTCP_PACKET_HEADER_LEN,
                            h->on_twcc_raw_user);
                    }
                } else if (pkt.header.reception_report_count == 1u) {
                    uint32_t s_ssrc = 0;
                    uint32_t r_ssrc = 0;
                    uint16_t seqs[XRTC_RTCP_NACK_SEQ_CAP];
                    uint32_t seq_count = 0;
                    if (xrtc_rtcp_nack_list_get(pkt.payload,
                                                pkt.payload_length,
                                                &s_ssrc, &r_ssrc,
                                                seqs, XRTC_RTCP_NACK_SEQ_CAP,
                                                &seq_count) &&
                        h->nack_handler_fn != NULL) {
                        const uint32_t resent =
                            h->nack_handler_fn(r_ssrc, seqs, seq_count,
                                               h->nack_handler_user);
                        XRTC_LOGD("rtcp: NACK media_ssrc=%u seqs=%u resent=%u",
                                  r_ssrc, seq_count, resent);
                        if (h->on_nack_fn != NULL)
                            h->on_nack_fn(r_ssrc, seq_count,
                                          h->on_nack_user);
                    }
                }
                break;
            }
            case XRTC_RTCP_PAYLOAD_SPECIFIC_FEEDBACK:
                // FMT=1: PLI（请求关键帧）。payload[0..3] = sender SSRC，
                // payload[4..7] = media SSRC。
                if (pkt.header.reception_report_count == 1u &&
                    h->on_pli_fn != NULL) {
                    uint32_t media_ssrc = 0;
                    if (pkt.payload_length >= 8u)
                        media_ssrc = xrtc_read_u32be(pkt.payload + 4u);
                    h->on_pli_fn(media_ssrc, h->on_pli_user);
                }
                break;
            case XRTC_RTCP_RECEIVER_REPORT: {
                // ProcessReceiverReport。
                const uint32_t kReportBlockLen = 24u;
                const uint32_t rc = pkt.header.reception_report_count;
                if (pkt.payload == NULL ||
                    pkt.payload_length < 4u + rc * kReportBlockLen)
                    break;
                const uint32_t sender_ssrc = xrtc_read_u32be(pkt.payload);
                const uint64_t now_ntp =
                    xrtc_rtcp_timestamp_to_ntp(xrtc_plat_time_wall_ms());
                const uint32_t mid_now =
                    (uint32_t)((now_ntp >> 16u) & 0xFFFFFFFFu);
                for (uint32_t i = 0; i < rc; ++i) {
                    const uint8_t *base = pkt.payload + 4u + i * kReportBlockLen;
                    const uint32_t source_ssrc = xrtc_read_u32be(base);
                    const uint32_t loss_word = xrtc_read_u32be(base + 4u);
                    const uint8_t fraction_lost = (uint8_t)(loss_word >> 24u);
                    int32_t packets_lost =
                        (int32_t)(loss_word & 0x00FFFFFFu);
                    if ((loss_word & 0x00800000u) != 0u)
                        packets_lost |= (int32_t)0xFF000000u;
                    const uint32_t highest_seq = xrtc_read_u32be(base + 8u);
                    const uint32_t jitter = xrtc_read_u32be(base + 12u);
                    const uint32_t lsr = xrtc_read_u32be(base + 16u);
                    const uint32_t dlsr = xrtc_read_u32be(base + 20u);
                    uint32_t rtt_ms = 0;
                    if (lsr != 0u && dlsr != 0u && mid_now - dlsr >= lsr) {
                        const uint32_t rtt_ticks = mid_now - lsr - dlsr;
                        const uint64_t ms =
                            (uint64_t)rtt_ticks * 1000ULL / 65536ULL;
                        uint64_t clamped = ms == 0u ? 1u : ms;
                        if (clamped > 30000ULL)
                            clamped = 30000ULL;
                        rtt_ms = (uint32_t)clamped;
                    }
                    XRTC_LOGD("rtcp: RR sender=%u source=%u loss=%u "
                              "highest=%u jitter=%u rtt_ms=%u",
                              sender_ssrc, source_ssrc, fraction_lost,
                              highest_seq, jitter, rtt_ms);
                    if (h->on_rr_fn != NULL) {
                        XrtcRtcpReceiverReportStats stats;
                        stats.source_ssrc = source_ssrc;
                        stats.fraction_lost = fraction_lost;
                        stats.packets_lost = packets_lost < 0
                            ? 0u : (uint32_t)packets_lost;
                        stats.highest_sequence = highest_seq;
                        stats.jitter = jitter;
                        stats.rtt_ms = rtt_ms;
                        h->on_rr_fn(&stats, h->on_rr_user);
                    }
                }
                break;
            }
            case XRTC_RTCP_FIR:
                if (pkt.payload_length >= 8u && h->on_pli_fn != NULL)
                    h->on_pli_fn(xrtc_read_u32be(pkt.payload + 4u),
                                 h->on_pli_user);
                break;
            case XRTC_RTCP_EXTENDED_REPORT:
                // ProcessExtendedReport：遍历块长度，当前无消费方，仅校验推进。
                break;
            case XRTC_RTCP_SENDER_REPORT: {
                // SR sender info（RFC 3550 §6.4.1）：sender_ssrc + 5×4 字节。
                if (pkt.payload == NULL || pkt.payload_length < 24u)
                    break;
                const uint32_t sender_ssrc = xrtc_read_u32be(pkt.payload);
                const uint64_t ntp_hi = xrtc_read_u32be(pkt.payload + 4u);
                const uint64_t ntp_lo = xrtc_read_u32be(pkt.payload + 8u);
                const uint32_t rtp_ts = xrtc_read_u32be(pkt.payload + 12u);
                const uint32_t packet_count =
                    xrtc_read_u32be(pkt.payload + 16u);
                const uint32_t octet_count =
                    xrtc_read_u32be(pkt.payload + 20u);
                const uint64_t ntp = (ntp_hi << 32) | ntp_lo;
                XRTC_LOGD("rtcp: SR sender=%u rtp_ts=%u pkts=%u octets=%u",
                          sender_ssrc, rtp_ts, packet_count, octet_count);
                if (h->on_sr_fn != NULL)
                    h->on_sr_fn(sender_ssrc, ntp, rtp_ts, packet_count,
                                octet_count, h->on_sr_user);
                break;
            }
            case XRTC_RTCP_SOURCE_DESCRIPTION:
            default:
                break;
        }
        off += pkt.payload_length + 4u;
    }
}
