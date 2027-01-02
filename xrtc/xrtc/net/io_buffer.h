#ifndef XRTC_NET_IO_BUFFER_H_
#define XRTC_NET_IO_BUFFER_H_

#include <cstdint>
#include <cstddef>
#include <cstdlib>
#include <cstring>

namespace xrtc {

/// @name 非对齐大端读写
/// @{ 

inline std::uint16_t ReadU16Be(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(p[0]) << 8) |
         static_cast<std::uint16_t>(p[1]));
}

inline std::uint32_t ReadU32Be(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) |
           (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8)  |
            static_cast<std::uint32_t>(p[3]);
}

inline std::uint64_t ReadU64Be(const std::uint8_t* p) {
    return (static_cast<std::uint64_t>(p[0]) << 56) |
           (static_cast<std::uint64_t>(p[1]) << 48) |
           (static_cast<std::uint64_t>(p[2]) << 40) |
           (static_cast<std::uint64_t>(p[3]) << 32) |
           (static_cast<std::uint64_t>(p[4]) << 24) |
           (static_cast<std::uint64_t>(p[5]) << 16) |
           (static_cast<std::uint64_t>(p[6]) << 8)  |
            static_cast<std::uint64_t>(p[7]);
}

inline void WriteU16Be(std::uint8_t* p, std::uint16_t v) {
    p[0] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
    p[1] = static_cast<std::uint8_t>(v & 0xFF);
}

inline void WriteU32Be(std::uint8_t* p, std::uint32_t v) {
    p[0] = static_cast<std::uint8_t>((v >> 24) & 0xFF);
    p[1] = static_cast<std::uint8_t>((v >> 16) & 0xFF);
    p[2] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
    p[3] = static_cast<std::uint8_t>(v & 0xFF);
}

inline void WriteU64Be(std::uint8_t* p, std::uint64_t v) {
    p[0] = static_cast<std::uint8_t>((v >> 56) & 0xFF);
    p[1] = static_cast<std::uint8_t>((v >> 48) & 0xFF);
    p[2] = static_cast<std::uint8_t>((v >> 40) & 0xFF);
    p[3] = static_cast<std::uint8_t>((v >> 32) & 0xFF);
    p[4] = static_cast<std::uint8_t>((v >> 24) & 0xFF);
    p[5] = static_cast<std::uint8_t>((v >> 16) & 0xFF);
    p[6] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
    p[7] = static_cast<std::uint8_t>(v & 0xFF);
}

/// @}
/// @name 非对齐小端读写
/// @{ 

inline std::uint16_t ReadU16Le(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(p[1]) << 8) |
         static_cast<std::uint16_t>(p[0]));
}

inline std::uint32_t ReadU32Le(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[3]) << 24) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[1]) << 8)  |
            static_cast<std::uint32_t>(p[0]);
}

inline std::uint64_t ReadU64Le(const std::uint8_t* p) {
    std::uint64_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline void WriteU16Le(std::uint8_t* p, std::uint16_t v) {
    p[0] = static_cast<std::uint8_t>(v & 0xFF);
    p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
}

inline void WriteU32Le(std::uint8_t* p, std::uint32_t v) {
    p[0] = static_cast<std::uint8_t>(v & 0xFF);
    p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<std::uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<std::uint8_t>((v >> 24) & 0xFF);
}

/// @}

/// @brief 可增长的线性字节缓冲。
/// @note 非线程安全。Read 消耗已写数据；全部读完后自动 Reset，但保留容量。
class IoBuffer {
 public:
    /// @brief 创建缓冲；initial_cap 为 0 时延迟到首次 Write 分配。
    explicit IoBuffer(std::uint32_t initial_cap) {
        if (initial_cap > 0) {
            raw_ = static_cast<std::uint8_t*>(std::malloc(initial_cap));
            if (raw_ != nullptr) {
                cap_ = initial_cap;
            }
        }
    }
    ~IoBuffer() {
        if (raw_ != nullptr) {
            std::free(raw_);
            raw_ = nullptr;
        }
    }

    IoBuffer(const IoBuffer&) = delete;
    IoBuffer& operator=(const IoBuffer&) = delete;

    /// @brief 将字节区间追加到缓冲尾部。
    /// @return data 为空或内存分配失败时为 false。
    bool Write(const std::uint8_t* data, std::uint32_t len) {
        if (data == nullptr) {
            return false;
        }
        if (len == 0) {
            return true;
        }
        const std::uint32_t unread = len_ - off_;
        if (len > UINT32_MAX - unread) {
            return false;
        }
        if (cap_ - len_ < len && off_ > 0) {
            // 先搬移未读数据复用前缀已读空间，避免流式分段读写下容量单调膨胀。
            if (unread > 0 && raw_ != nullptr) {
                std::memmove(raw_, raw_ + off_, unread);
            }
            len_ = unread;
            off_ = 0;
        }
        if (cap_ - len_ < len) {
            const std::uint32_t min_cap = len_ + len;
            std::uint32_t new_cap = (cap_ <= UINT32_MAX / 2u) ? (cap_ * 2u) : UINT32_MAX;
            if (new_cap < min_cap) {
                new_cap = min_cap;
            }
            std::uint8_t* new_raw =
                static_cast<std::uint8_t*>(std::realloc(raw_, new_cap));
            if (new_raw == nullptr) {
                return false;
            }
            raw_ = new_raw;
            cap_ = new_cap;
        }
        std::memcpy(raw_ + len_, data, len);
        len_ += len;
        return true;
    }

    /// @brief 从当前读位置复制至多 buffer_len 字节并推进读位置。
    /// @param out_len 返回实际读出字节数，不能为空。
    bool Read(std::uint8_t* out, std::uint32_t buffer_len, std::uint32_t* out_len) {
        if (out_len == nullptr) {
            return false;
        }
        const std::uint32_t avail = len_ - off_;
        const std::uint32_t take = buffer_len < avail ? buffer_len : avail;
        if (take > 0 && out != nullptr) {
            std::memcpy(out, raw_ + off_, take);
        }
        off_ += take;
        if (off_ == len_) {
            Reset();
        }
        *out_len = take;
        return true;
    }

    /// @brief 丢弃内容但保留已分配容量。
    void Reset() {
        off_ = 0;
        len_ = 0;
    }

    /// @brief 当前读偏移、已写长度和容量。
    std::uint32_t Off()  const { return off_; }
    std::uint32_t Len()  const { return len_; }
    std::uint32_t Cap()  const { return cap_; }

 private:
    std::uint8_t* raw_ = nullptr;
    std::uint32_t off_ = 0;
    std::uint32_t len_ = 0;
    std::uint32_t cap_ = 0;
};

}  // namespace xrtc

#endif  // XRTC_NET_IO_BUFFER_H_
