/**
 * @file Compression.h
 * @brief Zero-RAM, zero-table PackBits byte-run RLE compression codec for SmartKV.
 *
 * Designed specifically for RAM-constrained ESP8266 (80 MHz) and ESP32:
 * - 0 bytes static/dynamic RAM (no dictionary or sliding window needed).
 * - Single-pass O(N) compression & decompression (microsecond latency).
 * - Strict bounds checking on every read and write (zero buffer overflow risk).
 * - Wire format: [0..3] uint32_t rawSize (LE) + PackBits stream:
 *   - ctrl in [0..127]  : next (ctrl + 1) bytes are literal bytes.
 *   - ctrl in [128..255]: repeat next 1 byte (257 - ctrl) times (runs of 2..129 bytes).
 *
 * Compression is skipped transparently whenever it does not strictly reduce storage size.
 */

#ifndef SMARTKV_COMPRESSION_H
#define SMARTKV_COMPRESSION_H

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "smartkv/StorageFormat.h"

namespace smartkv {
namespace compression {

/** @brief Header size storing original uncompressed length (uint32_t LE). */
inline constexpr size_t kHeaderSize = 4u;

/** @brief Upper bound on compressed byte output for @p rawLen input bytes. */
inline constexpr size_t maxCompressedSize(size_t rawLen) noexcept {
    return kHeaderSize + rawLen + (rawLen / 128u) + 2u;
}

/**
 * @brief Compresses @p src[0..srcLen) into @p dst[0..dstCap) using PackBits RLE.
 *
 * Returns false immediately if compressed output would not be strictly smaller than @p srcLen
 * (or if @p dstCap is too small), allowing callers to fall back to raw storage cleanly.
 */
inline bool compressRle(const uint8_t* src, size_t srcLen,
                        uint8_t* dst, size_t dstCap,
                        size_t& outLen) noexcept {
    outLen = 0;
    if (src == nullptr || dst == nullptr || srcLen < 8u || dstCap <= kHeaderSize) {
        return false;
    }
    // We only accept compression if output is strictly smaller than rawLen.
    const size_t limit = (dstCap < srcLen) ? dstCap : srcLen;
    format::writeLe32(dst, static_cast<uint32_t>(srcLen));
    size_t outPos = kHeaderSize;
    size_t i = 0;

    while (i < srcLen) {
        // Detect run of identical bytes (worth encoding when length >= 3, or >= 2 at end).
        size_t runLen = 1u;
        while (i + runLen < srcLen && runLen < 129u && src[i + runLen] == src[i]) {
            ++runLen;
        }

        if (runLen >= 3u) {
            if (outPos + 2u >= limit) {
                return false; // No size win.
            }
            dst[outPos++] = static_cast<uint8_t>(257u - runLen);
            dst[outPos++] = src[i];
            i += runLen;
            continue;
        }

        // Accumulate literal span until next run of >= 3 identical bytes or max 128 bytes.
        const size_t litStart = i;
        size_t litLen = 0u;
        while (i < srcLen && litLen < 128u) {
            if (i + 2u < srcLen && src[i] == src[i + 1u] && src[i] == src[i + 2u]) {
                break;
            }
            ++i;
            ++litLen;
        }
        if (litLen == 0u) {
            continue;
        }
        if (outPos + 1u + litLen >= limit) {
            return false; // No size win.
        }
        dst[outPos++] = static_cast<uint8_t>(litLen - 1u);
        std::memcpy(dst + outPos, src + litStart, litLen);
        outPos += litLen;
    }

    if (outPos >= srcLen) {
        return false;
    }
    outLen = outPos;
    return true;
}

/**
 * @brief Peeks the uncompressed byte length from a compressed PackBits RLE buffer header.
 */
inline bool peekRawSize(const uint8_t* src, size_t srcLen, uint32_t& outRawLen) noexcept {
    if (src == nullptr || srcLen < kHeaderSize) {
        return false;
    }
    outRawLen = format::readLe32(src);
    return true;
}

/**
 * @brief Decompresses a PackBits RLE stream into @p dst[0..dstCap) with strict bounds checks.
 *
 * @return True on success and exact rawSize match; false on truncated/corrupt input or small @p dstCap.
 */
inline bool decompressRle(const uint8_t* src, size_t srcLen,
                          uint8_t* dst, size_t dstCap,
                          size_t& outLen) noexcept {
    outLen = 0;
    uint32_t expectedRaw = 0;
    if (!peekRawSize(src, srcLen, expectedRaw) || dst == nullptr || dstCap < expectedRaw) {
        return false;
    }

    size_t inPos = kHeaderSize;
    size_t outPos = 0;
    while (inPos < srcLen) {
        const uint8_t ctrl = src[inPos++];
        if (ctrl < 128u) {
            const size_t litLen = static_cast<size_t>(ctrl) + 1u;
            if (inPos + litLen > srcLen || outPos + litLen > expectedRaw) {
                return false;
            }
            std::memcpy(dst + outPos, src + inPos, litLen);
            inPos += litLen;
            outPos += litLen;
        } else {
            if (inPos >= srcLen) {
                return false;
            }
            const size_t runLen = 257u - static_cast<size_t>(ctrl);
            const uint8_t value = src[inPos++];
            if (outPos + runLen > expectedRaw) {
                return false;
            }
            std::memset(dst + outPos, value, runLen);
            outPos += runLen;
        }
    }

    if (outPos != expectedRaw) {
        return false;
    }
    outLen = outPos;
    return true;
}

} // namespace compression
} // namespace smartkv

#endif // SMARTKV_COMPRESSION_H
