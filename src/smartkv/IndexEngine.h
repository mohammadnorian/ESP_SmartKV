/**
 * @file IndexEngine.h
 * @brief Memory-efficient Linear Hashing index with incrementally allocated 64-byte bucket pages.
 *
 * Keeps only compact 12-byte metadata per key (hash, log offset, key length, flags, 8-bit tag).
 * Full keys and values are never stored in RAM. Hash collisions are always resolved by invoking
 * the caller-provided KeyMatchCallback to compare the complete key bytes from persistent storage.
 */

#ifndef SMARTKV_INDEX_ENGINE_H
#define SMARTKV_INDEX_ENGINE_H

#include <cstdint>
#include <system_error>

#include "smartkv/Error.h"
#include "smartkv/MemoryPool.h"
#include "smartkv/Types.h"

namespace smartkv {

/**
 * @brief Compact 12-byte index entry stored inside 64-byte Linear Hashing buckets.
 */
struct IndexEntry {
    KeyHash   hash = 0;     /**< 32-bit xxHash32 of the key (4 B). */
    LogOffset offset = 0;   /**< Byte offset of latest valid record in active log (4 B). */
    KeyLength keyLen = 0;   /**< Key byte length (2 B). */
    uint8_t   flags = 0;    /**< State flags (bit 0: occupied). */
    uint8_t   tag = 0;      /**< 8-bit secondary fingerprint to skip obvious hash collisions (1 B). */

    static constexpr uint8_t kOccupied = 0x01u;

    bool occupied() const noexcept { return (flags & kOccupied) != 0; }
};
static_assert(sizeof(IndexEntry) == 12, "IndexEntry must be exactly 12 bytes");

/**
 * @brief Exact 64-byte bucket fitting a single 64-byte MemoryPool slab slot with zero waste.
 */
struct IndexBucket {
    static constexpr uint8_t kCapacity = 5;

    IndexEntry entries[kCapacity]{}; /**< 5 * 12 = 60 bytes. */
    SlotIndex  next = kInvalidSlot;  /**< Overflow bucket index (2 B). */
    uint8_t    count = 0;            /**< Active entries in this bucket (1 B). */
    uint8_t    reserved = 0;         /**< Alignment padding (1 B). */
};
static_assert(sizeof(IndexBucket) == 64, "IndexBucket must be exactly 64 bytes");

/**
 * @brief Callback invoked to verify full key equality when (hash, keyLen, tag) match.
 *
 * @param entry     Candidate index entry pointing to a record in storage.
 * @param key       Lookup key bytes.
 * @param keyLen    Lookup key byte length.
 * @param userData  Opaque storage engine context pointer.
 * @return True if the complete stored key matches @p key[0..keyLen).
 */
using KeyMatchCallback = bool (*)(const IndexEntry& entry, const uint8_t* key,
                                  KeyLength keyLen, void* userData);

/**
 * @brief Visitor callback used during checkpoint creation and compaction.
 * @return True to continue iteration, false to stop early.
 */
using IndexVisitor = bool (*)(const IndexEntry& entry, void* userData);

/**
 * @brief Incremental Linear Hashing index backed by SmartKV's MemoryPool.
 */
class IndexEngine {
public:
    static constexpr uint16_t kInitialBuckets = 4;
    static constexpr uint8_t  kBucketsPerChunk = 8;
    static constexpr uint8_t  kMaxPrimaryChunks = 16;   /**< Up to 128 primary buckets (640 slots). */
    static constexpr uint8_t  kMaxOverflowChunks = 16;  /**< Up to 128 overflow buckets (640 slots). */

    IndexEngine() noexcept = default;
    ~IndexEngine() noexcept;

    IndexEngine(const IndexEngine&) = delete;
    IndexEngine& operator=(const IndexEngine&) = delete;

    /**
     * @brief Initializes the index with a small starting table (4 buckets = 256 B).
     *
     * @param pool          Caller-owned MemoryPool (must outlive IndexEngine).
     * @param maxActiveKeys Logical upper limit on active keys.
     * @param maxIndexPages Maximum total buckets allowed (primary + overflow).
     */
    std::error_code init(MemoryPool* pool, uint16_t maxActiveKeys, uint16_t maxIndexPages) noexcept;

    /**
     * @brief Releases all primary and overflow buckets back to the MemoryPool.
     */
    void clear() noexcept;

    /**
     * @brief Looks up a key by hash/length/tag and verifies full key equality via @p matcher.
     *
     * @param outEntry Receives a copy of the matching entry on success.
     * @return True if the key was found.
     */
    bool find(KeyHash hash, const uint8_t* key, KeyLength keyLen, uint8_t tag,
              KeyMatchCallback matcher, void* userData, IndexEntry& outEntry) noexcept;

    /**
     * @brief Inserts or updates an entry (matching full key via @p matcher when colliding).
     *
     * @param outReplacedOffset Optionally receives previous log offset if updating an existing key.
     * @param outWasUpdate      Optionally set to true if an existing key was updated.
     */
    std::error_code upsert(const IndexEntry& entry, const uint8_t* key,
                           KeyMatchCallback matcher, void* userData,
                           LogOffset* outReplacedOffset = nullptr,
                           bool* outWasUpdate = nullptr) noexcept;

    /**
     * @brief Inserts an entry directly without key comparison (used only during trusted
     *        checkpoint load or compaction where uniqueness is already guaranteed).
     */
    std::error_code insertRaw(const IndexEntry& entry) noexcept;

    /**
     * @brief Removes an entry matching @p key and releases empty overflow buckets.
     *
     * @param outRemovedOffset Optionally receives log offset of removed entry.
     * @return True if the entry existed and was removed.
     */
    bool remove(KeyHash hash, const uint8_t* key, KeyLength keyLen, uint8_t tag,
                KeyMatchCallback matcher, void* userData,
                LogOffset* outRemovedOffset = nullptr) noexcept;

    /**
     * @brief Iterates over every occupied entry in the index.
     */
    void forEach(IndexVisitor visitor, void* userData) const noexcept;

    /**
     * @brief Marks whether the index has entered low-memory fallback mode.
     */
    void setFallbackMode(bool active) noexcept { stats_.fallbackMode = active; }

    /**
     * @brief Increments fallback lookup counter.
     */
    void recordFallbackLookup() noexcept { ++stats_.fallbackLookups; }

    /**
     * @brief Returns current index telemetry snapshot.
     */
    IndexStats stats() const noexcept { return stats_; }

    /**
     * @brief Returns number of live indexed keys.
     */
    uint32_t size() const noexcept { return stats_.activeKeys; }

private:
    SlotIndex bucketIndexForHash(KeyHash hash) const noexcept;
    IndexBucket* getPrimaryBucket(SlotIndex idx) const noexcept;
    IndexBucket* getOverflowBucket(SlotIndex idx) const noexcept;
    IndexBucket* allocatePrimaryBucket(SlotIndex& outIdx) noexcept;
    SlotIndex allocateOverflowBucket() noexcept;
    void freeOverflowBucket(SlotIndex idx) noexcept;
    void trySplit() noexcept;
    bool appendEntryToChain(SlotIndex primaryIdx, const IndexEntry& entry) noexcept;
    void compactChainAfterErase(IndexBucket* bucket, uint8_t slotPos, SlotIndex parentPrimaryIdx) noexcept;
    void trimEmptyOverflow(SlotIndex primaryIdx) noexcept;

    MemoryPool* pool_ = nullptr;
    uint16_t maxActiveKeys_ = 64;
    uint16_t maxBuckets_ = 32;

    IndexBucket** primaryChunks_[kMaxPrimaryChunks]{};
    IndexBucket** overflowChunks_[kMaxOverflowChunks]{};
    uint16_t overflowCount_ = 0;
    SlotIndex overflowFreeHead_ = kInvalidSlot;

    uint16_t primaryCount_ = 0;
    uint16_t splitPtr_ = 0;
    uint8_t  level_ = 0;
    IndexStats stats_{};
};

} // namespace smartkv

#endif // SMARTKV_INDEX_ENGINE_H
