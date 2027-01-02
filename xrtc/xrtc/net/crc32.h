#ifndef XRTC_NET_CRC32_H_
#define XRTC_NET_CRC32_H_

#include <array>
#include <cstdint>
#include <span>

namespace xrtc {
namespace detail {

inline constexpr std::uint32_t kCrc32Polynomial = 0xEDB88320u;

inline constexpr std::array<std::uint32_t, 256> BuildCrc32Table() {
    std::array<std::uint32_t, 256> t{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t c = i;
        for (int j = 0; j < 8; ++j) {
            c = (c & 1u) ? (kCrc32Polynomial ^ (c >> 1)) : (c >> 1);
        }
        t[i] = c;
    }
    return t;
}

inline constexpr auto kCrc32Table = BuildCrc32Table();

}  // namespace detail

/// @brief 按 IEEE 802.3 计算增量 CRC-32。
/// @param prev_crc 上一段计算结果；首段传 0。
/// @return input 追加后的 CRC-32。
inline std::uint32_t Crc32Update(std::uint32_t prev_crc,
                                 std::span<const std::uint8_t> input) {
    std::uint32_t c = prev_crc ^ 0xFFFFFFFFu;
    for (auto byte : input) {
        c = detail::kCrc32Table[(c ^ byte) & 0xFFu] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}

/// @brief 计算一段数据的 CRC-32。
inline std::uint32_t Crc32(std::span<const std::uint8_t> input) {
    return Crc32Update(0, input);
}

}  // namespace xrtc

#endif  // XRTC_NET_CRC32_H_
