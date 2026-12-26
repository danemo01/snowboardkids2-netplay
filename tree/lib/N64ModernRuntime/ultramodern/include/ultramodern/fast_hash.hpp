#ifndef __ULTRAMODERN_FAST_HASH_HPP__
#define __ULTRAMODERN_FAST_HASH_HPP__

// A fast 64-bit hash of a byte range, for hashing the whole guest RAM while a session runs (the byte-wise FNV-1a used
// for traces and domain digests takes about ten times as long). Four independent lanes of eight bytes, each a rotate,
// an xor with the input word and a multiply by an odd constant, then a fold and an avalanche. Every step is a bijection
// of the lane for a fixed input word and of the input word for a fixed lane, so two ranges that differ in one word never
// collide before the final fold. Not cryptographic and not a published algorithm: the value has no meaning outside this
// program version. Words are read in host order; every supported host is little-endian.
// Chaining: fast_hash(b, nb, fast_hash(a, na)) hashes two ranges one after the other (the split is part of the value).

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace ultramodern {

inline std::uint64_t fast_hash(const void* data, std::size_t size, std::uint64_t seed = 0) noexcept {
    constexpr std::uint64_t k1 = 0x9E3779B97F4A7C15ull, k2 = 0xD6E8FEB86659FD93ull, k3 = 0xCA5A826395121157ull,
                            k4 = 0xA0761D6478BD642Full, k5 = 0xE7037ED1A0B428DBull;
    const auto rotl = [](std::uint64_t value, int bits) noexcept { return (value << bits) | (value >> (64 - bits)); };
    const auto word = [](const std::uint8_t* at) noexcept { std::uint64_t value; std::memcpy(&value, at, sizeof value); return value; };
    const auto avalanche = [](std::uint64_t value) noexcept {
        value ^= value >> 33; value *= 0xFF51AFD7ED558CCDull;
        value ^= value >> 33; value *= 0xC4CEB9FE1A85EC53ull;
        return value ^ (value >> 33);
    };
    const auto* at = static_cast<const std::uint8_t*>(data);
    std::size_t left = size;
    std::uint64_t a = seed ^ k2, b = seed + k3, c = seed ^ k4, d = seed + k5;
    while (left >= 32) {
        a = (rotl(a, 27) ^ word(at)) * k1;
        b = (rotl(b, 27) ^ word(at + 8)) * k1;
        c = (rotl(c, 27) ^ word(at + 16)) * k1;
        d = (rotl(d, 27) ^ word(at + 24)) * k1;
        at += 32;
        left -= 32;
    }
    while (left >= 8) {
        a = (rotl(a, 27) ^ word(at)) * k1;
        at += 8;
        left -= 8;
    }
    if (left != 0) { // the last 1..7 bytes, zero-extended; the length below tells them from real zeros
        std::uint64_t tail = 0;
        std::memcpy(&tail, at, left);
        b = (rotl(b, 27) ^ tail) * k1;
    }
    std::uint64_t hash = avalanche(a ^ (static_cast<std::uint64_t>(size) * k2));
    hash = avalanche(hash ^ rotl(b, 13));
    hash = avalanche(hash ^ rotl(c, 29));
    return avalanche(hash ^ rotl(d, 47));
}

} // namespace ultramodern

#endif
