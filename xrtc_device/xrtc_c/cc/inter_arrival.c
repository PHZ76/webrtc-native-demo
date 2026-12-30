// inter_arrival.c — 5ms 分组与组间差分实现。

#include "cc/inter_arrival.h"

#include <string.h>

void xrtc_inter_arrival_init(XrtcInterArrival *ia) {
    if (ia != NULL)
        memset(ia, 0, sizeof(*ia));
}

bool xrtc_inter_arrival_add(XrtcInterArrival *ia, uint64_t send_us,
                            int64_t arrival_us, XrtcInterArrivalSample *out) {
    if (ia == NULL)
        return false;
    if (!ia->group_valid) {
        ia->group_valid = true;
        ia->group_first_send_us = send_us;
        ia->group_last_send_us = send_us;
        ia->group_last_arrival_us = arrival_us;
        return false;
    }
    // 乱序反馈/迟到包（发送时刻早于已处理的最近发送时刻）：忽略该样本，
    // 不更新分组状态。否则无符号减法会下溢，产生巨大的延迟尖峰污染 D。
    if (send_us < ia->group_last_send_us)
        return false;

    if (send_us - ia->group_first_send_us <= XRTC_INTER_ARRIVAL_GROUP_US) {
        // 同组（含帧内突发）：只更新组尾，不做差分。
        ia->group_last_send_us = send_us;
        ia->group_last_arrival_us = arrival_us;
        return false;
    }

    // 本组完成：组尾代表与上一完成组差分。
    const uint64_t group_send = ia->group_last_send_us;
    const int64_t group_arrival = ia->group_last_arrival_us;
    bool produced = false;
    if (ia->prev_valid) {
        const int64_t d = (group_arrival - ia->prev_arrival_us) -
                          (int64_t)(group_send - ia->prev_send_us);
        ia->accum_delay_us += d;
        if (out != NULL) {
            out->arrival_us = group_arrival;
            out->d_us = d;
            out->accum_us = ia->accum_delay_us;
        }
        produced = true;
    }
    ia->prev_send_us = group_send;
    ia->prev_arrival_us = group_arrival;
    ia->prev_valid = true;

    // 新组从当前包开始。
    ia->group_first_send_us = send_us;
    ia->group_last_send_us = send_us;
    ia->group_last_arrival_us = arrival_us;
    return produced;
}
