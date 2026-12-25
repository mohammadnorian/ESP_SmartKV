/**
 * @file Hash.cpp
 * @brief Implementations of xxHash32, FNV-1a, secondary key tag, and compact nibble-table CRC32.
 */

#include "smartkv/Hash.h"

namespace smartkv {

namespace {

inline uint32_t rotl32(uint32_t x, uint8_t r) noexcept {
    return (x << r) | (x >> (32u - r));
}

inline uint32_t readLe32(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8u) |
           (static_cast<uint32_t>(p[2]) << 16u) |
           (static_cast<uint32_t>(p[3]) << 24u);
}

// 16-entry nibble lookup table for IEEE 802.3 CRC32 (64 bytes flash, 0 bytes RAM).
constexpr uint32_t kCrc32NibbleTable[16] = {
    0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
    0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
    0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
    0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu
};

} // namespace

KeyHash xxhash32(const void* data, size_t len, uint32_t seed) noexcept {
    constexpr uint32_t kPrime1 = 0x9E3779B1u;
    constexpr uint32_t kPrime2 = 0x85EBCA77u;
    constexpr uint32_t kPrime3 = 0xC2B2AE3Du;
    constexpr uint32_t kPrime4 = 0x27D4EB2Fu;
    constexpr uint32_t kPrime5 = 0x165667B1u;

    const auto* p = static_cast<const uint8_t*>(data);
    const uint8_t* const end = (p != nullptr) ? (p + len) : nullptr;
    uint32_t h32 = 0;

    if (len >= 16 && p != nullptr) {
        const uint8_t* const limit = end - 16;
        uint32_t v1 = seed + kPrime1 + kPrime2;
        uint32_t v2 = seed + kPrime2;
        uint32_t v3 = seed;
        uint32_t v4 = seed - kPrime1;

        do {
            v1 = rotl32(v1 + readLe32(p) * kPrime2, 13) * kPrime1; p += 4;
            v2 = rotl32(v2 + readLe32(p) * kPrime2, 13) * kPrime1; p += 4;
            v3 = rotl32(v3 + readLe32(p) * kPrime2, 13) * kPrime1; p += 4;
            v4 = rotl32(v4 + readLe32(p) * kPrime2, 13) * kPrime1; p += 4;
        } while (p <= limit);

        h32 = rotl32(v1, 1) + rotl32(v2, 7) + rotl32(v3, 12) + rotl32(v4, 18);
    } else {
        h32 = seed + kPrime5;
    }

    h32 += static_cast<uint32_t>(len);

    if (p != nullptr) {
        while (p + 4 <= end) {
            h32 += readLe32(p) * kPrime3;
            h32 = rotl32(h32, 17) * kPrime4;
            p += 4;
        }
        while (p < end) {
            h32 += static_cast<uint32_t>(*p++) * kPrime5;
            h32 = rotl32(h32, 11) * kPrime1;
        }
    }

    h32 ^= h32 >> 15;
    h32 *= kPrime2;
    h32 ^= h32 >> 13;
    h32 *= kPrime3;
    h32 ^= h32 >> 16;
    return h32;
}

uint32_t fnv1a32(const void* data, size_t len) noexcept {
    constexpr uint32_t kOffsetBasis = 0x811C9DC5u;
    constexpr uint32_t kPrime = 0x01000193u;
    const auto* p = static_cast<const uint8_t*>(data);
    uint32_t h = kOffsetBasis;
    if (p != nullptr) {
        for (size_t i = 0; i < len; ++i) {
            h ^= p[i];
            h *= kPrime;
        }
    }
    return h;
}

uint8_t keyTag8(const void* data, size_t len) noexcept {
    const uint32_t h = fnv1a32(data, len);
    return static_cast<uint8_t>((h ^ (h >> 8) ^ (h >> 16) ^ (h >> 24)) & 0xFFu);
}

void Crc32::update(const void* data, size_t len) noexcept {
    const auto* p = static_cast<const uint8_t*>(data);
    if (p == nullptr) {
        return;
    }
    uint32_t crc = state_;
    for (size_t i = 0; i < len; ++i) {
        const uint8_t byte = p[i];
        crc = kCrc32NibbleTable[(crc ^ byte) & 0x0Fu] ^ (crc >> 4u);
        crc = kCrc32NibbleTable[(crc ^ (byte >> 4u)) & 0x0Fu] ^ (crc >> 4u);
    }
    state_ = crc;
}

Checksum crc32(const void* data, size_t len) noexcept {
    Crc32 acc;
    acc.update(data, len);
    return acc.finalize();
}

} // namespace smartkv
