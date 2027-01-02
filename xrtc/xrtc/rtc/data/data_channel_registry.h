#ifndef XRTC_RTC_DATA_DATA_CHANNEL_REGISTRY_H_
#define XRTC_RTC_DATA_DATA_CHANNEL_REGISTRY_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>

#include "rtc/data/data_channel.h"

namespace xrtc {

/// @brief RFC 8832 DataChannel 注册表与 SCTP stream ID 分配器。
/// @warning 本类不加锁；调用方必须在统一状态锁下调用所有方法。
class DataChannelRegistry {
 public:
    struct Options {
        bool ordered = true;
        bool negotiated = false;
        bool auto_id = true;
        bool dcep_open_sent = false;
    };

    bool Empty() const { return entries_.empty(); }

    /// @brief 按 DTLS 角色确定自动 ID 奇偶基数；可重复调用。
    void EnsureIdBase(bool local_is_dtls_client);

    /// @brief 分配或采用指定 SID 并注册本地通道。
    /// @return negotiated 通道 SID 已被占用时返回 nullptr。
    std::shared_ptr<DataChannelImpl> CreateLocal(const std::string& label,
                                                 const DataChannelInit& init);

    /// @brief 查找或创建远端 DCEP 指定 SID 的通道。
    std::pair<std::shared_ptr<DataChannelImpl>, bool> GetOrCreateRemote(
        std::uint16_t sid, const std::string& label, bool ordered = true);

    std::shared_ptr<DataChannelImpl> Find(std::uint16_t sid) const;

    /// @brief 注销指定 SID 的通道条目。
    /// @param expected 非空时仅当当前条目指向该对象才删除（防止误删同 sid 新建的通道）。
    /// @return 被移除的通道；未找到或不匹配时返回 nullptr。
    std::shared_ptr<DataChannelImpl> Remove(
        std::uint16_t sid, const DataChannelImpl* expected = nullptr);

    /// @brief 清空全部注册条目。
    void Clear() { entries_.clear(); }

    /// @brief 在 SCTP 启动前按最终 DTLS 角色重排自动 ID。
    void ReassignAutoIds(bool local_is_dtls_client);

    // 遍历全部 channel（统计、Close 用）。
    void ForEach(const std::function<
        void(std::uint16_t, const std::shared_ptr<DataChannelImpl>&, const Options&)>& fn) const;
    // 遍历并允许修改 Options（DCEP open 扫描用）。
    void ForEachMut(const std::function<
        void(std::uint16_t, const std::shared_ptr<DataChannelImpl>&, Options&)>& fn);

    // DCEP open 发送失败时复位标记，等待下次 OpenPendingDataChannels 重试。
    void ClearDcepOpenSent(std::uint16_t sid);

 private:
    struct Entry {
        std::shared_ptr<DataChannelImpl> channel;
        Options options;
    };

    std::unordered_map<std::uint16_t, Entry> entries_;  // key = stream id
    std::uint16_t next_id_ = 0;
    bool id_initialized_ = false;
};

}  // namespace xrtc

#endif  // XRTC_RTC_DATA_DATA_CHANNEL_REGISTRY_H_
