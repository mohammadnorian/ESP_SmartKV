/**
 * @file CacheEngine.h
 * @brief Intelligent TinyLFU + LRU RAM cache backed by SmartKV's slab MemoryPool.
 *
 * Uses a compact 4-bit Count-Min Sketch (4 rows, packed 2 counters per byte) with
 * opportunistic halving/aging (zero background threads or timers) paired with an
 * intrusive uint16_t LRU doubly-linked list. Enforces BOTH entry-count and byte-count
 * limits simultaneously, bypasses values larger than maxCachedValueSize, and supports
 * immediate memory-pressure eviction.
 */

#ifndef SMARTKV_CACHE_ENGINE_H
#define SMARTKV_CACHE_ENGINE_H

#include <cstdint>
#include <system_error>

#include "smartkv/Config.h"
#include "smartkv/Error.h"
#include "smartkv/MemoryPool.h"
#include "smartkv/Types.h"

namespace smartkv {

/**
 * @brief TinyLFU admission filter paired with pooled LRU cache storage.
 */
class CacheEngine {
public:
    CacheEngine() noexcept = default;
    ~CacheEngine() noexcept;

    CacheEngine(const CacheEngine&) = delete;
    CacheEngine& operator=(const CacheEngine&) = delete;

    /**
     * @brief Configures and initializes the cache using @p pool for all allocations.
     */
    std::error_code init(MemoryPool* pool, const CacheConfig& config) noexcept;

    /**
     * @brief Updates runtime cache limits (evicts excess entries if limits shrink).
     */
    std::error_code reconfigure(const CacheConfig& config) noexcept;

    /**
     * @brief Clears all cached entries and releases pooled memory immediately.
     */
    void clear() noexcept;

    /**
     * @brief Releases all cached entries AND the frequency sketch buffer.
     */
    void shutdown() noexcept;

    /**
     * @brief Records an access to @p keyHash in the TinyLFU frequency sketch (may trigger aging).
     */
    void recordAccess(KeyHash keyHash) noexcept;

    /**
     * @brief Looks up a cached value by full key bytes and copies it into @p outBuffer.
     *
     * @param outLen  Receives stored payload size on hit (or if BufferTooSmall).
     * @param outType Receives stored TypeId on hit.
     * @param outVer  Receives stored FormatVersion on hit.
     * @return True on cache hit (even if @p outBuffer was null/too small to copy).
     */
    bool get(KeyHash keyHash, const uint8_t* key, KeyLength keyLen,
             uint8_t* outBuffer, size_t outCapacity,
             ValueLength& outLen, TypeId& outType, FormatVersion& outVer) noexcept;

    /**
     * @brief Offers a key/value pair to the cache under the configured admission policy.
     *
     * Cache failure or admission rejection is NOT a storage error and is safe to ignore.
     * @param forceUpdate If true (e.g. updating an already-cached key), bypasses TinyLFU duel.
     * @return True if the entry was admitted/updated in cache.
     */
    bool put(KeyHash keyHash, const uint8_t* key, KeyLength keyLen,
             const uint8_t* value, ValueLength valueLen,
             TypeId typeId, FormatVersion typeVersion,
             bool forceUpdate = false) noexcept;

    /**
     * @brief Returns true if @p key is currently cached with identical type, version, and payload bytes.
     *        Does not modify LRU order or frequency counters (used by skipUnchangedWrites fast path).
     */
    bool matchesExact(KeyHash keyHash, const uint8_t* key, KeyLength keyLen,
                      const uint8_t* value, ValueLength valueLen,
                      TypeId typeId, FormatVersion typeVersion) const noexcept;

    /**
     * @brief Removes @p key from the cache (e.g. after deletion or overwrite mismatch).
     */
    void invalidate(KeyHash keyHash, const uint8_t* key, KeyLength keyLen) noexcept;

    /**
     * @brief Evicts the least recently used entry to free RAM under memory pressure.
     * @return True if an entry was evicted.
     */
    bool evictOne() noexcept;

    /**
     * @brief Forces a frequency sketch aging (halving) pass immediately.
     */
    void age() noexcept;

    /**
     * @brief Returns true if caching is currently enabled and initialized.
     */
    bool enabled() const noexcept { return config_.enabled && pool_ != nullptr; }

    /**
     * @brief Returns cache telemetry snapshot.
     */
    CacheStats stats() const noexcept { return stats_; }

    /**
     * @brief Returns active CacheConfig.
     */
    const CacheConfig& config() const noexcept { return config_; }

private:
    static constexpr uint8_t kSketchRows = 4;

    struct CacheNode {
        KeyHash       hash = 0;        /**< Key hash for fast lookup (4 B). */
        uint16_t      keyLen = 0;      /**< Key length in bytes (2 B). */
        uint16_t      valueLen = 0;    /**< Value length in bytes (2 B). */
        TypeId        typeId = 0;      /**< Serialized TypeId (2 B). */
        FormatVersion typeVer = 0;     /**< Serialized FormatVersion (1 B). */
        uint8_t       reserved = 0;    /**< Padding (1 B). */
        SlotIndex     prev = kInvalidSlot; /**< MRU neighbor (2 B). */
        SlotIndex     next = kInvalidSlot; /**< LRU neighbor (2 B). */
        uint8_t*      data = nullptr;  /**< Pooled buffer holding key[keyLen] + value[valueLen]. */

        size_t dataSize() const noexcept {
            return static_cast<size_t>(keyLen) + static_cast<size_t>(valueLen);
        }
    };
#if INTPTR_MAX == INT32_MAX
    static_assert(sizeof(CacheNode) == 20u, "CacheNode must remain exactly 20 bytes on 32-bit targets");
#endif

    SlotIndex findNode(KeyHash keyHash, const uint8_t* key, KeyLength keyLen) const noexcept;
    void moveToHead(SlotIndex idx) noexcept;
    void unlinkNode(SlotIndex idx) noexcept;
    void freeNodeData(CacheNode& node) noexcept;
    void dropNodeAt(SlotIndex idx) noexcept;
    uint8_t estimateFrequency(KeyHash keyHash) const noexcept;
    void incrementSketch(KeyHash keyHash) noexcept;
    size_t sketchByteSize() const noexcept;
    size_t nodeArrayBytes() const noexcept;

    MemoryPool* pool_ = nullptr;
    CacheConfig config_{};
    CacheStats stats_{};

    CacheNode* nodes_ = nullptr;
    uint16_t nodeCapacity_ = 0;
    SlotIndex head_ = kInvalidSlot; /**< Most recently used. */
    SlotIndex tail_ = kInvalidSlot; /**< Least recently used. */

    uint8_t* sketch_ = nullptr;     /**< Packed 4-bit Count-Min Sketch (2 counters per byte). */
    uint16_t sketchWidth_ = 0;
    uint16_t accessesSinceAge_ = 0;
};

} // namespace smartkv

#endif // SMARTKV_CACHE_ENGINE_H
