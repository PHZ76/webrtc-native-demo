#pragma once

#include <cstddef>
#include <cstdint>
#include <random>
#include <string>

namespace xrtc {

/// @brief 返回线程本地伪随机 32 位值。
/// @warning 仅用于 SSRC、序列号和 ICE tie-breaker 等非密码学场景。
inline std::uint32_t RandomU32() {
    static thread_local std::random_device rd;
    static thread_local std::mt19937 rng(rd());
    return rng();
}

/// @brief 返回线程本地伪随机 64 位值；不提供密码学安全性。
inline std::uint64_t RandomU64() {
    static thread_local std::random_device rd;
    static thread_local std::mt19937_64 rng(rd());
    return rng();
}

/// @brief 返回线程本地伪随机 16 位值；不提供密码学安全性。
inline std::uint16_t RandomU16() {
    return static_cast<std::uint16_t>(RandomU32() & 0xFFFFu);
}

/// @brief 返回线程本地伪随机字母数字串（[A-Za-z0-9]）；不提供密码学安全性。
inline std::string RandomAlphanum(std::size_t length) {
    static constexpr char kAlphanum[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    std::string out;
    out.reserve(length);
    for (std::size_t i = 0; i < length; ++i) {
        out.push_back(kAlphanum[RandomU32() % (sizeof(kAlphanum) - 1)]);
    }
    return out;
}

}  // namespace xrtc
