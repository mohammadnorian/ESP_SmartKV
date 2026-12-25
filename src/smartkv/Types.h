/**
 * @file Types.h
 * @brief Core fixed-width types, platform detection macros, Result wrapper, and statistics structures for SmartKV.
 *
 * All identifiers are sized explicitly for 32-bit microcontrollers (ESP8266 primary, ESP32 secondary)
 * to keep RAM usage predictable and minimal.
 */

#ifndef SMARTKV_TYPES_H
#define SMARTKV_TYPES_H

#include <cstddef>
#include <cstdint>
#include <system_error>
#include <type_traits>
#include <utility>

// ---------------------------------------------------------------------------
// Platform detection
// ---------------------------------------------------------------------------
#if defined(ESP32) || defined(ARDUINO_ARCH_ESP32) || defined(SKV_PLATFORM_ESP32)
#  ifndef SKV_TARGET_ESP32
#    define SKV_TARGET_ESP32 1
#  endif
#elif defined(ESP8266) || defined(ARDUINO_ARCH_ESP8266) || defined(SKV_PLATFORM_ESP8266)
#  ifndef SKV_TARGET_ESP8266
#    define SKV_TARGET_ESP8266 1
#  endif
#else
#  ifndef SKV_TARGET_NATIVE
#    define SKV_TARGET_NATIVE 1
#  endif
#endif

#if defined(ARDUINO)
#  define SKV_HAS_ARDUINO 1
#endif

namespace smartkv {

// ---------------------------------------------------------------------------
// Fixed-width domain aliases (sized carefully for ESP8266 RAM efficiency)
// ---------------------------------------------------------------------------

/** @brief 32-bit non-cryptographic key hash (xxHash32). */
using KeyHash = uint32_t;

/** @brief 16-bit key length in bytes (default cap is much lower via Config). */
using KeyLength = uint16_t;

/** @brief 32-bit value payload length in bytes. */
using ValueLength = uint32_t;

/** @brief 32-bit byte offset inside an active storage log file (up to 4 GiB). */
using LogOffset = uint32_t;

/** @brief 32-bit monotonic record sequence number (> 4 billion writes). */
using SequenceNumber = uint32_t;

/** @brief 16-bit storage generation identifier for safe compaction & checkpoints. */
using GenerationId = uint16_t;

/** @brief 16-bit serialized data type identifier. */
using TypeId = uint16_t;

/** @brief 8-bit format/codec version identifier. */
using FormatVersion = uint8_t;

/** @brief 32-bit CRC32 integrity checksum. */
using Checksum = uint32_t;

/** @brief 16-bit bucket or cache-node index (0xFFFF reserved as invalid). */
using SlotIndex = uint16_t;

/** @brief Sentinel value indicating an invalid 16-bit slot/bucket index. */
inline constexpr SlotIndex kInvalidSlot = 0xFFFFu;

/** @brief Sentinel value indicating an invalid log offset. */
inline constexpr LogOffset kInvalidOffset = 0xFFFFFFFFu;

// ---------------------------------------------------------------------------
// Non-owning byte view (avoids std::span which requires C++20)
// ---------------------------------------------------------------------------

/**
 * @brief Lightweight read-only view over a contiguous byte buffer.
 */
struct ByteSpan {
    const uint8_t* data = nullptr; /**< Pointer to first byte (may be null if size == 0). */
    size_t size = 0;               /**< Number of accessible bytes. */

    constexpr ByteSpan() noexcept = default;
    constexpr ByteSpan(const uint8_t* ptr, size_t len) noexcept : data(ptr), size(len) {}

    constexpr bool empty() const noexcept { return size == 0 || data == nullptr; }
};

/**
 * @brief Lightweight mutable view over a contiguous byte buffer.
 */
struct MutableByteSpan {
    uint8_t* data = nullptr; /**< Pointer to first byte (may be null if size == 0). */
    size_t size = 0;         /**< Capacity in bytes. */

    constexpr MutableByteSpan() noexcept = default;
    constexpr MutableByteSpan(uint8_t* ptr, size_t len) noexcept : data(ptr), size(len) {}

    constexpr bool empty() const noexcept { return size == 0 || data == nullptr; }
};

/**
 * @brief Describes a single raw key-value item for single-handle batch write operations.
 */
struct BatchWriteItem {
    const char* key = nullptr;            /**< Null-terminated key string. */
    ByteSpan value{};                     /**< Raw value payload bytes. */
    TypeId typeId = 0x0011u;              /**< Serialized TypeId metadata (default: kBlob). */
    FormatVersion typeVersion = 1u;       /**< Format version tag. */
};

/**
 * @brief Streaming callback invoked by forEachKey() (zero heap allocation).
 *
 * @param key      Null-terminated key string (valid only for the duration of the callback).
 * @param valueLen Serialized payload size in bytes.
 * @param typeId   Stored TypeId metadata.
 * @param userData Opaque caller-provided context pointer.
 * @return True to continue iteration, false to stop early.
 */
using KeyListVisitor = bool (*)(const char* key, ValueLength valueLen, TypeId typeId, void* userData);

/**
 * @brief Zero-allocation streaming callback invoked per chunk by streamValue().
 *
 * @param chunk     Pointer to current chunk bytes (valid only during the callback).
 * @param chunkLen  Number of bytes in @p chunk.
 * @param offset    Byte offset of @p chunk within the complete logical value.
 * @param totalSize Total logical byte length of the value.
 * @param userData  Opaque caller-provided context pointer.
 * @return True to continue streaming, false to stop early.
 */
using ValueChunkVisitor = bool (*)(const uint8_t* chunk, size_t chunkLen,
                                    size_t offset, size_t totalSize, void* userData);

// ---------------------------------------------------------------------------
// Lightweight C++17 Result<T> (replacement for C++23 std::expected, no exceptions)
// ---------------------------------------------------------------------------

/**
 * @brief Compact value-or-error return type using std::error_code without exceptions.
 *
 * @tparam T Value type held on success. Should be small/movable to avoid unnecessary copies.
 * @note For hot paths prefer out-parameter overloads returning std::error_code directly.
 */
template <typename T>
class Result {
public:
    /** @brief Constructs a successful result holding @p value. */
    Result(T value) noexcept(std::is_nothrow_move_constructible<T>::value)
        : value_(std::move(value)), error_() {}

    /** @brief Constructs a failed result holding @p ec. */
    Result(std::error_code ec) noexcept : value_(), error_(ec) {}

    /** @brief Returns true if the operation succeeded (no error). */
    explicit operator bool() const noexcept { return !error_; }

    /** @brief Returns true if the operation succeeded. */
    bool ok() const noexcept { return !error_; }

    /** @brief Returns the error code (empty/success on ok()). */
    std::error_code error() const noexcept { return error_; }

    /** @brief Accesses the stored value (valid only when ok() is true). */
    T& value() & noexcept { return value_; }
    const T& value() const& noexcept { return value_; }
    T&& value() && noexcept { return std::move(value_); }

private:
    T value_{};
    std::error_code error_{};
};

// ---------------------------------------------------------------------------
// Module identifiers (shared by logging and diagnostics)
// ---------------------------------------------------------------------------

/**
 * @brief Identifies each SmartKV subsystem for logging and per-module filtering.
 */
enum class ModuleId : uint8_t {
    Core = 0,          /**< Public API and initialization lifecycle. */
    Filesystem = 1,    /**< Filesystem adapter operations. */
    Storage = 2,       /**< Append-only log, records, and recovery. */
    Index = 3,         /**< Linear Hashing index engine. */
    Cache = 4,         /**< TinyLFU + LRU cache engine. */
    Memory = 5,        /**< Slab/pool memory manager. */
    Serialization = 6, /**< C++17 codecs and type serialization. */
    Checkpoint = 7,    /**< Index checkpoint load/save. */
    Compaction = 8,    /**< Two-generation safe compaction. */
    Error = 9,         /**< Error reporting utilities. */
    Diagnostics = 10,  /**< Persistent rotating diagnostic log. */
    Count = 11         /**< Total number of module entries. */
};

/** @brief Returns the short static ASCII tag for @p module. */
inline const char* moduleTag(ModuleId module) noexcept {
    switch (module) {
        case ModuleId::Core:          return "SKV";
        case ModuleId::Filesystem:    return "SKV.FS";
        case ModuleId::Storage:       return "SKV.STG";
        case ModuleId::Index:         return "SKV.IDX";
        case ModuleId::Cache:         return "SKV.CCH";
        case ModuleId::Memory:        return "SKV.MEM";
        case ModuleId::Serialization: return "SKV.SER";
        case ModuleId::Checkpoint:    return "SKV.CKP";
        case ModuleId::Compaction:    return "SKV.CMP";
        case ModuleId::Error:         return "SKV.ERR";
        case ModuleId::Diagnostics:   return "SKV.LOG";
        default:                      return "SKV";
    }
}

// ---------------------------------------------------------------------------
// Runtime statistics structures
// ---------------------------------------------------------------------------

/**
 * @brief Memory pool and internal allocation telemetry.
 */
struct MemoryStats {
    uint32_t currentBytes = 0;         /**< Bytes currently leased from internal pools. */
    uint32_t peakBytes = 0;            /**< Peak bytes leased simultaneously. */
    uint32_t pageAllocatedBytes = 0;   /**< Total RAM occupied by live slab pages. */
    uint32_t indexBytes = 0;           /**< Bytes attributed to the IndexEngine. */
    uint32_t cacheBytes = 0;           /**< Bytes attributed to the CacheEngine. */
    uint16_t allocatedPages = 0;       /**< Currently allocated slab pages across all classes. */
    uint16_t freeSlots = 0;            /**< Currently free slots across all live pages. */
    uint32_t allocationFailures = 0;   /**< Count of failed internal allocations. */
    uint32_t pressureEvents = 0;       /**< Count of low-memory reclamation triggers. */
    uint32_t effectiveIndexLimit = 0;  /**< Current dynamic Index ceiling (includes borrowed slack). */
    uint32_t effectiveCacheLimit = 0;  /**< Current dynamic Cache ceiling (includes borrowed slack). */
    uint32_t borrowedToCacheBytes = 0; /**< Bytes currently lent from Index slack to Cache. */
    uint32_t borrowedToIndexBytes = 0; /**< Bytes currently lent from Cache slack to Index. */
    uint32_t rebalanceEvents = 0;      /**< Number of dynamic borrow/reclaim adjustments performed. */
};

/**
 * @brief TinyLFU + LRU cache telemetry.
 */
struct CacheStats {
    uint32_t hits = 0;                 /**< Cache hit count. */
    uint32_t misses = 0;               /**< Cache miss count. */
    uint32_t evictions = 0;            /**< Entries evicted due to capacity/memory limits. */
    uint32_t admissionRejections = 0;  /**< Incoming entries rejected by TinyLFU policy. */
    uint32_t bypasses = 0;             /**< Lookups/writes bypassing cache (e.g. value too large). */
    uint32_t agingEvents = 0;          /**< Frequency sketch halving/aging cycles executed. */
    uint16_t currentEntries = 0;       /**< Current number of cached items. */
    uint32_t currentBytes = 0;         /**< Current bytes occupied by cached keys and values. */
};

/**
 * @brief Index engine telemetry.
 */
struct IndexStats {
    uint32_t activeKeys = 0;           /**< Number of live indexed keys. */
    uint16_t bucketCount = 0;          /**< Total primary + overflow buckets allocated. */
    uint16_t primaryBuckets = 0;       /**< Linear hashing primary bucket table length. */
    uint16_t overflowBuckets = 0;      /**< Overflow chain buckets allocated. */
    uint32_t splits = 0;               /**< Number of linear hash bucket splits performed. */
    uint32_t collisions = 0;           /**< Hash collisions resolved via full key comparison. */
    uint32_t fallbackLookups = 0;      /**< Full-log fallback lookups performed. */
    bool     fallbackMode = false;     /**< True if index could not fit all active keys. */
};

/**
 * @brief Storage engine and recovery telemetry.
 */
struct StorageStats {
    uint32_t putCount = 0;             /**< Successful write/update operations. */
    uint32_t getCount = 0;             /**< Successful read operations. */
    uint32_t removeCount = 0;          /**< Successful delete (tombstone) operations. */
    uint32_t activeLogSize = 0;        /**< Current byte size of active append-only log. */
    uint32_t deadBytesEstimate = 0;    /**< Estimated stale/tombstone bytes awaiting compaction. */
    uint32_t compactions = 0;          /**< Completed compaction runs. */
    uint32_t lastCompactionMs = 0;     /**< Duration of last compaction in milliseconds. */
    uint32_t checkpoints = 0;          /**< Completed checkpoint saves. */
    uint32_t recoveredRecords = 0;     /**< Valid records replayed on last initialization. */
    uint32_t skippedCorruptRecords = 0;/**< Incomplete/corrupt records ignored during recovery. */
    uint32_t skippedDuplicateWrites = 0;/**< Flash writes skipped because value was unchanged. */
    uint32_t compressedWrites = 0;     /**< Records/blobs saved with RLE compression. */
    uint32_t compressionBytesSaved = 0;/**< Total flash bytes saved by RLE compression. */
    uint32_t externalBlobsWritten = 0; /**< Large values transparently offloaded to blob_<id>.bin. */
    uint16_t activeGeneration = 0;     /**< Current active data log generation ID. */
    uint32_t nextSequence = 1;         /**< Next monotonic record sequence number. */
};

/**
 * @brief Persistent diagnostic logger telemetry.
 */
struct DiagnosticsStats {
    uint32_t writtenEntries = 0;       /**< Entries written to the persistent log file. */
    uint32_t droppedEntries = 0;       /**< Entries skipped due to filter/disabled/failure. */
    uint32_t rotations = 0;            /**< Log file rotation count. */
    uint32_t writeFailures = 0;        /**< Internal persistent-logging failure counter. */
    uint32_t currentFileSize = 0;      /**< Current byte size of active diagnostic log file. */
};

/**
 * @brief Aggregated snapshot of all SmartKV subsystem statistics.
 */
struct EngineStats {
    MemoryStats memory;
    CacheStats cache;
    IndexStats index;
    StorageStats storage;
    DiagnosticsStats diagnostics;
};

} // namespace smartkv

#endif // SMARTKV_TYPES_H
