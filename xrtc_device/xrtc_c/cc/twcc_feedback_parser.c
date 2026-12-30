// twcc_feedback_parser.c — 发送侧 TWCC 反馈解析实现。
//
// 两遍扫描：第一遍只走 chunk 区，定位 recv delta 区起点；第二遍展开
// chunk 并顺序消费 delta。两遍都带长度边界检查，恶意报文（声明的
// status count 大于实际 chunk 覆盖数、delta 区不足）安全截断。

#include "cc/twcc_feedback_parser.h"

#include <stddef.h>
#include <string.h>

// ---- 报文布局（相对含公共头的 data 起点） ----
#define TWCC_HDR_LEN 4u           // RTCP 公共头
#define TWCC_BASE_SEQ_OFF 12u     // 4 头 + 4 sender SSRC + 4 media SSRC
#define TWCC_STATUS_COUNT_OFF 14u // base seq 之后
#define TWCC_REF_TIME_OFF 16u     // 24 位有符号，64ms 单位
#define TWCC_CHUNKS_OFF 20u       // ref time(3) + fb count(1) 之后

#define TWCC_RTCP_PACKET_TYPE 205u
#define TWCC_RTCP_FMT 15u

// 单个反馈报文能展开的记录数上限（防御恶意 packetStatusCount）。
// 实际还受报文长度与调用方容量约束。
#define TWCC_MAX_RECORDS 4096u

// ---- chunk 编码 ----
#define TWCC_CHUNK_TYPE_MASK 0x8000u
#define TWCC_RUNLEN_SYMBOL(chunk) (((chunk) >> 13) & 0x3u)
#define TWCC_RUNLEN_COUNT(chunk) ((chunk) & 0x1FFFu)
#define TWCC_VECTOR_SYMBOL_SIZE(chunk) (((chunk) & 0x4000u) ? 2u : 1u)
#define TWCC_VECTOR_CAPACITY(chunk) (TWCC_VECTOR_SYMBOL_SIZE(chunk) == 1u ? 14u : 7u)

// 包状态符号。
#define TWCC_SYMBOL_NOT_RECEIVED 0u
#define TWCC_SYMBOL_SMALL_DELTA 1u
#define TWCC_SYMBOL_LARGE_DELTA 2u

// recv delta 时间单位：250µs（small 为无符号 8 位，large 为有符号 16 位）。
#define TWCC_DELTA_US 250

static uint16_t read_u16be(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

// 24 位有符号大端读取（reference time 可能为负）。
static int32_t read_i24be(const uint8_t *p) {
    int32_t v = (int32_t)(((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) |
                          p[2]);
    if (v & 0x800000)
        v |= ~0xFFFFFF;
    return v;
}

static int16_t read_i16be(const uint8_t *p) {
    return (int16_t)read_u16be(p);
}

// chunk 覆盖的包数（run-length 为声明的 run 长度，vector 为槽位数）。
static uint32_t chunk_packet_count(uint16_t chunk) {
    if ((chunk & TWCC_CHUNK_TYPE_MASK) == 0u)
        return TWCC_RUNLEN_COUNT(chunk);
    return TWCC_VECTOR_CAPACITY(chunk);
}

// vector chunk 第 i 个槽位的状态符号。
static uint32_t vector_symbol_at(uint16_t chunk, uint32_t index) {
    if (TWCC_VECTOR_SYMBOL_SIZE(chunk) == 1u) {
        const uint32_t shift = 13u - index;
        return (chunk >> shift) & 0x1u;
    }
    const uint32_t shift = 14u - 2u * (index + 1u);
    return (chunk >> shift) & 0x3u;
}

uint32_t xrtc_twcc_feedback_status_count(const uint8_t *data, uint32_t len) {
    if (data == NULL || len < TWCC_CHUNKS_OFF)
        return 0;
    const uint32_t count = read_u16be(data + TWCC_STATUS_COUNT_OFF);
    return count > TWCC_MAX_RECORDS ? TWCC_MAX_RECORDS : count;
}

int64_t xrtc_twcc_feedback_reference_us(const uint8_t *data, uint32_t len) {
    if (data == NULL || len < TWCC_CHUNKS_OFF)
        return 0;
    return (int64_t)read_i24be(data + TWCC_REF_TIME_OFF) * 64000;
}

// 报文头校验与 delta 区定位（第一遍）。失败返回 false。
static bool iter_begin(const uint8_t *data, uint32_t len,
                       XrtcTwccParseIter *it) {
    if (data[1] != TWCC_RTCP_PACKET_TYPE || (data[0] & 0x1Fu) != TWCC_RTCP_FMT)
        return false;
    const uint32_t declared_count = read_u16be(data + TWCC_STATUS_COUNT_OFF);
    if (declared_count == 0u)
        return false;

    // delta 区起点必须按报文声明的原始包数扫描 chunk 区得到；
    // 不能用截断后的输出上限（TWCC_MAX_RECORDS）决定扫描长度，否则
    // 大反馈的 chunk 区扫描提前结束，delta_off 会落在 chunk 区中间。
    uint32_t remaining = declared_count;
    uint32_t off = TWCC_CHUNKS_OFF;
    while (remaining > 0u && off + 2u <= len) {
        const uint16_t chunk = read_u16be(data + off);
        const uint32_t n = chunk_packet_count(chunk);
        remaining = n >= remaining ? 0u : remaining - n;
        off += 2u;
    }
    if (remaining > 0u)
        return false; // chunk 区耗尽仍未覆盖声明包数：整体不可信

    const uint32_t status_count = declared_count > TWCC_MAX_RECORDS
                                      ? TWCC_MAX_RECORDS
                                      : declared_count;
    memset(it, 0, sizeof(*it));
    it->chunk_off = TWCC_CHUNKS_OFF;
    it->delta_off = off;
    it->delta_start = off;
    it->remaining = status_count;
    it->next_seq = read_u16be(data + TWCC_BASE_SEQ_OFF);
    it->clock_us = (int64_t)read_i24be(data + TWCC_REF_TIME_OFF) * 64000;
    it->started = true;
    return true;
}

uint32_t xrtc_twcc_feedback_parse_next(const uint8_t *data, uint32_t len,
                                       XrtcTwccParseIter *it,
                                       XrtcTwccFeedbackPacket *out,
                                       uint32_t cap) {
    if (data == NULL || len < TWCC_CHUNKS_OFF || it == NULL || out == NULL ||
        cap == 0)
        return 0;
    if (!it->started && !iter_begin(data, len, it))
        return 0;
    if (it->done)
        return 0;

    uint32_t written = 0;
    while (it->remaining > 0u && written < cap) {
        if (it->cur_count == 0u) {
            if (it->chunk_off + 2u > it->delta_start) {
                it->done = true; // chunk 区耗尽（防御）
                break;
            }
            it->chunk = read_u16be(data + it->chunk_off);
            it->chunk_off += 2u;
            uint32_t n = chunk_packet_count(it->chunk);
            if (n > it->remaining)
                n = it->remaining;
            if (n == 0u) {
                it->done = true; // 零长 run（协议异常），防御死循环
                break;
            }
            it->cur_count = n;
            it->cur_index = 0u;
        }

        const uint32_t symbol =
            (it->chunk & TWCC_CHUNK_TYPE_MASK) == 0u
                ? TWCC_RUNLEN_SYMBOL(it->chunk)
                : vector_symbol_at(it->chunk, it->cur_index);
        bool received = false;
        if (symbol == TWCC_SYMBOL_SMALL_DELTA) {
            if (it->delta_off >= len) {
                it->done = true; // delta 区不足：保留已展开前缀
                break;
            }
            it->clock_us += (int64_t)data[it->delta_off] * TWCC_DELTA_US;
            ++it->delta_off;
            received = true;
        } else if (symbol == TWCC_SYMBOL_LARGE_DELTA) {
            if (it->delta_off + 2u > len) {
                it->done = true;
                break;
            }
            it->clock_us +=
                (int64_t)read_i16be(data + it->delta_off) * TWCC_DELTA_US;
            it->delta_off += 2u;
            received = true;
        }
        // symbol 0 = not received（不占 delta）；3 = reserved，按丢失处理。

        out[written].sequence = it->next_seq;
        out[written].received = received;
        out[written].arrival_us = received ? it->clock_us : 0;
        ++written;
        ++it->next_seq;
        ++it->cur_index;
        if (it->cur_index == it->cur_count) {
            it->remaining -= it->cur_count;
            it->cur_count = 0u;
        }
    }
    if (it->remaining == 0u)
        it->done = true;
    return written;
}

uint32_t xrtc_twcc_feedback_parse(const uint8_t *data, uint32_t len,
                                  XrtcTwccFeedbackPacket *out,
                                  uint32_t capacity) {
    if (data == NULL || len < TWCC_CHUNKS_OFF)
        return 0;
    XrtcTwccParseIter it;
    memset(&it, 0, sizeof(it));
    uint32_t total = 0;
    for (;;) {
        XrtcTwccFeedbackPacket *dst =
            out != NULL && total < capacity ? out + total : NULL;
        const uint32_t space =
            out != NULL && total < capacity ? capacity - total : 1u;
        XrtcTwccFeedbackPacket scratch[1];
        const uint32_t n = xrtc_twcc_feedback_parse_next(
            data, len, &it, dst != NULL ? dst : scratch, space);
        total += n;
        if (it.done || n == 0)
            break;
    }
    return total;
}
