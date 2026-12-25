/**
 * @file Hash.h
 * @brief Fast, zero-RAM-table hashing (xxHash32, FNV-1a) and integrity CRC32 functions.
 *
 * All functions operate without dynamic memory allocation and are optimized for
 * 32-bit Xtensa microcontrollers (ESP8266/ESP32).
 *
 * @note CRC32 is an integrity checksum only and provides no cryptographic security.
 */

#ifndef SMARTKV_HASH_H
#define SMARTKV_HASH_H

#include <cstddef>
#include <cstdint>

#include "smartkv/Types.h"

namespace smartkv {

/**
 * @brief Computes a 32-bit xxHash32 digest for key indexing and TinyLFU sketches.
 *
 * @param data Pointer to input bytes (may be nullptr if @p len == 0).
 * @param len  Input byte length.
 * @param seed Optional 32-bit hash seed.
 * @return 32-bit hash value.
 */
KeyHash xxhash32(const void* data, size_t len, uint32_t seed = 0x9E3779B1u) noexcept;

/**
 * @brief Computes a 32-bit FNV-1a hash (compact alternative for small keys).
 */
uint32_t fnv1a32(const void* data, size_t len) noexcept;

/**
 * @brief Computes a compact 8-bit secondary key tag to quickly filter hash collisions
 *        before issuing a flash read.
 */
uint8_t keyTag8(const void* data, size_t len) noexcept;

/**
 * @brief Streaming IEEE 802.3 CRC32 accumulator (uses a 16-entry nibble table = 64 B flash, 0 B RAM).
 */
class Crc32 {
public:
    /** @brief Initializes accumulator to standard starting value. */
    constexpr Crc32() noexcept : state_(0xFFFFFFFFu) {}

    /** @brief Resets accumulator for reuse. */
    void reset() noexcept { state_ = 0xFFFFFFFFu; }

    /** @brief Feeds @p len bytes from @p data into the checksum. */
    void update(const void* data, size_t len) noexcept;

    /** @brief Returns the finalized 32-bit CRC value. */
    Checksum finalize() const noexcept { return state_ ^ 0xFFFFFFFFu; }

private:
    uint32_t state_;
};

/**
 * @brief Computes one-shot IEEE 802.3 CRC32 over a contiguous buffer.
 */
Checksum crc32(const void* data, size_t len) noexcept;

} // namespace smartkv

#endif // SMARTKV_HASH_H
