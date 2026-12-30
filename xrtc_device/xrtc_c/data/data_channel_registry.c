// data_channel_registry.c — DataChannel 注册表实现。
//
// 无锁设计：所有方法由 manager 在统一状态锁下调用。

#include "data/data_channel_registry.h"

#include <string.h>

// ---- 小工具 ----

static XrtcDcRegistryEntry *reg_find_entry(XrtcDcRegistry *reg, uint16_t sid) {
    for (uint32_t i = 0; i < XRTC_DC_MAX_CHANNELS; ++i) {
        if (reg->entries[i].used && reg->entries[i].sid == sid)
            return &reg->entries[i];
    }
    return NULL;
}

static bool reg_sid_occupied(const XrtcDcRegistry *reg, uint16_t sid) {
    for (uint32_t i = 0; i < XRTC_DC_MAX_CHANNELS; ++i) {
        if (reg->entries[i].used && reg->entries[i].sid == sid)
            return true;
    }
    return false;
}

static XrtcDcRegistryEntry *reg_alloc_slot(XrtcDcRegistry *reg) {
    for (uint32_t i = 0; i < XRTC_DC_MAX_CHANNELS; ++i) {
        if (!reg->entries[i].used)
            return &reg->entries[i];
    }
    return NULL;
}

// ---- 生命周期 ----

void xrtc_dc_registry_init(XrtcDcRegistry *reg) {
    memset(reg, 0, sizeof(*reg));
}

void xrtc_dc_registry_deinit(XrtcDcRegistry *reg) {
    if (reg == NULL)
        return;
    for (uint32_t i = 0; i < XRTC_DC_MAX_CHANNELS; ++i) {
        if (reg->entries[i].used) {
            xrtc_dc_unref(reg->entries[i].channel);
            reg->entries[i].used = false;
            reg->entries[i].channel = NULL;
        }
    }
}

bool xrtc_dc_registry_empty(const XrtcDcRegistry *reg) {
    for (uint32_t i = 0; i < XRTC_DC_MAX_CHANNELS; ++i) {
        if (reg->entries[i].used)
            return false;
    }
    return true;
}

// ---- ID 分配（RFC 8832）----

void xrtc_dc_registry_ensure_id_base(XrtcDcRegistry *reg,
                                     bool local_is_dtls_client) {
    if (!reg->id_initialized) {
        // RFC 8832：DTLS client 拥有偶数 stream id，server 拥有奇数。
        reg->next_id = local_is_dtls_client ? 0u : 1u;
        reg->id_initialized = true;
    }
}

XrtcDataChannel *xrtc_dc_registry_create_local(XrtcDcRegistry *reg,
                                               const char *label,
                                               bool ordered, bool negotiated,
                                               uint16_t id) {
    uint16_t sid;
    if (negotiated) {
        // RFC 8832 negotiated 通道由双方约定 SID；重复 SID 会静默覆盖旧
        // 通道，使其永远收不到 ACK/消息/关闭管理，必须拒绝。
        if (reg_sid_occupied(reg, id))
            return NULL;
        sid = id;
    } else {
        // 跳过已被 negotiated 通道占用的 SID。
        while (reg_sid_occupied(reg, reg->next_id))
            reg->next_id = (uint16_t)(reg->next_id + 2u);
        sid = reg->next_id;
        reg->next_id = (uint16_t)(reg->next_id + 2u);
    }
    XrtcDcRegistryEntry *slot = reg_alloc_slot(reg);
    if (slot == NULL)
        return NULL; // 通道数已达上限
    XrtcDataChannel *channel = xrtc_dc_create(label, sid, ordered);
    if (channel == NULL)
        return NULL;
    slot->used = true;
    slot->sid = sid;
    slot->channel = channel; // 注册表持有 create 返回的初始引用
    slot->options.ordered = ordered;
    slot->options.negotiated = negotiated;
    slot->options.auto_id = !negotiated;
    slot->options.dcep_open_sent = false;
    return channel;
}

bool xrtc_dc_registry_get_or_create_remote(XrtcDcRegistry *reg, uint16_t sid,
                                           const char *label,
                                           XrtcDataChannel **out,
                                           bool *created) {
    XrtcDcRegistryEntry *entry = reg_find_entry(reg, sid);
    if (entry != NULL) {
        *out = entry->channel;
        *created = false;
        return true;
    }
    XrtcDcRegistryEntry *slot = reg_alloc_slot(reg);
    if (slot == NULL) {
        *out = NULL;
        *created = false;
        return false;
    }
    XrtcDataChannel *channel = xrtc_dc_create(label, sid, true);
    if (channel == NULL) {
        *out = NULL;
        *created = false;
        return false;
    }
    slot->used = true;
    slot->sid = sid;
    slot->channel = channel;
    // 远端通道：DCEP 已握手完成（dcep_open_sent=true 防止本侧重发）。
    slot->options.ordered = true;
    slot->options.negotiated = false;
    slot->options.auto_id = false;
    slot->options.dcep_open_sent = true;
    *out = channel;
    *created = true;
    return true;
}

XrtcDataChannel *xrtc_dc_registry_find(XrtcDcRegistry *reg, uint16_t sid) {
    XrtcDcRegistryEntry *entry = reg_find_entry(reg, sid);
    return entry != NULL ? entry->channel : NULL;
}

void xrtc_dc_registry_reassign_auto_ids(XrtcDcRegistry *reg,
                                        bool local_is_dtls_client) {
    uint16_t next = local_is_dtls_client ? 0u : 1u;
    // 就地重排：auto_id 通道按新基数分配空闲 SID（跳过 negotiated 占用与
    // 本轮已分配），非 auto 通道保持原 SID。
    for (uint32_t i = 0; i < XRTC_DC_MAX_CHANNELS; ++i) {
        XrtcDcRegistryEntry *entry = &reg->entries[i];
        if (!entry->used || !entry->options.auto_id || entry->channel == NULL)
            continue;
        // 冲突检查：该 SID 被其他条目（含刚重排的）占用时跳过。
        for (;;) {
            bool conflict = false;
            for (uint32_t j = 0; j < XRTC_DC_MAX_CHANNELS; ++j) {
                if (j != i && reg->entries[j].used &&
                    reg->entries[j].sid == next) {
                    conflict = true;
                    break;
                }
            }
            if (!conflict)
                break;
            next = (uint16_t)(next + 2u);
        }
        entry->sid = next;
        xrtc_dc_set_id_for_transport(entry->channel, next);
        next = (uint16_t)(next + 2u);
    }
    reg->next_id = next;
    reg->id_initialized = true;
}

void xrtc_dc_registry_for_each(XrtcDcRegistry *reg, XrtcDcRegistryIterFn fn,
                               void *user) {
    for (uint32_t i = 0; i < XRTC_DC_MAX_CHANNELS; ++i) {
        if (reg->entries[i].used && reg->entries[i].channel != NULL) {
            fn(reg->entries[i].sid, reg->entries[i].channel,
               &reg->entries[i].options, user);
        }
    }
}

void xrtc_dc_registry_clear_dcep_open_sent(XrtcDcRegistry *reg, uint16_t sid) {
    XrtcDcRegistryEntry *entry = reg_find_entry(reg, sid);
    if (entry != NULL)
        entry->options.dcep_open_sent = false;
}
