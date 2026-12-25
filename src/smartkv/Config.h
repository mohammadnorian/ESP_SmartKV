/**
 * @file Config.h
 * @brief Centralized configuration structures, platform presets, and validation for SmartKV.
 *
 * Every memory, index, cache, storage, and diagnostic limit is explicitly bounded and
 * validated during SmartKV::begin(). Configured memory budgets are NOT eagerly allocated
 * upfront; allocations grow incrementally only as required.
 */

#ifndef SMARTKV_CONFIG_H
#define SMARTKV_CONFIG_H

#include <cstdint>
#include <system_error>

#include "smartkv/Error.h"
#include "smartkv/Logging.h"
#include "smartkv/Types.h"

namespace smartkv {

/**
 * @brief Low-memory pressure handling strategy (2 values -> fits in 1 bit).
 */
enum class LowMemoryPolicy : uint8_t {
    EvictAndFallback = 0, /**< Evict cache, release empty pages, fall back to direct flash reads. */
    StrictBudget = 1      /**< Reject new cache/index growth with error once hard limit is hit. */
};

/**
 * @brief Cache admission policy used alongside LRU eviction (2 values -> fits in 1 bit).
 */
enum class CachePolicy : uint8_t {
    TinyLFU = 0, /**< 4-bit Count-Min Sketch frequency admission + LRU eviction (recommended). */
    LRU = 1      /**< Classic LRU admission and eviction (always admits new entries). */
};

/**
 * @brief Persistent storage engine configuration (32 B on 32-bit targets; zero holes).
 *
 * Fields are ordered largest-to-smallest alignment; all 8 booleans share 1 byte and
 * compactionDeadPercent (10..90) uses 7 bits.
 */
struct StorageConfig {
    const char* baseDir;                      /**< Directory/prefix for SmartKV files on LittleFS. */
    uint32_t maxValueSize;                    /**< Maximum serialized value payload size in bytes. */
    uint32_t maxLogSize;                      /**< Active log byte threshold triggering compaction/error. */
    uint32_t minCompactionLogSize;            /**< Minimum log bytes before auto-compaction can run. */
    uint32_t externalBlobThreshold;           /**< Values >= this size offload to blob_<id>.bin (0 = disabled). */
    uint16_t maxActiveKeys;                   /**< Logical cap on active keys in normal operation. */
    uint16_t maxKeyLength;                    /**< Maximum key length in bytes (1..512). */
    uint16_t checkpointInterval;              /**< Writes between automatic checkpoints (0 = manual). */
    uint16_t compressMinSize;                 /**< Minimum value size before attempting RLE compression. */
    uint16_t maxBatchOperations;              /**< Maximum operations permitted in a single batch call. */
    bool readOnly : 1;                        /**< Open in read-only mode (rejects all mutating operations). */
    bool autoCompaction : 1;                  /**< Automatically compact when dead bytes exceed threshold. */
    bool keepLogHandleOpen : 1;               /**< Retain active read handle between calls. */
    bool autoRecover : 1;                     /**< Truncate/skip trailing incomplete records on startup. */
    bool flushOnWrite : 1;                    /**< Flush appended record before returning from put/remove. */
    bool skipUnchangedWrites : 1;             /**< Skip flash append when key already holds identical value & type. */
    bool deferredMaintenance : 1;             /**< Defer auto checkpoint/compaction until SmartKV::tick(). */
    bool enableCompression : 1;               /**< Zero-RAM PackBits RLE compression when strictly smaller. */
    uint8_t compactionDeadPercent : 7;        /**< Dead-byte percentage (10..90) triggering auto-compaction. */

    StorageConfig() noexcept
        : baseDir("/smartkv"),
          maxValueSize(2048u),
          maxLogSize(32768u),
          minCompactionLogSize(2048u),
          externalBlobThreshold(512u),
          maxActiveKeys(64u),
          maxKeyLength(64u),
          checkpointInterval(32u),
          compressMinSize(64u),
          maxBatchOperations(16u),
          readOnly(false),
          autoCompaction(true),
          keepLogHandleOpen(false),
          autoRecover(true),
          flushOnWrite(true),
          skipUnchangedWrites(true),
          deferredMaintenance(false),
          enableCompression(true),
          compactionDeadPercent(40u) {}
};

/**
 * @brief Internal slab/pool memory manager budget configuration (24 B on 32-bit targets).
 */
struct MemoryConfig {
    uint32_t maxTotalBytes;                   /**< Hard upper bound for all internal SmartKV allocations. */
    uint32_t maxIndexBytes;                   /**< Hard upper bound for Linear Hashing index pages. */
    uint32_t maxCacheBytes;                   /**< Hard upper bound for pooled cache data & metadata. */
    uint16_t maxTotalPages;                   /**< Maximum live slab pages across all size classes. */
    uint16_t maxIndexPages;                   /**< Maximum index bucket pages. */
    uint16_t scratchBufferSize;               /**< Temporary streaming read/write chunk size. */
    uint16_t minIndexReserveBytes;            /**< Minimum Index headroom protected from Cache borrowing. */
    uint16_t rebalanceCooldown;               /**< Allocations to skip before retrying failed reclaim. */
    bool releaseEmptyPages : 1;               /**< Immediately free slab pages when all slots become free. */
    bool compactPages : 1;                    /**< Use smaller slab pages (saves RAM in <= 2 KB budgets). */
    bool enforceHardPageLimit : 1;            /**< Hard-cap real heap page bytes (incl. 16 B headers). */
    bool adaptiveBalancing : 1;               /**< Dynamically borrow unused budget between Index and Cache. */
    bool sharePool : 1;                       /**< Share one MemoryPool safely across live SmartKV instances. */
    LowMemoryPolicy lowMemoryPolicy : 1;      /**< Action on memory pressure (2 values -> 1 bit). */

    MemoryConfig() noexcept
        : maxTotalBytes(8192u),
          maxIndexBytes(2048u),
          maxCacheBytes(4096u),
          maxTotalPages(64u),
          maxIndexPages(24u),
          scratchBufferSize(128u),
          minIndexReserveBytes(256u),
          rebalanceCooldown(16u),
          releaseEmptyPages(true),
          compactPages(false),
          enforceHardPageLimit(false),
          adaptiveBalancing(true),
          sharePool(true),
          lowMemoryPolicy(LowMemoryPolicy::EvictAndFallback) {}
};

/**
 * @brief TinyLFU + LRU cache engine configuration (flags packed into 1 byte).
 */
struct CacheConfig {
    uint32_t maxBytes;                        /**< Maximum total cached key+value bytes (byte limit). */
    uint16_t maxEntries;                      /**< Maximum number of cached items (entry limit). */
    uint16_t maxCachedValueSize;              /**< Values larger than this bypass the cache. */
    uint16_t frequencySketchWidth;            /**< Counters per row in 4-bit CMS (power of two, >= 16). */
    uint16_t agingInterval;                   /**< Access count between 4-bit frequency halving cycles. */
    bool enabled : 1;                         /**< Enable or disable intelligent RAM cache. */
    CachePolicy policy : 1;                   /**< Admission/eviction policy (2 values -> 1 bit). */
    bool bypassLargeValues : 1;               /**< Skip caching values exceeding maxCachedValueSize. */

    CacheConfig() noexcept
        : maxBytes(2048u),
          maxEntries(24u),
          maxCachedValueSize(128u),
          frequencySketchWidth(64u),
          agingInterval(256u),
          enabled(true),
          policy(CachePolicy::TinyLFU),
          bypassLargeValues(true) {}
};

/**
 * @brief Diagnostics and telemetry collection switches (exact 1 byte).
 */
struct DiagnosticsConfig {
    bool collectStats : 1;                    /**< Track operation counts, cache ratios, and memory stats. */
    bool trackPeakMemory : 1;                 /**< Track peak leased bytes in MemoryPool. */

    DiagnosticsConfig() noexcept : collectStats(true), trackPeakMemory(true) {}
};
static_assert(sizeof(DiagnosticsConfig) == 1u, "DiagnosticsConfig must be 1 byte");
#if INTPTR_MAX == INT32_MAX
static_assert(sizeof(StorageConfig) == 32u, "StorageConfig must remain 32 bytes on 32-bit targets");
static_assert(sizeof(MemoryConfig) == 24u, "MemoryConfig must remain 24 bytes on 32-bit targets");
static_assert(sizeof(CacheConfig) == 16u, "CacheConfig must remain 16 bytes on 32-bit targets");
#endif

/**
 * @brief Complete SmartKV engine configuration bundle.
 */
struct Config {
    StorageConfig storage{};
    MemoryConfig memory{};
    CacheConfig cache{};
    LogConfig logging{};
    DiagnosticsConfig diagnostics{};

    /**
     * @brief Returns a RAM-conservative preset tuned for ESP8266 (~40 KB usable heap).
     */
    static Config esp8266Default() noexcept {
        Config cfg{};
        cfg.storage.maxActiveKeys = 64;
        cfg.storage.maxKeyLength = 48;
        cfg.storage.maxValueSize = 2048;
        cfg.storage.maxLogSize = 32768;
        cfg.storage.checkpointInterval = 32;
        cfg.storage.minCompactionLogSize = 2048;
        cfg.storage.keepLogHandleOpen = true; // 57x faster reads on real ESP8266 LittleFS (201 us vs 11.5 ms)!
        cfg.storage.enableCompression = true;    // Benchmarked 2.45x faster writes & 45% smaller log on JSON!
        cfg.storage.compressMinSize = 64;
        cfg.storage.externalBlobThreshold = 0;   // INLINE beats EXT512 by 5x-7x on reads & 2.5x on updates!
                                                 // Set >= 4096/8192 manually only for huge rare blobs.

        cfg.memory.maxTotalBytes = 6144;
        cfg.memory.maxIndexBytes = 2048;
        cfg.memory.maxCacheBytes = 2560;
        cfg.memory.maxTotalPages = 48;
        cfg.memory.maxIndexPages = 20;
        cfg.memory.scratchBufferSize = 128;
        cfg.memory.compactPages = true; // Cuts empty slab slot waste observed in real ESP8266 benchmark!

        cfg.cache.enabled = true;
        cfg.cache.maxEntries = 16;
        cfg.cache.maxBytes = 1536;
        cfg.cache.maxCachedValueSize = 96;
        cfg.cache.frequencySketchWidth = 64;
        cfg.cache.agingInterval = 256;
        return cfg;
    }

    /**
     * @brief Returns a higher-throughput preset tuned for ESP32.
     */
    static Config esp32Default() noexcept {
        Config cfg{};
        cfg.storage.maxActiveKeys = 256;
        cfg.storage.maxKeyLength = 64;
        cfg.storage.maxValueSize = 8192;
        cfg.storage.maxLogSize = 131072;
        cfg.storage.checkpointInterval = 64;
        cfg.storage.minCompactionLogSize = 4096;
        cfg.storage.keepLogHandleOpen = false;
        cfg.storage.enableCompression = true;
        cfg.storage.compressMinSize = 64;
        cfg.storage.externalBlobThreshold = 0;   // Set e.g. 8192 manually for huge rarely-updated blobs.

        cfg.memory.maxTotalBytes = 32768;
        cfg.memory.maxIndexBytes = 8192;
        cfg.memory.maxCacheBytes = 16384;
        cfg.memory.maxTotalPages = 192;
        cfg.memory.maxIndexPages = 64;
        cfg.memory.scratchBufferSize = 256;

        cfg.cache.enabled = true;
        cfg.cache.maxEntries = 64;
        cfg.cache.maxBytes = 12288;
        cfg.cache.maxCachedValueSize = 256;
        cfg.cache.frequencySketchWidth = 128;
        cfg.cache.agingInterval = 512;
        return cfg;
    }

    /**
     * @brief Returns the recommended default preset for the current compilation target.
     */
    static Config platformDefault() noexcept {
#if defined(SKV_TARGET_ESP32)
        return esp32Default();
#else
        return esp8266Default();
#endif
    }

    /**
     * @brief Builds a validated Config tailored to a hard MemoryPool byte ceiling (e.g. 1024 B).
     *
     * Automatically enables compact slab pages and adaptive Index<->Cache borrowing so
     * ultra-low-RAM ESP8266 budgets remain functional without wasting idle page slots.
     *
     * @param maxPoolBytes Hard maximum bytes allowed in MemoryPool (>= 512).
     * @param enableCache  Enable TinyLFU+LRU cache when budget permits (> 768 B).
     */
    static Config withRamBudget(uint32_t maxPoolBytes, bool enableCache = true) noexcept {
        Config cfg = platformDefault();
        if (maxPoolBytes < 512u) {
            maxPoolBytes = 512u;
        }
        cfg.memory.maxTotalBytes = maxPoolBytes;
        cfg.memory.releaseEmptyPages = true;
        cfg.memory.adaptiveBalancing = true;
        cfg.memory.compactPages = (maxPoolBytes <= 2048u);
        cfg.memory.enforceHardPageLimit = (maxPoolBytes <= 2048u);
        cfg.memory.rebalanceCooldown = 16u;

        if (maxPoolBytes <= 768u || !enableCache) {
            // Ultra-minimal index-only mode: maximizes active key capacity inside tight budgets.
            cfg.memory.maxIndexBytes = maxPoolBytes - 96u;
            cfg.memory.maxCacheBytes = 0u;
            cfg.memory.minIndexReserveBytes = 256u;
            cfg.memory.scratchBufferSize = 64u;
            cfg.memory.maxTotalPages = static_cast<uint16_t>((maxPoolBytes <= 1024u) ? 12u : 24u);
            cfg.memory.maxIndexPages = static_cast<uint16_t>((maxPoolBytes <= 1024u) ? 8u : 16u);
            cfg.cache.enabled = false;
            cfg.storage.maxActiveKeys = static_cast<uint16_t>((maxPoolBytes <= 1024u) ? 32u : 64u);
            cfg.storage.maxKeyLength = 32u;
            cfg.storage.maxValueSize = (maxPoolBytes <= 1024u) ? 512u : 1024u;
            return cfg;
        }

        if (maxPoolBytes <= 1536u) {
            // Balanced micro-budget (ideal for 1024 B hard pool cap with tiny TinyLFU cache).
            cfg.memory.maxIndexBytes = (maxPoolBytes * 50u) / 100u; // 512 B at 1024 B
            cfg.memory.maxCacheBytes = (maxPoolBytes * 40u) / 100u; // 409 B at 1024 B
            cfg.memory.minIndexReserveBytes = 256u;
            cfg.memory.scratchBufferSize = 64u;
            cfg.memory.maxTotalPages = 16u;
            cfg.memory.maxIndexPages = 6u;

            cfg.cache.enabled = true;
            cfg.cache.policy = CachePolicy::TinyLFU;
            cfg.cache.maxEntries = 4u;                              // 80 B nodes_
            cfg.cache.frequencySketchWidth = 16u;                   // 32 B 4-bit sketch
            cfg.cache.maxBytes = (cfg.memory.maxCacheBytes > 160u)
                ? (cfg.memory.maxCacheBytes - 160u)                 // ~249 B payload at 1024 B
                : 64u;
            cfg.cache.maxCachedValueSize = 64u;
            cfg.cache.agingInterval = 64u;

            cfg.storage.maxActiveKeys = 24u;
            cfg.storage.maxKeyLength = 32u;
            cfg.storage.maxValueSize = 512u;
            return cfg;
        }

        // General proportional scaling for budgets > 1536 B.
        uint32_t idxBytes = (maxPoolBytes * 30u) / 100u;
        uint32_t cchBytes = (maxPoolBytes * 55u) / 100u;
        if (idxBytes < 512u) idxBytes = 512u;
        if (idxBytes > maxPoolBytes - 256u) idxBytes = maxPoolBytes - 256u;
        if (cchBytes > maxPoolBytes) cchBytes = maxPoolBytes;

        cfg.memory.maxIndexBytes = idxBytes;
        cfg.memory.maxCacheBytes = cchBytes;
        cfg.memory.minIndexReserveBytes = 256u;
        cfg.memory.scratchBufferSize = (maxPoolBytes <= 4096u) ? 64u : 128u;
        cfg.memory.maxTotalPages = static_cast<uint16_t>(maxPoolBytes / 96u);
        if (cfg.memory.maxTotalPages < 16u) cfg.memory.maxTotalPages = 16u;
        if (cfg.memory.maxTotalPages > 256u) cfg.memory.maxTotalPages = 256u;
        cfg.memory.maxIndexPages = static_cast<uint16_t>(idxBytes / 64u);
        if (cfg.memory.maxIndexPages < 8u) cfg.memory.maxIndexPages = 8u;

        cfg.cache.enabled = true;
        cfg.cache.policy = CachePolicy::TinyLFU;
        uint16_t entries = static_cast<uint16_t>(cchBytes / 96u);
        if (entries < 4u) entries = 4u;
        if (entries > 64u) entries = 64u;
        cfg.cache.maxEntries = entries;
        cfg.cache.frequencySketchWidth = (entries <= 8u) ? 16u : ((entries <= 24u) ? 64u : 128u);
        const uint32_t metaEst = static_cast<uint32_t>(entries) * 20u +
                                 static_cast<uint32_t>(cfg.cache.frequencySketchWidth) * 2u;
        cfg.cache.maxBytes = (cchBytes > metaEst + 64u) ? (cchBytes - metaEst) : 64u;
        cfg.cache.maxCachedValueSize = (maxPoolBytes <= 4096u) ? 64u : 128u;
        return cfg;
    }

    /**
     * @brief Ultra-low-RAM preset aiming to keep TOTAL SmartKV footprint (structs + heap pages)
     *        within ~2048 bytes on ESP8266.
     *
     * Disables RAM cache, uses compact slab pages, enforces the hard page-header ceiling,
     * and gracefully falls back to direct LittleFS reads when key count exceeds the index cap.
     */
    static Config ultraLowRam(uint32_t maxPoolBytes = 640u) noexcept {
        Config cfg = withRamBudget(maxPoolBytes < 512u ? 512u : maxPoolBytes, /*enableCache=*/false);
        cfg.memory.compactPages = true;
        cfg.memory.enforceHardPageLimit = true;
        cfg.memory.maxIndexBytes = cfg.memory.maxTotalBytes;
        cfg.memory.minIndexReserveBytes = 256u;
        cfg.memory.maxCacheBytes = 0u;
        cfg.memory.scratchBufferSize = 64u;
        cfg.memory.rebalanceCooldown = 24u;
        cfg.cache.enabled = false;
        cfg.storage.maxActiveKeys = 32u;
        cfg.storage.maxKeyLength = 32u;
        cfg.storage.maxValueSize = 512u;
        cfg.storage.keepLogHandleOpen = false;
#if SKV_ENABLE_PERSISTENT_LOG
        cfg.logging.persistentEnabled = false;
#endif
        return cfg;
    }
};

/**
 * @brief Validates a Config struct before engine initialization.
 *
 * @param cfg Configuration to validate.
 * @return Empty std::error_code on success, or a specific configuration ErrorCode.
 */
inline std::error_code validateConfig(const Config& cfg) noexcept {
    if (cfg.storage.baseDir == nullptr || cfg.storage.baseDir[0] == '\0') {
        return make_error_code(ErrorCode::InvalidConfiguration);
    }
    if (cfg.storage.maxActiveKeys == 0 || cfg.storage.maxKeyLength == 0 || cfg.storage.maxKeyLength > 512) {
        return make_error_code(ErrorCode::InvalidIndexConfiguration);
    }
    if (cfg.storage.maxValueSize == 0 || cfg.storage.maxLogSize < 512) {
        return make_error_code(ErrorCode::InvalidConfiguration);
    }
    if (cfg.storage.compactionDeadPercent < 10 || cfg.storage.compactionDeadPercent > 90) {
        return make_error_code(ErrorCode::InvalidConfiguration);
    }
    if (cfg.memory.maxTotalBytes < 512 || cfg.memory.maxIndexBytes < 256 ||
        cfg.memory.maxIndexBytes > cfg.memory.maxTotalBytes ||
        cfg.memory.maxCacheBytes > cfg.memory.maxTotalBytes) {
        return make_error_code(ErrorCode::InvalidMemoryBudget);
    }
    if (cfg.memory.scratchBufferSize < 32 || cfg.memory.scratchBufferSize > 1024) {
        return make_error_code(ErrorCode::InvalidMemoryBudget);
    }
    if (cfg.memory.maxTotalPages == 0 || cfg.memory.maxIndexPages == 0) {
        return make_error_code(ErrorCode::InvalidMemoryBudget);
    }
    if (cfg.cache.enabled) {
        if (cfg.cache.maxEntries == 0 || cfg.cache.maxBytes == 0 || cfg.cache.maxCachedValueSize == 0) {
            return make_error_code(ErrorCode::InvalidCacheConfiguration);
        }
        if (cfg.cache.maxBytes > cfg.memory.maxCacheBytes) {
            return make_error_code(ErrorCode::InvalidCacheConfiguration);
        }
        const uint16_t w = cfg.cache.frequencySketchWidth;
        if (w < 16 || (w & static_cast<uint16_t>(w - 1)) != 0) {
            return make_error_code(ErrorCode::InvalidCacheConfiguration);
        }
    }
#if SKV_ENABLE_PERSISTENT_LOG
    if (cfg.logging.persistentEnabled) {
        if (cfg.logging.persistentPath == nullptr || cfg.logging.persistentPath[0] == '\0' ||
            cfg.logging.maxLogFileSize < 256 || cfg.logging.maxLogFiles == 0) {
            return make_error_code(ErrorCode::InvalidConfiguration);
        }
    }
#endif
    return ok();
}

} // namespace smartkv

#endif // SMARTKV_CONFIG_H
