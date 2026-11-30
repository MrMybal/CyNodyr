#pragma once

/// @file Hash.h
/// XXH64 (constexpr, byte-order independent) and the deterministic identifiers derived from it:
/// RpcId and TypeId are the hash of a name, identical on every platform and in every build.

#include <cynodyr/core/Types.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace cynodyr {

namespace detail {

inline constexpr std::uint64_t kXxhPrime1 = 0x9E3779B185EBCA87ULL;
inline constexpr std::uint64_t kXxhPrime2 = 0xC2B2AE3D27D4EB4FULL;
inline constexpr std::uint64_t kXxhPrime3 = 0x165667B19E3779F9ULL;
inline constexpr std::uint64_t kXxhPrime4 = 0x85EBCA77C2B2AE63ULL;
inline constexpr std::uint64_t kXxhPrime5 = 0x27D4EB2F165667C5ULL;

[[nodiscard]] constexpr std::uint64_t xxhRotl(std::uint64_t v, int r) noexcept { return (v << r) | (v >> (64 - r)); }

template <class Byte>
[[nodiscard]] constexpr std::uint64_t xxhRead64(const Byte *p) noexcept {
    std::uint64_t v = 0;
    for (int i = 7; i >= 0; --i) {
        v = (v << 8) | static_cast<std::uint8_t>(p[i]);
    }
    return v;
}
template <class Byte>
[[nodiscard]] constexpr std::uint64_t xxhRead32(const Byte *p) noexcept {
    std::uint64_t v = 0;
    for (int i = 3; i >= 0; --i) {
        v = (v << 8) | static_cast<std::uint8_t>(p[i]);
    }
    return v;
}
[[nodiscard]] constexpr std::uint64_t xxhRound(std::uint64_t acc, std::uint64_t input) noexcept {
    acc += input * kXxhPrime2;
    acc = xxhRotl(acc, 31);
    return acc * kXxhPrime1;
}
[[nodiscard]] constexpr std::uint64_t xxhMerge(std::uint64_t acc, std::uint64_t val) noexcept {
    acc ^= xxhRound(0, val);
    return acc * kXxhPrime1 + kXxhPrime4;
}

template <class Byte>
[[nodiscard]] constexpr std::uint64_t xxh64Impl(const Byte *p, std::size_t len, std::uint64_t seed) noexcept {
    std::size_t i = 0;
    std::uint64_t h = 0;
    if (len >= 32) {
        std::uint64_t v1 = seed + kXxhPrime1 + kXxhPrime2;
        std::uint64_t v2 = seed + kXxhPrime2;
        std::uint64_t v3 = seed;
        std::uint64_t v4 = seed - kXxhPrime1;
        while (i + 32 <= len) {
            v1 = xxhRound(v1, xxhRead64(p + i));
            v2 = xxhRound(v2, xxhRead64(p + i + 8));
            v3 = xxhRound(v3, xxhRead64(p + i + 16));
            v4 = xxhRound(v4, xxhRead64(p + i + 24));
            i += 32;
        }
        h = xxhRotl(v1, 1) + xxhRotl(v2, 7) + xxhRotl(v3, 12) + xxhRotl(v4, 18);
        h = xxhMerge(h, v1);
        h = xxhMerge(h, v2);
        h = xxhMerge(h, v3);
        h = xxhMerge(h, v4);
    } else {
        h = seed + kXxhPrime5;
    }
    h += static_cast<std::uint64_t>(len);
    while (i + 8 <= len) {
        h ^= xxhRound(0, xxhRead64(p + i));
        h = xxhRotl(h, 27) * kXxhPrime1 + kXxhPrime4;
        i += 8;
    }
    if (i + 4 <= len) {
        h ^= xxhRead32(p + i) * kXxhPrime1;
        h = xxhRotl(h, 23) * kXxhPrime2 + kXxhPrime3;
        i += 4;
    }
    while (i < len) {
        h ^= static_cast<std::uint8_t>(p[i]) * kXxhPrime5;
        h = xxhRotl(h, 11) * kXxhPrime1;
        ++i;
    }
    h ^= h >> 33;
    h *= kXxhPrime2;
    h ^= h >> 29;
    h *= kXxhPrime3;
    h ^= h >> 32;
    return h;
}

} // namespace detail

/// XXH64 of a byte range.
[[nodiscard]] inline std::uint64_t xxh64(std::span<const std::uint8_t> data, std::uint64_t seed = 0) noexcept {
    return detail::xxh64Impl(data.data(), data.size(), seed);
}

/// XXH64 of text; usable in constant expressions.
[[nodiscard]] constexpr std::uint64_t xxh64(std::string_view text, std::uint64_t seed = 0) noexcept {
    return detail::xxh64Impl(text.data(), text.size(), seed);
}

/// Deterministic 32-bit id of a name, never 0.
[[nodiscard]] constexpr std::uint32_t nameId32(std::string_view name) noexcept {
    const std::uint64_t h = xxh64(name);
    const std::uint32_t folded = static_cast<std::uint32_t>(h ^ (h >> 32));
    return folded == 0 ? 1u : folded;
}

/// Id of an RPC, from its name: `constexpr RpcId kFire = rpcId("Weapon.Fire");`
[[nodiscard]] constexpr RpcId rpcId(std::string_view name) noexcept { return nameId32(name); }

/// Id of an entity type, from its name.
[[nodiscard]] constexpr TypeId typeId(std::string_view name) noexcept { return nameId32(name); }

} // namespace cynodyr
