/**
 * @file SmartKV.h
 * @brief Public facade API for the SmartKV embedded Key-Value storage engine.
 *
 * Orchestrates MemoryPool, IndexEngine, CacheEngine, StorageEngine, and Logger behind a
 * clean, predictable C++17 API using std::error_code with zero exceptions and zero RTTI.
 *
 * Multi-instance architecture:
 * - Different directories: each gets an independent SharedMount (isolated index/cache/log).
 *   When config.memory.sharePool == true (default), all live mounts share one slab MemoryPool
 *   with cooperative round-robin pressure eviction.
 * - Same directory: multiple SmartKV handles attach safely to the SAME SharedMount (single
 *   authoritative StorageEngine, IndexEngine, and CacheEngine). Concurrent writes to DIFFERENT
 *   keys succeed without conflict; simultaneous access to the exact same locked key returns
 *   ErrorCode::Busy instead of corrupting state.
 * - On ESP32, a FreeRTOS recursive mutex guards shared mount transitions and flash I/O.
 *
 * Ownership rules:
 * - The application owns the supplied IFilesystem instance and must keep it valid until
 *   every SmartKV handle using it calls end().
 * - Returned objects (std::string, std::vector, etc.) belong exclusively to the caller.
 */

#ifndef SMARTKV_SMARTKV_H
#define SMARTKV_SMARTKV_H

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <system_error>

#include "smartkv/CacheEngine.h"
#include "smartkv/Config.h"
#include "smartkv/Error.h"
#include "smartkv/Filesystem.h"
#include "smartkv/Hash.h"
#include "smartkv/IndexEngine.h"
#include "smartkv/Logging.h"
#include "smartkv/MemoryPool.h"
#include "smartkv/Serialization.h"
#include "smartkv/StorageEngine.h"
#include "smartkv/Types.h"
#include "smartkv/ValueStream.h"

namespace smartkv {

struct SharedMount;

/**
 * @brief High-performance, low-RAM Key-Value Storage Engine for ESP8266 and ESP32.
 */
class SmartKV {
public:
    SmartKV() noexcept : initialized_(false), readOnly_(false), usesSharedPool_(false) {}
    ~SmartKV() noexcept;

    SmartKV(const SmartKV&) = delete;
    SmartKV& operator=(const SmartKV&) = delete;

    // -----------------------------------------------------------------------
    // Lifecycle
    // -----------------------------------------------------------------------

    /**
     * @brief Initializes SmartKV over the caller-provided filesystem using config.storage.baseDir.
     */
    std::error_code begin(IFilesystem& fs, const Config& config = Config::platformDefault()) noexcept;

    /**
     * @brief Initializes SmartKV in @p baseDir with optional @p readOnly mode.
     *
     * Opening the same directory from multiple handles shares one coherent SharedMount safely
     * (writes to distinct keys proceed cleanly; conflicting access to a locked key returns Busy).
     * Opening different directories isolates their data while sharing one MemoryPool by default.
     */
    std::error_code begin(IFilesystem& fs,
                          const char* baseDir,
                          bool readOnly = false,
                          const Config& config = Config::platformDefault()) noexcept;

    /**
     * @brief Releases any key locks held by this handle and detaches from its SharedMount.
     *        The SharedMount and shared MemoryPool stay alive until the last handle calls end().
     */
    void end() noexcept;

    /** @brief Returns true if this handle is initialized and ready. */
    bool isReady() const noexcept { return initialized_; }

    /** @brief Returns true if this handle was opened in read-only mode. */
    bool isReadOnly() const noexcept { return readOnly_; }

    /** @brief Returns the normalized directory path bound to this handle. */
    const char* baseDir() const noexcept;

    /** @brief Returns true if this handle uses the global shared MemoryPool. */
    bool isUsingSharedPool() const noexcept { return usesSharedPool_; }

    /** @brief Returns true if another live handle is also attached to this same directory mount. */
    bool isSharingMount() const noexcept { return mountRefCount() > 1u; }

    /** @brief Returns number of live handles currently sharing this handle's directory mount. */
    uint8_t mountRefCount() const noexcept;

    /** @brief Returns the active MemoryPool* (for constructing PoolAllocator<T> containers). */
    MemoryPool* memoryPool() const noexcept { return pool_; }

    /** @brief Returns the total number of live SmartKV handles across all mounts. */
    static uint8_t activeInstances() noexcept;

    /** @brief Returns the number of currently active unique directory mounts. */
    static uint8_t activeMounts() noexcept;

    /** @brief Returns telemetry for the global shared MemoryPool. */
    static MemoryStats sharedPoolStats() noexcept;

    /** @brief Returns the active validated configuration snapshot of this handle. */
    const Config& config() const noexcept { return config_; }

    // -----------------------------------------------------------------------
    // Explicit per-key locking (for read-modify-write across multiple handles on same path)
    // -----------------------------------------------------------------------

    /**
     * @brief Acquires a non-blocking exclusive lock on @p key within this handle's mount.
     * @return Success if locked (or already owned by this handle); Busy if held by another handle.
     */
    std::error_code lockKey(const char* key) noexcept;

    /** @brief Releases an explicit lock on @p key owned by this handle. */
    void unlockKey(const char* key) noexcept;

    /** @brief Releases every key lock currently owned by this handle. */
    void unlockAllKeys() noexcept;

    /**
     * @brief RAII guard acquiring a per-key lock for the duration of a scope.
     */
    class ScopedKeyLock {
    public:
        ScopedKeyLock(SmartKV& kv, const char* key) noexcept
            : kv_(kv), key_(key), ec_(kv.lockKey(key)) {}
        ~ScopedKeyLock() noexcept {
            if (!ec_ && key_ != nullptr) {
                kv_.unlockKey(key_);
            }
        }
        ScopedKeyLock(const ScopedKeyLock&) = delete;
        ScopedKeyLock& operator=(const ScopedKeyLock&) = delete;

        bool locked() const noexcept { return !ec_; }
        std::error_code error() const noexcept { return ec_; }

    private:
        SmartKV& kv_;
        const char* key_;
        std::error_code ec_;
    };

    // -----------------------------------------------------------------------
    // Typed data operations (C++17 Serializer<T> aware)
    // -----------------------------------------------------------------------

    /** @brief Stores or logically updates a typed value under @p key. */
    template <typename T>
    std::error_code put(const char* key, const T& value) noexcept;

    /** @brief Overload accepting std::string key. */
    template <typename T>
    std::error_code put(const std::string& key, const T& value) noexcept {
        return put<T>(key.c_str(), value);
    }

#if defined(SKV_HAS_ARDUINO)
    /** @brief Overload accepting Arduino String key. */
    template <typename T>
    std::error_code put(const ::String& key, const T& value) noexcept {
        return put<T>(key.c_str(), value);
    }

    /** @brief Convenience overload storing Arduino String key and C-string value. */
    std::error_code put(const ::String& key, const char* value) noexcept {
        return put(key.c_str(), value);
    }
#endif

    /** @brief Convenience overload storing a C-string literal as TypeIds::kString. */
    std::error_code put(const char* key, const char* value) noexcept;

    /** @brief Retrieves and deserializes a typed value for @p key into @p outValue. */
    template <typename T>
    std::error_code get(const char* key, T& outValue) noexcept;

    /** @brief Overload accepting std::string key. */
    template <typename T>
    std::error_code get(const std::string& key, T& outValue) noexcept {
        return get<T>(key.c_str(), outValue);
    }

#if defined(SKV_HAS_ARDUINO)
    /** @brief Overload accepting Arduino String key. */
    template <typename T>
    std::error_code get(const ::String& key, T& outValue) noexcept {
        return get<T>(key.c_str(), outValue);
    }
#endif

    /** @brief Convenience getter returning Result<T>. */
    template <typename T>
    Result<T> get(const char* key) noexcept {
        T val{};
        const std::error_code ec = get<T>(key, val);
        if (ec) {
            return Result<T>(ec);
        }
        return Result<T>(std::move(val));
    }

    /** @brief Stores a raw binary blob under @p key. */
    std::error_code putBytes(const char* key, const uint8_t* data, size_t len,
                             TypeId typeId = TypeIds::kBlob,
                             FormatVersion typeVersion = kCodecVersion) noexcept;

    /** @brief Reads a raw binary blob into a caller-owned buffer. */
    std::error_code getBytes(const char* key, uint8_t* outBuffer, size_t outCapacity,
                             size_t& outWritten, TypeId* outTypeId = nullptr,
                             FormatVersion* outVersion = nullptr) noexcept;

    /**
     * @brief Streams a stored value in bounded stack chunks (<= 64 B) without loading it fully into RAM.
     *
     * For uncompressed inline records and uncompressed external blobs, reads and CRC-verifies
     * incrementally with zero heap allocation. Return false from @p visitor to stop early.
     */
    std::error_code streamValue(const char* key, ValueChunkVisitor visitor, void* userData,
                                size_t chunkSize = 64u) noexcept;

    /**
     * @brief Reads only bytes [@p offset .. @p offset + @p length) of a stored value.
     *
     * For uncompressed inline records and uncompressed external blobs, seeks directly on flash
     * and skips reading unrelated bytes (bypasses full-record CRC for maximum speed).
     */
    std::error_code readSlice(const char* key, size_t offset, uint8_t* outBuffer,
                              size_t length, size_t& outRead) noexcept;

    /**
     * @brief Opens a fast RAII ValueStream positioned at byte 0 of @p key's value.
     *
     * Automatically borrows available RAM strictly from SmartKV's own MemoryPool:
     * - If the value fits in 32 B inline or free pool space, preloads it in one burst
     *   (zero extra LittleFS open()/close(), O(1) pure-RAM read/peek/seek).
     * - Otherwise streams block-by-block using the largest available pool block (falling
     *   back to 32 B inline if the pool is full).
     * All borrowed pool bytes and handles are returned automatically on close() / scope exit.
     */
    ValueStream openStream(const char* key) noexcept;

#if defined(SKV_HAS_ARDUINO)
    /** @brief Overload accepting Arduino String key. */
    std::error_code streamValue(const ::String& key, ValueChunkVisitor visitor, void* userData,
                                size_t chunkSize = 64u) noexcept {
        return streamValue(key.c_str(), visitor, userData, chunkSize);
    }

    /** @brief Overload accepting Arduino String key. */
    std::error_code readSlice(const ::String& key, size_t offset, uint8_t* outBuffer,
                              size_t length, size_t& outRead) noexcept {
        return readSlice(key.c_str(), offset, outBuffer, length, outRead);
    }

    /** @brief Overload accepting Arduino String key. */
    ValueStream openStream(const ::String& key) noexcept {
        return openStream(key.c_str());
    }
#endif

    /** @brief Overload accepting std::string key. */
    ValueStream openStream(const std::string& key) noexcept {
        return openStream(key.c_str());
    }

    /** @brief Logically removes @p key via tombstone record and invalidates cache. */
    std::error_code remove(const char* key) noexcept;

    /** @brief Overload accepting std::string key. */
    std::error_code remove(const std::string& key) noexcept {
        return remove(key.c_str());
    }

#if defined(SKV_HAS_ARDUINO)
    /** @brief Overload accepting Arduino String key. */
    std::error_code remove(const ::String& key) noexcept {
        return remove(key.c_str());
    }

    /** @brief Overload accepting Arduino String key. */
    bool exists(const ::String& key) noexcept {
        return exists(key.c_str());
    }
#endif

    /** @brief Returns true if @p key exists in this handle's mount. */
    bool exists(const char* key) noexcept;

    /** @brief Returns stored payload size in bytes for @p key. */
    std::error_code getSize(const char* key, ValueLength& outSize) noexcept;

    /** @brief Clears all keys, checkpoints, and cache entries in this mount. */
    std::error_code clear() noexcept;

    // -----------------------------------------------------------------------
    // Batch operations
    // -----------------------------------------------------------------------

    /** @brief Writes multiple raw items sequentially up to maxBatchOperations. */
    std::error_code putBatch(const BatchWriteItem* items, size_t count,
                             size_t* outCompleted = nullptr) noexcept;

    // -----------------------------------------------------------------------
    // Maintenance & Integrity
    // -----------------------------------------------------------------------

    std::error_code sync() noexcept;
    std::error_code flushLogs() noexcept;
    std::error_code checkpoint() noexcept;
    std::error_code compact() noexcept;
    /** @brief Returns true if a deferred checkpoint or auto-compaction is due. */
    bool maintenanceNeeded() const noexcept;
    /** @brief Executes at most one pending maintenance task during idle loop() time. */
    std::error_code tick() noexcept;
    /** @brief Streams active keys matching optional @p prefix (zero heap allocation). */
    std::error_code forEachKey(const char* prefix, KeyListVisitor visitor, void* userData) noexcept;
    /** @brief Counts active keys matching optional @p prefix (nullptr = all keys). */
    uint32_t countKeys(const char* prefix = nullptr) noexcept;
    std::error_code verifyIntegrity(uint32_t& outValidRecords, uint32_t& outCorruptRecords) noexcept;
    EngineStats stats() const noexcept;

    // -----------------------------------------------------------------------
    // Cache controls
    // -----------------------------------------------------------------------

    void clearCache() noexcept;
    std::error_code configureCache(const CacheConfig& cacheConfig) noexcept;
    void ageCache() noexcept;
    CacheStats cacheStats() const noexcept;

    // -----------------------------------------------------------------------
    // Dynamic RAM budget & adaptive rebalancing
    // -----------------------------------------------------------------------

    /**
     * @brief Adjusts the active MemoryPool ceiling dynamically at runtime (e.g. 1024 B).
     *
     * Shrinks Cache first if current usage exceeds @p maxPoolBytes and releases empty pages.
     * Rebalances Index/Cache soft limits proportionally.
     */
    std::error_code setMemoryBudget(uint32_t maxPoolBytes) noexcept;

    /**
     * @brief Manually runs the adaptive balancer to reclaim excess Cache slack and release empty pages.
     */
    void rebalanceMemory() noexcept;

    // -----------------------------------------------------------------------
    // Logging controls
    // -----------------------------------------------------------------------

    void setLogLevel(LogLevel level) noexcept;
    void setModuleLogLevel(ModuleId module, LogLevel level) noexcept;
    void setConsoleLogging(bool enabled) noexcept;
    void setPersistentLogging(bool enabled) noexcept;
    std::error_code rotateLogs() noexcept;

    // -----------------------------------------------------------------------
    // Dedicated Error Callback Hook
    // -----------------------------------------------------------------------

    /**
     * @brief Registers a per-handle callback invoked automatically whenever an error occurs.
     *        If unset, falls back to setGlobalErrorCallback().
     */
    void setErrorCallback(ErrorCallback cb, void* userData = nullptr) noexcept {
        errorCb_ = cb;
        errorUserData_ = userData;
    }

    /** @brief Registers a global error callback shared across all SmartKV handles. */
    static void setGlobalErrorHandler(ErrorCallback cb, void* userData = nullptr) noexcept {
        setGlobalErrorCallback(cb, userData);
    }

    /** @brief Returns the last error reported by SmartKV. */
    static std::error_code lastError() noexcept { return lastReportedError(); }

    /** @brief Returns total number of errors reported since boot/clearErrorStats(). */
    static uint32_t errorCount() noexcept { return reportedErrorCount(); }

    /** @brief Clears global last error and error counter. */
    static void clearErrorStats() noexcept { clearReportedErrors(); }

private:
    static bool onMountMemoryPressure(size_t neededBytes, void* userData) noexcept;
    static bool onSharedMemoryPressure(size_t neededBytes, void* userData) noexcept;

    std::error_code validateKey(const char* key, KeyLength& outLen,
                                KeyHash& outHash, uint8_t& outTag) const noexcept;

    // Encapsulated mount accessors used by template put<T>/get<T>.
    StorageEngine* activeStorage() const noexcept;
    CacheEngine* activeCache() const noexcept;
    void enterMountOp() const noexcept;
    void exitMountOp() const noexcept;
    bool tryLockKeyInternal(KeyHash hash, KeyLength keyLen, uint8_t tag, bool& outAcquired) noexcept;
    void unlockKeyInternal(KeyHash hash, KeyLength keyLen, uint8_t tag) noexcept;
    std::error_code notifyError(const std::error_code& ec, ModuleId mod,
                                const char* context, const char* key = nullptr) const noexcept {
        if (ec) {
            reportError(ec, mod, context, key, baseDir(), errorCb_, errorUserData_);
        }
        return ec;
    }

    Config config_{};
    SharedMount* mount_ = nullptr;
    MemoryPool* pool_ = nullptr;
    ErrorCallback errorCb_ = nullptr;
    void* errorUserData_ = nullptr;
    bool initialized_ : 1;
    bool readOnly_ : 1;
    bool usesSharedPool_ : 1;
};

// ---------------------------------------------------------------------------
// Template method implementations
// ---------------------------------------------------------------------------

template <typename T>
std::error_code SmartKV::put(const char* key, const T& value) noexcept {
    static_assert(Serializer<T>::supported, "No smartkv::Serializer<T> specialization defined for this type");
    if (!initialized_) {
        return notifyError(make_error_code(ErrorCode::NotInitialized), ModuleId::Core, "put", key);
    }
    if (readOnly_) {
        return notifyError(make_error_code(ErrorCode::ReadOnly), ModuleId::Storage, "put", key);
    }
    KeyLength keyLen = 0;
    KeyHash keyHash = 0;
    uint8_t tag = 0;
    const auto keyEc = validateKey(key, keyLen, keyHash, tag);
    if (keyEc) {
        return notifyError(keyEc, ModuleId::Core, "put", key);
    }

    const size_t valueLen = Serializer<T>::encodedSize(value);
    if (valueLen > config_.storage.maxValueSize) {
        return notifyError(make_error_code(ErrorCode::ValueTooLarge), ModuleId::Serialization, "put", key);
    }

    enterMountOp();
    bool acquired = false;
    if (!tryLockKeyInternal(keyHash, keyLen, tag, acquired)) {
        exitMountOp();
        return notifyError(make_error_code(ErrorCode::Busy), ModuleId::Storage, "put", key);
    }

    StorageEngine* storage = activeStorage();
    CacheEngine* cache = activeCache();
    const auto* keyBytes = reinterpret_cast<const uint8_t*>(key);

    // Fast path for small values (<= 128 B): serialize ONCE into stackBuf and reuse for
    // cache-first duplicate-skip, flash write, and cache update (2x-3x less CPU!).
    if (valueLen <= 128u) {
        uint8_t stackBuf[128];
        BufferWriter bw(stackBuf, valueLen);
        const std::error_code serEc = Serializer<T>::serialize(value, bw);
        if (serEc || bw.written() != valueLen) {
            if (acquired) unlockKeyInternal(keyHash, keyLen, tag);
            exitMountOp();
            return notifyError(serEc ? serEc : make_error_code(ErrorCode::SerializationFailed),
                               ModuleId::Serialization, "put", key);
        }

        // Pure-RAM duplicate check via CacheEngine (skips BOTH flash read and flash write!).
        if (config_.storage.skipUnchangedWrites && cache != nullptr && cache->enabled() &&
            cache->matchesExact(keyHash, keyBytes, keyLen, stackBuf,
                                static_cast<ValueLength>(valueLen),
                                resolveTypeId<T>(), Serializer<T>::version)) {
            storage->recordSkippedDuplicate();
            if (acquired) unlockKeyInternal(keyHash, keyLen, tag);
            exitMountOp();
            return ok();
        }

        const std::error_code stgEc = storage->putRaw(keyBytes, keyLen, stackBuf,
                                                      static_cast<ValueLength>(valueLen),
                                                      resolveTypeId<T>(), Serializer<T>::version,
                                                      keyHash, tag, /*skipDuplicateCheck=*/false);
        if (stgEc) {
            if (acquired) unlockKeyInternal(keyHash, keyLen, tag);
            exitMountOp();
            SKV_LOG_EC(ModuleId::Storage, "SKV.STG", stgEc, "put failed");
            return notifyError(stgEc, ModuleId::Storage, "put", key);
        }

        if (cache != nullptr && cache->enabled()) {
            if (config_.cache.bypassLargeValues && valueLen > config_.cache.maxCachedValueSize) {
                cache->invalidate(keyHash, keyBytes, keyLen);
            } else {
                cache->recordAccess(keyHash);
                cache->put(keyHash, keyBytes, keyLen, stackBuf,
                           static_cast<ValueLength>(valueLen),
                           resolveTypeId<T>(), Serializer<T>::version, true);
            }
        }

        if (acquired) unlockKeyInternal(keyHash, keyLen, tag);
        exitMountOp();
        return ok();
    }

    // Large value (> 128 B): stream directly to flash without a full-size temp buffer.
    const std::error_code stgEc = storage->putTyped<T>(keyBytes, keyLen, value, keyHash, tag);
    if (stgEc) {
        if (acquired) unlockKeyInternal(keyHash, keyLen, tag);
        exitMountOp();
        SKV_LOG_EC(ModuleId::Storage, "SKV.STG", stgEc, "put failed");
        return notifyError(stgEc, ModuleId::Storage, "put", key);
    }

    if (cache != nullptr && cache->enabled()) {
        if (config_.cache.bypassLargeValues && valueLen > config_.cache.maxCachedValueSize) {
            cache->invalidate(keyHash, keyBytes, keyLen);
        } else if (valueLen <= config_.cache.maxCachedValueSize && pool_ != nullptr) {
            uint8_t* tmp = static_cast<uint8_t*>(pool_->allocate(valueLen, MemoryTag::Cache));
            if (tmp != nullptr) {
                BufferWriter bw(tmp, valueLen);
                if (!Serializer<T>::serialize(value, bw) && bw.written() == valueLen) {
                    cache->recordAccess(keyHash);
                    cache->put(keyHash, keyBytes, keyLen, tmp,
                               static_cast<ValueLength>(valueLen),
                               resolveTypeId<T>(), Serializer<T>::version, true);
                } else {
                    cache->invalidate(keyHash, keyBytes, keyLen);
                }
                pool_->deallocate(tmp, valueLen, MemoryTag::Cache);
            } else {
                cache->invalidate(keyHash, keyBytes, keyLen);
            }
        }
    }

    if (acquired) {
        unlockKeyInternal(keyHash, keyLen, tag);
    }
    exitMountOp();
    return ok();
}

template <typename T>
std::error_code SmartKV::get(const char* key, T& outValue) noexcept {
    static_assert(Serializer<T>::supported, "No smartkv::Serializer<T> specialization defined for this type");
    if (!initialized_) {
        return notifyError(make_error_code(ErrorCode::NotInitialized), ModuleId::Core, "get", key);
    }
    KeyLength keyLen = 0;
    KeyHash keyHash = 0;
    uint8_t tag = 0;
    const auto keyEc = validateKey(key, keyLen, keyHash, tag);
    if (keyEc) {
        return notifyError(keyEc, ModuleId::Core, "get", key);
    }

    enterMountOp();
    bool acquired = false;
    if (!tryLockKeyInternal(keyHash, keyLen, tag, acquired)) {
        exitMountOp();
        return notifyError(make_error_code(ErrorCode::Busy), ModuleId::Storage, "get", key);
    }

    StorageEngine* storage = activeStorage();
    CacheEngine* cache = activeCache();
    const auto* keyBytes = reinterpret_cast<const uint8_t*>(key);

    // 1. Check shared mount cache first.
    if (cache != nullptr && cache->enabled()) {
        uint8_t stackBuf[128];
        ValueLength cachedLen = 0;
        TypeId cachedType = 0;
        FormatVersion cachedVer = 0;
        if (cache->get(keyHash, keyBytes, keyLen, stackBuf, sizeof(stackBuf),
                       cachedLen, cachedType, cachedVer)) {
            if (cachedType != resolveTypeId<T>()) {
                if (acquired) unlockKeyInternal(keyHash, keyLen, tag);
                exitMountOp();
                return notifyError(make_error_code(ErrorCode::TypeMismatch), ModuleId::Serialization, "get", key);
            }
            if (cachedVer != Serializer<T>::version) {
                if (acquired) unlockKeyInternal(keyHash, keyLen, tag);
                exitMountOp();
                return notifyError(make_error_code(ErrorCode::UnsupportedFormatVersion), ModuleId::Serialization, "get", key);
            }
            if (cachedLen <= sizeof(stackBuf)) {
                BufferReader br(stackBuf, cachedLen);
                const std::error_code decEc = Serializer<T>::deserialize(outValue, br);
                if (acquired) unlockKeyInternal(keyHash, keyLen, tag);
                exitMountOp();
                return notifyError(decEc, ModuleId::Serialization, "get", key);
            }
            uint8_t* tmp = (pool_ != nullptr)
                ? static_cast<uint8_t*>(pool_->allocate(cachedLen, MemoryTag::General))
                : nullptr;
            if (tmp != nullptr) {
                std::error_code decEc = ok();
                if (cache->get(keyHash, keyBytes, keyLen, tmp, cachedLen,
                               cachedLen, cachedType, cachedVer)) {
                    BufferReader br(tmp, cachedLen);
                    decEc = Serializer<T>::deserialize(outValue, br);
                } else {
                    decEc = make_error_code(ErrorCode::CacheUnavailable);
                }
                pool_->deallocate(tmp, cachedLen, MemoryTag::General);
                if (!decEc) {
                    if (acquired) unlockKeyInternal(keyHash, keyLen, tag);
                    exitMountOp();
                    return ok();
                }
            }
        }
    }

    // 2. Cache miss or bypass: stream from shared mount storage.
    const std::error_code stgEc = storage->getTyped<T>(keyHash, keyBytes, keyLen, tag, outValue);
    if (stgEc) {
        if (acquired) unlockKeyInternal(keyHash, keyLen, tag);
        exitMountOp();
        // Skip noisy KeyNotFound notifications on normal optional lookups.
        if (!isError(stgEc, ErrorCode::KeyNotFound)) {
            return notifyError(stgEc, ModuleId::Storage, "get", key);
        }
        return stgEc;
    }

    // 3. Offer small retrieved values to TinyLFU+LRU cache.
    if (cache != nullptr && cache->enabled()) {
        const size_t valueLen = Serializer<T>::encodedSize(outValue);
        if (!config_.cache.bypassLargeValues || valueLen <= config_.cache.maxCachedValueSize) {
            if (valueLen <= config_.cache.maxBytes) {
                uint8_t stackBuf[128];
                uint8_t* tmp = stackBuf;
                bool heapUsed = false;
                if (valueLen > sizeof(stackBuf) && pool_ != nullptr) {
                    tmp = static_cast<uint8_t*>(pool_->allocate(valueLen, MemoryTag::Cache));
                    heapUsed = (tmp != nullptr);
                }
                if (tmp != nullptr) {
                    BufferWriter bw(tmp, valueLen);
                    if (!Serializer<T>::serialize(outValue, bw) && bw.written() == valueLen) {
                        cache->put(keyHash, keyBytes, keyLen, tmp,
                                   static_cast<ValueLength>(valueLen),
                                   resolveTypeId<T>(), Serializer<T>::version, false);
                    }
                    if (heapUsed) {
                        pool_->deallocate(tmp, valueLen, MemoryTag::Cache);
                    }
                }
            }
        }
    }

    if (acquired) {
        unlockKeyInternal(keyHash, keyLen, tag);
    }
    exitMountOp();
    return ok();
}

} // namespace smartkv

#endif // SMARTKV_SMARTKV_H
