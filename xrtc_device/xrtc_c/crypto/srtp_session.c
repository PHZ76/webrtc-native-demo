// srtp_session.c — libsrtp 收发会话实现。
// 同一会话的保护和解保护由互斥锁串行化以维护 replay 状态。

#include "crypto/srtp_session.h"

#include <string.h>

#include "util/log.h"

void xrtc_srtp_deinit(XrtcSrtpSession *s) {
    if (s == NULL)
        return;
    if (s->transmit != NULL) {
        srtp_err_status_t err = srtp_dealloc(s->transmit);
        if (err != srtp_err_status_ok)
            XRTC_LOGW("srtp: dealloc transmit failed err=%d", (int)err);
        s->transmit = NULL;
    }
    if (s->receive != NULL) {
        srtp_err_status_t err = srtp_dealloc(s->receive);
        if (err != srtp_err_status_ok)
            XRTC_LOGW("srtp: dealloc receive failed err=%d", (int)err);
        s->receive = NULL;
    }
    s->transmit_ready = false;
    s->receive_ready = false;
    xrtc_plat_mutex_deinit(&s->mu);
}

static srtp_policy_t make_policy(const uint8_t *key, XrtcSrtpProfile profile,
                                 srtp_ssrc_type_t ssrc_type) {
    srtp_policy_t policy;
    memset(&policy, 0, sizeof(policy));
    // RTCP 一律用 default(sha1_80) policy；只有 RTP policy 随 profile 变化。
    if (profile == XRTC_SRTP_AES128_CM_HMAC_SHA1_32)
        srtp_crypto_policy_set_aes_cm_128_hmac_sha1_32(&policy.rtp);
    else
        srtp_crypto_policy_set_rtp_default(&policy.rtp);
    srtp_crypto_policy_set_rtp_default(&policy.rtcp);
    policy.key = (uint8_t *)key;
    policy.ssrc.type = ssrc_type;
    return policy;
}

bool xrtc_srtp_init(XrtcSrtpSession *s, const uint8_t *receive_key,
                    const uint8_t *transmit_key, XrtcSrtpProfile profile) {
    if (s == NULL || receive_key == NULL || transmit_key == NULL)
        return false;
    if (profile != XRTC_SRTP_AES128_CM_HMAC_SHA1_80 &&
        profile != XRTC_SRTP_AES128_CM_HMAC_SHA1_32) {
        XRTC_LOGE("srtp: unknown profile %d", (int)profile);
        return false;
    }

    memset(s, 0, sizeof(*s));
    xrtc_plat_mutex_init(&s->mu);

    const srtp_policy_t recv_policy =
        make_policy(receive_key, profile, ssrc_any_inbound);
    srtp_err_status_t err = srtp_create(&s->receive, &recv_policy);
    if (err != srtp_err_status_ok) {
        XRTC_LOGE("srtp: create receive failed err=%d", (int)err);
        goto fail;
    }
    s->receive_ready = true;

    const srtp_policy_t xmit_policy =
        make_policy(transmit_key, profile, ssrc_any_outbound);
    // 允许同序号重发：NACK 重传会再次 protect 已用过的序号（音频原包重传
    // 语义上要求同明文同 IV 得到同密文）。仅对出站方向打开，安全前提
    // 是重传载荷必须与原始包逐字节一致（重传路径保证这一点）。
    // 注意 srtp_policy_t 为 const 复制，直接在栈上改字段。
    srtp_policy_t xmit = xmit_policy;
    xmit.allow_repeat_tx = 1;
    err = srtp_create(&s->transmit, &xmit);
    if (err != srtp_err_status_ok) {
        XRTC_LOGE("srtp: create transmit failed err=%d", (int)err);
        goto fail;
    }
    s->transmit_ready = true;
    return true;

fail:
    xrtc_srtp_deinit(s);
    return false;
}

bool xrtc_srtp_decrypt_rtp(XrtcSrtpSession *s, void *data, int32_t *len) {
    if (s == NULL || !s->receive_ready || data == NULL || len == NULL)
        return false;
    xrtc_plat_mutex_lock(&s->mu);
    const srtp_err_status_t err = srtp_unprotect(s->receive, data, len);
    xrtc_plat_mutex_unlock(&s->mu);
    if (err != srtp_err_status_ok) {
        XRTC_LOGW("srtp: unprotect rtp failed err=%d", (int)err);
        return false;
    }
    return true;
}

bool xrtc_srtp_decrypt_rtcp(XrtcSrtpSession *s, void *data, int32_t *len) {
    if (s == NULL || !s->receive_ready || data == NULL || len == NULL)
        return false;
    xrtc_plat_mutex_lock(&s->mu);
    const srtp_err_status_t err = srtp_unprotect_rtcp(s->receive, data, len);
    xrtc_plat_mutex_unlock(&s->mu);
    if (err != srtp_err_status_ok) {
        XRTC_LOGW("srtp: unprotect rtcp failed err=%d", (int)err);
        return false;
    }
    return true;
}

bool xrtc_srtp_encrypt_rtp(XrtcSrtpSession *s, void *data, int32_t *len) {
    if (s == NULL || !s->transmit_ready || data == NULL || len == NULL)
        return false;
    xrtc_plat_mutex_lock(&s->mu);
    const srtp_err_status_t err = srtp_protect(s->transmit, data, len);
    xrtc_plat_mutex_unlock(&s->mu);
    if (err != srtp_err_status_ok) {
        XRTC_LOGW("srtp: protect rtp failed err=%d", (int)err);
        return false;
    }
    return true;
}

bool xrtc_srtp_encrypt_rtcp(XrtcSrtpSession *s, void *data, int32_t *len) {
    if (s == NULL || !s->transmit_ready || data == NULL || len == NULL)
        return false;
    xrtc_plat_mutex_lock(&s->mu);
    const srtp_err_status_t err = srtp_protect_rtcp(s->transmit, data, len);
    xrtc_plat_mutex_unlock(&s->mu);
    if (err != srtp_err_status_ok) {
        XRTC_LOGW("srtp: protect rtcp failed err=%d", (int)err);
        return false;
    }
    return true;
}
