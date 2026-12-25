/**
 * @file SmartKV.cpp
 * @brief Implementation of SmartKV with SharedMount (safe same-path multi-handle writers),
 *        per-key locking, cooperative shared MemoryPool, and optional ESP32 FreeRTOS locking.
 */

#include "smartkv/SmartKV.h"

#include <cstdio>
#include <new>

#if defined(SKV_TARGET_ESP32) && defined(__has_include)
#  if __has_include(<freertos/FreeRTOS.h>) && __has_include(<freertos/semphr.h>)
#    include <freertos/FreeRTOS.h>
#    include <freertos/semphr.h>
#    define SKV_HAS_FREERTOS_LOCK 1
#  endif
#endif

namespace smartkv {

namespace {

#ifndef SKV_MAX_MOUNTS
#  define SKV_MAX_MOUNTS 8
#endif
#ifndef SKV_MAX_KEY_LOCKS
#  define SKV_MAX_KEY_LOCKS 16
#endif
#ifndef SKV_MAX_DIR_LEN
#  define SKV_MAX_DIR_LEN 48
#endif

constexpr uint8_t kMaxMounts = SKV_MAX_MOUNTS;
constexpr uint8_t kMaxKeyLocksPerMount = SKV_MAX_KEY_LOCKS;
constexpr size_t  kMaxDirLen = SKV_MAX_DIR_LEN;

void copyNormalizedDir(const char* src, char* dst, size_t dstSize) noexcept {
    if (dstSize == 0) {
        return;
    }
    if (src == nullptr || src[0] == '\0') {
        std::snprintf(dst, dstSize, "/smartkv");
        return;
    }
    size_t len = std::strlen(src);
    if (len >= dstSize) {
        len = dstSize - 1u;
    }
    std::memcpy(dst, src, len);
    dst[len] = '\0';
    while (len > 1u && dst[len - 1u] == '/') {
        dst[--len] = '\0';
    }
}

/**
 * @brief Lightweight recursive mutex wrapper (FreeRTOS on ESP32, no-op on single-core ESP8266).
 */
struct PlatformMutex {
#if defined(SKV_HAS_FREERTOS_LOCK)
    SemaphoreHandle_t handle = nullptr;
    void ensureInit() noexcept {
        if (handle == nullptr) {
            handle = xSemaphoreCreateRecursiveMutex();
        }
    }
    void lock() noexcept {
        ensureInit();
        if (handle != nullptr) {
            xSemaphoreTakeRecursive(handle, portMAX_DELAY);
        }
    }
    void unlock() noexcept {
        if (handle != nullptr) {
            xSemaphoreGiveRecursive(handle);
        }
    }
#else
    void lock() noexcept {}
    void unlock() noexcept {}
#endif
};

struct ScopedPlatformLock {
    PlatformMutex& m;
    explicit ScopedPlatformLock(PlatformMutex& mutex) noexcept : m(mutex) { m.lock(); }
    ~ScopedPlatformLock() noexcept { m.unlock(); }
};

struct KeyLockSlot {
    KeyHash hash = 0;
    SmartKV* owner = nullptr;
    KeyLength keyLen = 0;
    uint8_t tag = 0;
    uint8_t active : 1;

    KeyLockSlot() noexcept : active(0u) {}
};

} // namespace

/**
 * @brief Shared mount object owning the authoritative Index/Cache/Storage for one (fs, dir).
 *
 * Allocated lazily only when a directory is opened, and freed when its last handle calls end().
 */
struct SharedMount {
    IFilesystem* fs = nullptr;
    MemoryPool* localPool = nullptr;   /**< Lazily allocated only when sharePool == false. */
    MemoryPool* pool = nullptr;
    KeyLockSlot* keyLocks = nullptr;   /**< Lazily allocated only when refCount > 1 or lockKey() is used. */
    char dir[kMaxDirLen]{};
    Config config{};
    IndexEngine index{};
    CacheEngine cache{};
    StorageEngine storage{};
    PlatformMutex mutex{};
    uint8_t refCount = 0;
    uint8_t writerCount = 0;
    bool usesSharedPool : 1;
    bool busyMaintenance : 1;

    SharedMount() noexcept : usesSharedPool(true), busyMaintenance(false) {}

    ~SharedMount() noexcept {
        delete[] keyLocks;
        keyLocks = nullptr;
        delete localPool;
        localPool = nullptr;
    }

    bool ensureKeyLocks() noexcept {
        if (keyLocks == nullptr) {
            keyLocks = new (std::nothrow) KeyLockSlot[kMaxKeyLocksPerMount]();
        }
        return keyLocks != nullptr;
    }

    bool hasOtherKeyLocks(const SmartKV* self) const noexcept {
        if (keyLocks == nullptr) {
            return false;
        }
        for (uint8_t i = 0; i < kMaxKeyLocksPerMount; ++i) {
            if (keyLocks[i].active && keyLocks[i].owner != self) {
                return true;
            }
        }
        return false;
    }

    bool tryLockKey(SmartKV* owner, KeyHash hash, KeyLength keyLen, uint8_t tag,
                    bool& outAcquired) noexcept {
        outAcquired = false;
        // Zero-RAM fast path for single-handle mounts with no explicit lock table allocated.
        if (keyLocks == nullptr) {
            if (refCount <= 1u) {
                return true;
            }
            if (!ensureKeyLocks()) {
                return false;
            }
        }
        int8_t freeIdx = -1;
        for (uint8_t i = 0; i < kMaxKeyLocksPerMount; ++i) {
            const KeyLockSlot& s = keyLocks[i];
            if (s.active) {
                if (s.hash == hash && s.keyLen == keyLen && s.tag == tag) {
                    if (s.owner == owner) {
                        return true;
                    }
                    return false;
                }
            } else if (freeIdx < 0) {
                freeIdx = static_cast<int8_t>(i);
            }
        }
        if (freeIdx < 0) {
            return false;
        }
        keyLocks[freeIdx].hash = hash;
        keyLocks[freeIdx].keyLen = keyLen;
        keyLocks[freeIdx].tag = tag;
        keyLocks[freeIdx].active = 1u;
        keyLocks[freeIdx].owner = owner;
        outAcquired = true;
        return true;
    }

    void unlockKey(const SmartKV* owner, KeyHash hash, KeyLength keyLen, uint8_t tag) noexcept {
        if (keyLocks == nullptr) {
            return;
        }
        for (uint8_t i = 0; i < kMaxKeyLocksPerMount; ++i) {
            KeyLockSlot& s = keyLocks[i];
            if (s.active && s.owner == owner &&
                s.hash == hash && s.keyLen == keyLen && s.tag == tag) {
                s = KeyLockSlot{};
                return;
            }
        }
    }

    void unlockAll(const SmartKV* owner) noexcept {
        if (keyLocks == nullptr) {
            return;
        }
        for (uint8_t i = 0; i < kMaxKeyLocksPerMount; ++i) {
            if (keyLocks[i].active && keyLocks[i].owner == owner) {
                keyLocks[i] = KeyLockSlot{};
            }
        }
    }
};

namespace {

/**
 * @brief Global lightweight coordinator managing active mounts and the shared MemoryPool.
 */
struct SharedRuntime {
    SharedMount* mounts[kMaxMounts]{};
    uint8_t activeMountCount = 0;
    uint8_t totalHandleCount = 0;
    uint8_t sharedPoolRefs = 0;
    uint8_t evictCursor = 0;
    bool sharedPoolConfigured = false;
    bool loggerConfigured = false;
    IFilesystem* loggerFsOwner = nullptr;
    MemoryPool sharedPool{};
    PlatformMutex globalMutex{};

    static SharedRuntime& instance() noexcept {
        static SharedRuntime rt{};
        return rt;
    }

    SharedMount* findMount(const IFilesystem* fs, const char* dir) const noexcept {
        for (uint8_t i = 0; i < kMaxMounts; ++i) {
            SharedMount* m = mounts[i];
            if (m != nullptr && m->fs == fs && std::strcmp(m->dir, dir) == 0) {
                return m;
            }
        }
        return nullptr;
    }

    int8_t findFreeMountSlot() const noexcept {
        for (uint8_t i = 0; i < kMaxMounts; ++i) {
            if (mounts[i] == nullptr) {
                return static_cast<int8_t>(i);
            }
        }
        return -1;
    }

    void mergeSharedBudget(const MemoryConfig& req) noexcept {
        if (!sharedPoolConfigured || sharedPoolRefs == 0) {
            sharedPool.configure(req);
            sharedPoolConfigured = true;
            return;
        }
        MemoryConfig merged = sharedPool.config();
        if (req.maxTotalBytes > merged.maxTotalBytes) merged.maxTotalBytes = req.maxTotalBytes;
        if (req.maxIndexBytes > merged.maxIndexBytes) merged.maxIndexBytes = req.maxIndexBytes;
        if (req.maxCacheBytes > merged.maxCacheBytes) merged.maxCacheBytes = req.maxCacheBytes;
        if (req.maxTotalPages > merged.maxTotalPages) merged.maxTotalPages = req.maxTotalPages;
        if (req.maxIndexPages > merged.maxIndexPages) merged.maxIndexPages = req.maxIndexPages;
        sharedPool.configure(merged);
    }

    void refreshLoggerFs() noexcept {
        IFilesystem* nextFs = nullptr;
        for (uint8_t i = 0; i < kMaxMounts; ++i) {
            SharedMount* m = mounts[i];
            if (m != nullptr && m->writerCount > 0 && m->fs != nullptr) {
                nextFs = m->fs;
                break;
            }
        }
        loggerFsOwner = nextFs;
        Logger::instance().attachFilesystem(nextFs);
    }
};

} // namespace

// ---------------------------------------------------------------------------
// Static & inspection methods
// ---------------------------------------------------------------------------

SmartKV::~SmartKV() noexcept {
    end();
}

uint8_t SmartKV::activeInstances() noexcept {
    return SharedRuntime::instance().totalHandleCount;
}

uint8_t SmartKV::activeMounts() noexcept {
    return SharedRuntime::instance().activeMountCount;
}

MemoryStats SmartKV::sharedPoolStats() noexcept {
    return SharedRuntime::instance().sharedPool.stats();
}

uint8_t SmartKV::mountRefCount() const noexcept {
    return (mount_ != nullptr) ? mount_->refCount : 0u;
}

const char* SmartKV::baseDir() const noexcept {
    return (mount_ != nullptr) ? mount_->dir : "";
}

// ---------------------------------------------------------------------------
// Private hooks & mount accessors
// ---------------------------------------------------------------------------

StorageEngine* SmartKV::activeStorage() const noexcept {
    return (mount_ != nullptr) ? &mount_->storage : nullptr;
}

CacheEngine* SmartKV::activeCache() const noexcept {
    return (mount_ != nullptr) ? &mount_->cache : nullptr;
}

void SmartKV::enterMountOp() const noexcept {
    if (mount_ != nullptr) {
        mount_->mutex.lock();
    }
}

void SmartKV::exitMountOp() const noexcept {
    if (mount_ != nullptr) {
        mount_->mutex.unlock();
    }
}

bool SmartKV::tryLockKeyInternal(KeyHash hash, KeyLength keyLen, uint8_t tag,
                                 bool& outAcquired) noexcept {
    if (mount_ == nullptr || mount_->busyMaintenance) {
        outAcquired = false;
        return false;
    }
    return mount_->tryLockKey(this, hash, keyLen, tag, outAcquired);
}

void SmartKV::unlockKeyInternal(KeyHash hash, KeyLength keyLen, uint8_t tag) noexcept {
    if (mount_ != nullptr) {
        mount_->unlockKey(this, hash, keyLen, tag);
    }
}

bool SmartKV::onMountMemoryPressure(size_t, void* userData) noexcept {
    auto* m = static_cast<SharedMount*>(userData);
    if (m == nullptr) {
        return false;
    }
    const bool evicted = m->cache.evictOne();
    if (evicted) {
        SKV_MLOGD_P(ModuleId::Memory, "SKV.MEM",
                  "Evicted 1 cache entry from private mount '%s'", m->dir);
    }
    return evicted;
}

bool SmartKV::onSharedMemoryPressure(size_t, void*) noexcept {
    SharedRuntime& rt = SharedRuntime::instance();
    for (uint8_t step = 0; step < kMaxMounts; ++step) {
        const uint8_t idx = static_cast<uint8_t>((rt.evictCursor + step) % kMaxMounts);
        SharedMount* m = rt.mounts[idx];
        if (m != nullptr && m->usesSharedPool && m->cache.evictOne()) {
            rt.evictCursor = static_cast<uint8_t>((idx + 1u) % kMaxMounts);
            SKV_MLOGD_P(ModuleId::Memory, "SKV.MEM",
                      "Cooperative eviction freed 1 cache entry from mount '%s'", m->dir);
            return true;
        }
    }
    return false;
}

std::error_code SmartKV::validateKey(const char* key, KeyLength& outLen,
                                     KeyHash& outHash, uint8_t& outTag) const noexcept {
    if (key == nullptr || key[0] == '\0') {
        return make_error_code(ErrorCode::InvalidKey);
    }
    const size_t len = std::strlen(key);
    if (len == 0) {
        return make_error_code(ErrorCode::InvalidKey);
    }
    if (len > config_.storage.maxKeyLength) {
        return make_error_code(ErrorCode::KeyTooLong);
    }
    outLen = static_cast<KeyLength>(len);
    outHash = xxhash32(key, len);
    outTag = keyTag8(key, len);
    return ok();
}

// ---------------------------------------------------------------------------
// Explicit per-key locking
// ---------------------------------------------------------------------------

std::error_code SmartKV::lockKey(const char* key) noexcept {
    if (!initialized_ || mount_ == nullptr) {
        return make_error_code(ErrorCode::NotInitialized);
    }
    KeyLength keyLen = 0;
    KeyHash keyHash = 0;
    uint8_t tag = 0;
    const auto keyEc = validateKey(key, keyLen, keyHash, tag);
    if (keyEc) {
        return keyEc;
    }
    ScopedPlatformLock guard(mount_->mutex);
    if (mount_->busyMaintenance) {
        return make_error_code(ErrorCode::Busy);
    }
    if (!mount_->ensureKeyLocks()) {
        return make_error_code(ErrorCode::OutOfMemory);
    }
    bool acquired = false;
    return mount_->tryLockKey(this, keyHash, keyLen, tag, acquired)
        ? ok()
        : make_error_code(ErrorCode::Busy);
}

void SmartKV::unlockKey(const char* key) noexcept {
    if (!initialized_ || mount_ == nullptr || key == nullptr || key[0] == '\0') {
        return;
    }
    KeyLength keyLen = 0;
    KeyHash keyHash = 0;
    uint8_t tag = 0;
    if (validateKey(key, keyLen, keyHash, tag)) {
        return;
    }
    ScopedPlatformLock guard(mount_->mutex);
    mount_->unlockKey(this, keyHash, keyLen, tag);
}

void SmartKV::unlockAllKeys() noexcept {
    if (mount_ == nullptr) {
        return;
    }
    ScopedPlatformLock guard(mount_->mutex);
    mount_->unlockAll(this);
}

// ---------------------------------------------------------------------------
// Lifecycle: begin() / end()
// ---------------------------------------------------------------------------

std::error_code SmartKV::begin(IFilesystem& fs, const Config& config) noexcept {
    return begin(fs, config.storage.baseDir, config.storage.readOnly, config);
}

std::error_code SmartKV::begin(IFilesystem& fs, const char* baseDir,
                               bool readOnly, const Config& config) noexcept {
    if (initialized_) {
        return make_error_code(ErrorCode::AlreadyInitialized);
    }

    char normDir[kMaxDirLen];
    copyNormalizedDir(baseDir, normDir, sizeof(normDir));
    Config effective = config;
    effective.storage.baseDir = normDir;
    effective.storage.readOnly = readOnly;

    const std::error_code cfgEc = validateConfig(effective);
    if (cfgEc) {
        return notifyError(cfgEc, ModuleId::Core, "begin");
    }

    SharedRuntime& rt = SharedRuntime::instance();
    ScopedPlatformLock globalGuard(rt.globalMutex);

    if (!rt.loggerConfigured) {
        const std::error_code logEc = Logger::instance().configure(effective.logging);
        if (logEc) {
            return logEc;
        }
        rt.loggerConfigured = true;
    }

    // Case A: An active SharedMount already exists for this exact (fs, baseDir)!
    SharedMount* existing = rt.findMount(&fs, normDir);
    if (existing != nullptr) {
        ScopedPlatformLock mountGuard(existing->mutex);
        // Lazily allocate per-key lock table only once a 2nd handle shares this mount.
        if (!existing->ensureKeyLocks()) {
            return notifyError(make_error_code(ErrorCode::OutOfMemory), ModuleId::Memory, "begin");
        }
        ++existing->refCount;
        if (!readOnly) {
            ++existing->writerCount;
            if (existing->writerCount == 1u) {
                existing->storage.setReadOnly(false);
                fs.mkdir(existing->dir);
            }
            if (rt.loggerFsOwner == nullptr) {
                rt.loggerFsOwner = &fs;
                Logger::instance().attachFilesystem(&fs);
            }
        }
        mount_ = existing;
        pool_ = existing->pool;
        config_ = existing->config;
        config_.storage.readOnly = readOnly;
        readOnly_ = readOnly;
        usesSharedPool_ = existing->usesSharedPool;
        initialized_ = true;
        ++rt.totalHandleCount;

        SKV_MLOGI_P(ModuleId::Core, "SKV",
                  "Attached handle to live mount '%s' (ro=%u, refs=%u, writers=%u, sharedPool=%u)",
                  existing->dir, readOnly ? 1u : 0u,
                  static_cast<unsigned>(existing->refCount),
                  static_cast<unsigned>(existing->writerCount),
                  existing->usesSharedPool ? 1u : 0u);
        return ok();
    }

    // Case B: Create a new SharedMount for this directory.
    const int8_t mountSlot = rt.findFreeMountSlot();
    if (mountSlot < 0) {
        return make_error_code(ErrorCode::OutOfMemory);
    }

    SharedMount* m = new (std::nothrow) SharedMount();
    if (m == nullptr) {
        return make_error_code(ErrorCode::OutOfMemory);
    }

    m->fs = &fs;
    std::memcpy(m->dir, normDir, sizeof(normDir));
    effective.storage.baseDir = m->dir;
    m->config = effective;
    m->usesSharedPool = effective.memory.sharePool;

    if (m->usesSharedPool) {
        const bool reused = (rt.sharedPoolRefs > 0);
        rt.mergeSharedBudget(effective.memory);
        rt.sharedPool.setPressureCallback(&SmartKV::onSharedMemoryPressure, nullptr);
        ++rt.sharedPoolRefs;
        m->pool = &rt.sharedPool;
        SKV_MLOGI_P(ModuleId::Core, "SKV",
                  "Opening mount '%s' ro=%u on %s (shared pool %s, budget=%lu B)",
                  m->dir, readOnly ? 1u : 0u, fs.name(),
                  reused ? "REUSED" : "CREATED",
                  static_cast<unsigned long>(m->pool->config().maxTotalBytes));
    } else {
        m->localPool = new (std::nothrow) MemoryPool();
        if (m->localPool == nullptr) {
            delete m;
            return notifyError(make_error_code(ErrorCode::OutOfMemory), ModuleId::Memory, "begin");
        }
        m->localPool->configure(effective.memory);
        m->localPool->setPressureCallback(&SmartKV::onMountMemoryPressure, m);
        m->pool = m->localPool;
        SKV_MLOGI_P(ModuleId::Core, "SKV",
                  "Opening mount '%s' ro=%u on %s (isolated pool, budget=%lu B)",
                  m->dir, readOnly ? 1u : 0u, fs.name(),
                  static_cast<unsigned long>(effective.memory.maxTotalBytes));
    }

    const std::error_code idxEc = m->index.init(m->pool, effective.storage.maxActiveKeys,
                                                effective.memory.maxIndexPages);
    if (idxEc) {
        SKV_LOG_EC(ModuleId::Index, "SKV.IDX", idxEc, "Index init failed");
        if (m->usesSharedPool) {
            if (rt.sharedPoolRefs > 0) --rt.sharedPoolRefs;
            if (rt.sharedPoolRefs == 0) { rt.sharedPool.reset(); rt.sharedPoolConfigured = false; }
        }
        delete m;
        return notifyError(idxEc, ModuleId::Index, "begin");
    }

    if (effective.cache.enabled) {
        const std::error_code cchEc = m->cache.init(m->pool, effective.cache);
        if (cchEc) {
            SKV_MLOGW_P(ModuleId::Cache, "SKV.CCH",
                      "Cache disabled for '%s' (%s)", m->dir, staticErrorMessage(cchEc));
        }
    }

    const std::error_code stgEc = m->storage.init(m->fs, m->pool, &m->index, m->config.storage);
    if (stgEc) {
        SKV_LOG_EC(ModuleId::Storage, "SKV.STG", stgEc, "Storage init failed");
        m->cache.shutdown();
        m->index.clear();
        if (m->usesSharedPool) {
            if (rt.sharedPoolRefs > 0) --rt.sharedPoolRefs;
            if (rt.sharedPoolRefs == 0) { rt.sharedPool.reset(); rt.sharedPoolConfigured = false; }
            else { rt.sharedPool.releaseEmptyPages(); }
        }
        delete m;
        return notifyError(stgEc, ModuleId::Storage, "begin");
    }

    m->refCount = 1u;
    m->writerCount = readOnly ? 0u : 1u;
    rt.mounts[mountSlot] = m;
    ++rt.activeMountCount;
    ++rt.totalHandleCount;

    if (!readOnly && rt.loggerFsOwner == nullptr) {
        rt.loggerFsOwner = &fs;
        Logger::instance().attachFilesystem(&fs);
    }

    mount_ = m;
    pool_ = m->pool;
    config_ = m->config;
    readOnly_ = readOnly;
    usesSharedPool_ = m->usesSharedPool;
    initialized_ = true;

    SKV_MLOGI_P(ModuleId::Core, "SKV",
              "SmartKV mount '%s' ready (keys=%lu, poolUsed=%lu B, mounts=%u, handles=%u)",
              m->dir,
              static_cast<unsigned long>(m->index.size()),
              static_cast<unsigned long>(m->pool->stats().currentBytes),
              static_cast<unsigned>(rt.activeMountCount),
              static_cast<unsigned>(rt.totalHandleCount));
    return ok();
}

void SmartKV::end() noexcept {
    if (!initialized_ || mount_ == nullptr) {
        return;
    }

    SharedRuntime& rt = SharedRuntime::instance();
    ScopedPlatformLock globalGuard(rt.globalMutex);

    SharedMount* m = mount_;
    {
        ScopedPlatformLock mountGuard(m->mutex);
        m->unlockAll(this);
        if (!readOnly_) {
            if (m->writerCount > 0) {
                --m->writerCount;
            }
            if (m->writerCount == 0) {
                Logger::instance().flushPersistent();
                m->storage.setReadOnly(true);
            }
        }
        if (m->refCount > 0) {
            --m->refCount;
        }
    }

    if (rt.totalHandleCount > 0) {
        --rt.totalHandleCount;
    }

    if (m->refCount == 0) {
        // Last handle on this mount closed: tear down mount resources cleanly.
        m->storage.shutdown();
        m->cache.shutdown();
        m->index.clear();

        for (uint8_t i = 0; i < kMaxMounts; ++i) {
            if (rt.mounts[i] == m) {
                rt.mounts[i] = nullptr;
                if (rt.activeMountCount > 0) --rt.activeMountCount;
                break;
            }
        }

        if (m->usesSharedPool) {
            if (rt.sharedPoolRefs > 0) --rt.sharedPoolRefs;
            if (rt.sharedPoolRefs == 0) {
                rt.sharedPool.reset();
                rt.sharedPoolConfigured = false;
            } else {
                rt.sharedPool.releaseEmptyPages();
            }
        } else if (m->localPool != nullptr) {
            m->localPool->reset();
        }

        if (rt.loggerFsOwner == m->fs) {
            rt.refreshLoggerFs();
        }
        delete m;
    } else if (rt.loggerFsOwner == m->fs && m->writerCount == 0) {
        rt.refreshLoggerFs();
    }

    if (rt.activeMountCount == 0) {
        rt.loggerConfigured = false;
    }

    mount_ = nullptr;
    pool_ = nullptr;
    usesSharedPool_ = false;
    readOnly_ = false;
    initialized_ = false;
}

// ---------------------------------------------------------------------------
// Data operations
// ---------------------------------------------------------------------------

std::error_code SmartKV::put(const char* key, const char* value) noexcept {
    if (value == nullptr) {
        return make_error_code(ErrorCode::InvalidArgument);
    }
    return putBytes(key, reinterpret_cast<const uint8_t*>(value),
                    std::strlen(value), TypeIds::kString, kCodecVersion);
}

std::error_code SmartKV::putBytes(const char* key, const uint8_t* data, size_t len,
                                  TypeId typeId, FormatVersion typeVersion) noexcept {
    if (!initialized_ || mount_ == nullptr) {
        return notifyError(make_error_code(ErrorCode::NotInitialized), ModuleId::Core, "putBytes", key);
    }
    if (readOnly_) {
        return notifyError(make_error_code(ErrorCode::ReadOnly), ModuleId::Storage, "putBytes", key);
    }
    if (len > 0 && data == nullptr) {
        return notifyError(make_error_code(ErrorCode::InvalidArgument), ModuleId::Core, "putBytes", key);
    }
    KeyLength keyLen = 0;
    KeyHash keyHash = 0;
    uint8_t tag = 0;
    const auto keyEc = validateKey(key, keyLen, keyHash, tag);
    if (keyEc) {
        return notifyError(keyEc, ModuleId::Core, "putBytes", key);
    }

    ScopedPlatformLock guard(mount_->mutex);
    bool acquired = false;
    if (mount_->busyMaintenance || !mount_->tryLockKey(this, keyHash, keyLen, tag, acquired)) {
        return notifyError(make_error_code(ErrorCode::Busy), ModuleId::Storage, "putBytes", key);
    }

    const auto* keyBytes = reinterpret_cast<const uint8_t*>(key);
    // Pure-RAM duplicate skip via cache (avoids BOTH flash read and flash write!).
    if (config_.storage.skipUnchangedWrites && mount_->cache.enabled() &&
        mount_->cache.matchesExact(keyHash, keyBytes, keyLen, data,
                                   static_cast<ValueLength>(len), typeId, typeVersion)) {
        mount_->storage.recordSkippedDuplicate();
        if (acquired) {
            mount_->unlockKey(this, keyHash, keyLen, tag);
        }
        return ok();
    }

    const std::error_code stgEc = mount_->storage.putRaw(keyBytes, keyLen, data,
                                                         static_cast<ValueLength>(len),
                                                         typeId, typeVersion, keyHash, tag);
    if (!stgEc && mount_->cache.enabled()) {
        mount_->cache.recordAccess(keyHash);
        mount_->cache.put(keyHash, keyBytes, keyLen, data, static_cast<ValueLength>(len),
                          typeId, typeVersion, true);
    }
    if (acquired) {
        mount_->unlockKey(this, keyHash, keyLen, tag);
    }
    if (stgEc) {
        SKV_LOG_EC(ModuleId::Storage, "SKV.STG", stgEc, "putBytes failed");
        return notifyError(stgEc, ModuleId::Storage, "putBytes", key);
    }
    return stgEc;
}

std::error_code SmartKV::getBytes(const char* key, uint8_t* outBuffer, size_t outCapacity,
                                  size_t& outWritten, TypeId* outTypeId,
                                  FormatVersion* outVersion) noexcept {
    outWritten = 0;
    if (!initialized_ || mount_ == nullptr) {
        return make_error_code(ErrorCode::NotInitialized);
    }
    KeyLength keyLen = 0;
    KeyHash keyHash = 0;
    uint8_t tag = 0;
    const auto keyEc = validateKey(key, keyLen, keyHash, tag);
    if (keyEc) {
        return keyEc;
    }

    ScopedPlatformLock guard(mount_->mutex);
    bool acquired = false;
    if (mount_->busyMaintenance || !mount_->tryLockKey(this, keyHash, keyLen, tag, acquired)) {
        return make_error_code(ErrorCode::Busy);
    }

    const auto* keyBytes = reinterpret_cast<const uint8_t*>(key);
    ValueLength valLen = 0;
    TypeId typeId = 0;
    FormatVersion ver = 0;
    std::error_code res = ok();

    if (mount_->cache.enabled() &&
        mount_->cache.get(keyHash, keyBytes, keyLen, outBuffer, outCapacity, valLen, typeId, ver)) {
        outWritten = valLen;
        if (outTypeId != nullptr) *outTypeId = typeId;
        if (outVersion != nullptr) *outVersion = ver;
        res = (outBuffer == nullptr || outCapacity < valLen)
            ? make_error_code(ErrorCode::BufferTooSmall)
            : ok();
    } else {
        res = mount_->storage.getRaw(keyHash, keyBytes, keyLen, tag,
                                     outBuffer, outCapacity, valLen, typeId, ver);
        outWritten = valLen;
        if (outTypeId != nullptr) *outTypeId = typeId;
        if (outVersion != nullptr) *outVersion = ver;
        if (!res && mount_->cache.enabled()) {
            mount_->cache.put(keyHash, keyBytes, keyLen, outBuffer, valLen, typeId, ver, false);
        }
    }

    if (acquired) {
        mount_->unlockKey(this, keyHash, keyLen, tag);
    }
    if (res && !isError(res, ErrorCode::KeyNotFound)) {
        return notifyError(res, ModuleId::Storage, "getBytes", key);
    }
    return res;
}

std::error_code SmartKV::streamValue(const char* key, ValueChunkVisitor visitor, void* userData,
                                     size_t chunkSize) noexcept {
    if (!initialized_ || mount_ == nullptr) {
        return notifyError(make_error_code(ErrorCode::NotInitialized), ModuleId::Core, "streamValue", key);
    }
    if (visitor == nullptr) {
        return notifyError(make_error_code(ErrorCode::InvalidArgument), ModuleId::Core, "streamValue", key);
    }
    KeyLength keyLen = 0;
    KeyHash keyHash = 0;
    uint8_t tag = 0;
    const auto keyEc = validateKey(key, keyLen, keyHash, tag);
    if (keyEc) {
        return notifyError(keyEc, ModuleId::Core, "streamValue", key);
    }

    ScopedPlatformLock guard(mount_->mutex);
    bool acquired = false;
    if (mount_->busyMaintenance || !mount_->tryLockKey(this, keyHash, keyLen, tag, acquired)) {
        return notifyError(make_error_code(ErrorCode::Busy), ModuleId::Storage, "streamValue", key);
    }

    const auto* keyBytes = reinterpret_cast<const uint8_t*>(key);
    std::error_code ec = mount_->storage.streamValue(keyHash, keyBytes, keyLen, tag,
                                                     visitor, userData, chunkSize);
    if (acquired) {
        mount_->unlockKey(this, keyHash, keyLen, tag);
    }
    if (ec && !isError(ec, ErrorCode::KeyNotFound)) {
        return notifyError(ec, ModuleId::Storage, "streamValue", key);
    }
    return ec;
}

std::error_code SmartKV::readSlice(const char* key, size_t offset, uint8_t* outBuffer,
                                   size_t length, size_t& outRead) noexcept {
    outRead = 0;
    if (!initialized_ || mount_ == nullptr) {
        return notifyError(make_error_code(ErrorCode::NotInitialized), ModuleId::Core, "readSlice", key);
    }
    if (length > 0u && outBuffer == nullptr) {
        return notifyError(make_error_code(ErrorCode::InvalidArgument), ModuleId::Core, "readSlice", key);
    }
    KeyLength keyLen = 0;
    KeyHash keyHash = 0;
    uint8_t tag = 0;
    const auto keyEc = validateKey(key, keyLen, keyHash, tag);
    if (keyEc) {
        return notifyError(keyEc, ModuleId::Core, "readSlice", key);
    }

    ScopedPlatformLock guard(mount_->mutex);
    bool acquired = false;
    if (mount_->busyMaintenance || !mount_->tryLockKey(this, keyHash, keyLen, tag, acquired)) {
        return notifyError(make_error_code(ErrorCode::Busy), ModuleId::Storage, "readSlice", key);
    }

    const auto* keyBytes = reinterpret_cast<const uint8_t*>(key);
    std::error_code ec = mount_->storage.readSlice(keyHash, keyBytes, keyLen, tag,
                                                   offset, outBuffer, length, outRead);
    if (acquired) {
        mount_->unlockKey(this, keyHash, keyLen, tag);
    }
    if (ec && !isError(ec, ErrorCode::KeyNotFound)) {
        return notifyError(ec, ModuleId::Storage, "readSlice", key);
    }
    return ec;
}

ValueStream SmartKV::openStream(const char* key) noexcept {
    if (!initialized_ || mount_ == nullptr) {
        const auto ec = make_error_code(ErrorCode::NotInitialized);
        notifyError(ec, ModuleId::Core, "openStream", key);
        return ValueStream(ec);
    }
    KeyLength keyLen = 0;
    KeyHash keyHash = 0;
    uint8_t tag = 0;
    const auto keyEc = validateKey(key, keyLen, keyHash, tag);
    if (keyEc) {
        notifyError(keyEc, ModuleId::Core, "openStream", key);
        return ValueStream(keyEc);
    }
    ScopedPlatformLock guard(mount_->mutex);
    if (mount_->busyMaintenance) {
        const auto ec = make_error_code(ErrorCode::Busy);
        notifyError(ec, ModuleId::Storage, "openStream", key);
        return ValueStream(ec);
    }
    ValueStream stream = mount_->storage.openValueStream(
        keyHash, reinterpret_cast<const uint8_t*>(key), keyLen, tag);
    if (!stream && !isError(stream.error(), ErrorCode::KeyNotFound)) {
        notifyError(stream.error(), ModuleId::Storage, "openStream", key);
    }
    return stream;
}

std::error_code SmartKV::remove(const char* key) noexcept {
    if (!initialized_ || mount_ == nullptr) {
        return notifyError(make_error_code(ErrorCode::NotInitialized), ModuleId::Core, "remove", key);
    }
    if (readOnly_) {
        return notifyError(make_error_code(ErrorCode::ReadOnly), ModuleId::Storage, "remove", key);
    }
    KeyLength keyLen = 0;
    KeyHash keyHash = 0;
    uint8_t tag = 0;
    const auto keyEc = validateKey(key, keyLen, keyHash, tag);
    if (keyEc) {
        return notifyError(keyEc, ModuleId::Core, "remove", key);
    }

    ScopedPlatformLock guard(mount_->mutex);
    bool acquired = false;
    if (mount_->busyMaintenance || !mount_->tryLockKey(this, keyHash, keyLen, tag, acquired)) {
        return notifyError(make_error_code(ErrorCode::Busy), ModuleId::Storage, "remove", key);
    }
    const auto* keyBytes = reinterpret_cast<const uint8_t*>(key);
    mount_->cache.invalidate(keyHash, keyBytes, keyLen);
    const std::error_code ec = mount_->storage.remove(keyHash, keyBytes, keyLen, tag);
    if (acquired) {
        mount_->unlockKey(this, keyHash, keyLen, tag);
    }
    return notifyError(ec, ModuleId::Storage, "remove", key);
}

bool SmartKV::exists(const char* key) noexcept {
    if (!initialized_ || mount_ == nullptr) {
        return false;
    }
    KeyLength keyLen = 0;
    KeyHash keyHash = 0;
    uint8_t tag = 0;
    if (validateKey(key, keyLen, keyHash, tag)) {
        return false;
    }
    ScopedPlatformLock guard(mount_->mutex);
    return mount_->storage.exists(keyHash, reinterpret_cast<const uint8_t*>(key), keyLen, tag);
}

std::error_code SmartKV::getSize(const char* key, ValueLength& outSize) noexcept {
    outSize = 0;
    if (!initialized_ || mount_ == nullptr) {
        return make_error_code(ErrorCode::NotInitialized);
    }
    KeyLength keyLen = 0;
    KeyHash keyHash = 0;
    uint8_t tag = 0;
    const auto keyEc = validateKey(key, keyLen, keyHash, tag);
    if (keyEc) {
        return keyEc;
    }
    ScopedPlatformLock guard(mount_->mutex);
    TypeId t = 0;
    FormatVersion v = 0;
    return mount_->storage.getMeta(keyHash, reinterpret_cast<const uint8_t*>(key), keyLen, tag, outSize, t, v);
}

std::error_code SmartKV::clear() noexcept {
    if (!initialized_ || mount_ == nullptr) {
        return make_error_code(ErrorCode::NotInitialized);
    }
    if (readOnly_) {
        return make_error_code(ErrorCode::ReadOnly);
    }
    ScopedPlatformLock guard(mount_->mutex);
    if (mount_->busyMaintenance || mount_->hasOtherKeyLocks(this)) {
        return make_error_code(ErrorCode::Busy);
    }
    mount_->busyMaintenance = true;
    mount_->cache.clear();
    const std::error_code ec = mount_->storage.clearAll();
    if (mount_->pool != nullptr) {
        mount_->pool->releaseEmptyPages();
    }
    mount_->busyMaintenance = false;
    return notifyError(ec, ModuleId::Storage, "clear");
}

std::error_code SmartKV::putBatch(const BatchWriteItem* items, size_t count,
                                  size_t* outCompleted) noexcept {
    if (outCompleted != nullptr) {
        *outCompleted = 0;
    }
    if (!initialized_ || mount_ == nullptr) {
        return make_error_code(ErrorCode::NotInitialized);
    }
    if (readOnly_) {
        return make_error_code(ErrorCode::ReadOnly);
    }
    if (items == nullptr && count > 0) {
        return make_error_code(ErrorCode::InvalidArgument);
    }
    if (count > config_.storage.maxBatchOperations) {
        return notifyError(make_error_code(ErrorCode::InvalidArgument), ModuleId::Core, "putBatch");
    }

    ScopedPlatformLock guard(mount_->mutex);
    if (mount_->busyMaintenance || mount_->hasOtherKeyLocks(this)) {
        return notifyError(make_error_code(ErrorCode::Busy), ModuleId::Storage, "putBatch");
    }

    size_t completed = 0;
    const std::error_code ec = mount_->storage.putBatchRaw(items, count, &completed);
    if (outCompleted != nullptr) {
        *outCompleted = completed;
    }

    // Keep shared cache coherent for every item successfully committed in the batch.
    if (mount_->cache.enabled()) {
        for (size_t i = 0; i < completed; ++i) {
            if (items[i].key != nullptr && items[i].key[0] != '\0') {
                const auto kLen = static_cast<KeyLength>(std::strlen(items[i].key));
                const auto* kBytes = reinterpret_cast<const uint8_t*>(items[i].key);
                const KeyHash kHash = xxhash32(kBytes, kLen);
                mount_->cache.recordAccess(kHash);
                mount_->cache.put(kHash, kBytes, kLen, items[i].value.data,
                                  static_cast<ValueLength>(items[i].value.size),
                                  items[i].typeId, items[i].typeVersion, true);
            }
        }
    }
    return notifyError(ec, ModuleId::Storage, "putBatch");
}

// ---------------------------------------------------------------------------
// Maintenance, Cache & Logging Controls
// ---------------------------------------------------------------------------

std::error_code SmartKV::sync() noexcept {
    if (!initialized_ || mount_ == nullptr) {
        return make_error_code(ErrorCode::NotInitialized);
    }
    ScopedPlatformLock guard(mount_->mutex);
    return mount_->storage.sync();
}

std::error_code SmartKV::flushLogs() noexcept {
    return Logger::instance().flushPersistent();
}

std::error_code SmartKV::checkpoint() noexcept {
    if (!initialized_ || mount_ == nullptr) {
        return make_error_code(ErrorCode::NotInitialized);
    }
    if (readOnly_) {
        return make_error_code(ErrorCode::ReadOnly);
    }
    ScopedPlatformLock guard(mount_->mutex);
    if (mount_->busyMaintenance || mount_->hasOtherKeyLocks(this)) {
        return make_error_code(ErrorCode::Busy);
    }
    mount_->busyMaintenance = true;
    const std::error_code ec = mount_->storage.saveCheckpoint();
    mount_->busyMaintenance = false;
    return notifyError(ec, ModuleId::Checkpoint, "checkpoint");
}

std::error_code SmartKV::compact() noexcept {
    if (!initialized_ || mount_ == nullptr) {
        return make_error_code(ErrorCode::NotInitialized);
    }
    if (readOnly_) {
        return make_error_code(ErrorCode::ReadOnly);
    }
    ScopedPlatformLock guard(mount_->mutex);
    if (mount_->busyMaintenance || mount_->hasOtherKeyLocks(this)) {
        return make_error_code(ErrorCode::Busy);
    }
    mount_->busyMaintenance = true;
    const std::error_code ec = mount_->storage.compact();
    mount_->busyMaintenance = false;
    return notifyError(ec, ModuleId::Compaction, "compact");
}

bool SmartKV::maintenanceNeeded() const noexcept {
    if (!initialized_ || mount_ == nullptr) {
        return false;
    }
    ScopedPlatformLock guard(mount_->mutex);
    return mount_->storage.needsMaintenance();
}

std::error_code SmartKV::tick() noexcept {
    if (!initialized_ || mount_ == nullptr) {
        return make_error_code(ErrorCode::NotInitialized);
    }
    if (readOnly_) {
        return ok();
    }
    ScopedPlatformLock guard(mount_->mutex);
    if (mount_->busyMaintenance || mount_->hasOtherKeyLocks(this)) {
        return ok();
    }
    mount_->busyMaintenance = true;
    const std::error_code ec = mount_->storage.tick();
    mount_->busyMaintenance = false;
    return notifyError(ec, ModuleId::Storage, "tick");
}

std::error_code SmartKV::forEachKey(const char* prefix, KeyListVisitor visitor, void* userData) noexcept {
    if (!initialized_ || mount_ == nullptr) {
        return notifyError(make_error_code(ErrorCode::NotInitialized), ModuleId::Core, "forEachKey");
    }
    ScopedPlatformLock guard(mount_->mutex);
    return notifyError(mount_->storage.forEachKey(prefix, visitor, userData),
                       ModuleId::Storage, "forEachKey");
}

uint32_t SmartKV::countKeys(const char* prefix) noexcept {
    if (!initialized_ || mount_ == nullptr) {
        return 0;
    }
    ScopedPlatformLock guard(mount_->mutex);
    return mount_->storage.countKeys(prefix);
}

std::error_code SmartKV::verifyIntegrity(uint32_t& outValidRecords,
                                         uint32_t& outCorruptRecords) noexcept {
    if (!initialized_ || mount_ == nullptr) {
        outValidRecords = 0;
        outCorruptRecords = 0;
        return make_error_code(ErrorCode::NotInitialized);
    }
    ScopedPlatformLock guard(mount_->mutex);
    return notifyError(mount_->storage.verifyIntegrity(outValidRecords, outCorruptRecords),
                       ModuleId::Storage, "verifyIntegrity");
}

EngineStats SmartKV::stats() const noexcept {
    EngineStats s{};
    if (mount_ != nullptr) {
        ScopedPlatformLock guard(mount_->mutex);
        if (mount_->pool != nullptr) {
            s.memory = mount_->pool->stats();
        }
        s.cache = mount_->cache.stats();
        s.index = mount_->index.stats();
        s.storage = mount_->storage.stats();
    }
    s.diagnostics = Logger::instance().stats();
    return s;
}

CacheStats SmartKV::cacheStats() const noexcept {
    if (mount_ == nullptr) {
        return CacheStats{};
    }
    ScopedPlatformLock guard(mount_->mutex);
    return mount_->cache.stats();
}

void SmartKV::clearCache() noexcept {
    if (mount_ == nullptr) {
        return;
    }
    ScopedPlatformLock guard(mount_->mutex);
    mount_->cache.clear();
    if (mount_->pool != nullptr) {
        mount_->pool->releaseEmptyPages();
    }
}

std::error_code SmartKV::configureCache(const CacheConfig& cacheConfig) noexcept {
    if (!initialized_ || mount_ == nullptr) {
        return make_error_code(ErrorCode::NotInitialized);
    }
    if (cacheConfig.enabled && cacheConfig.maxBytes > mount_->config.memory.maxCacheBytes) {
        return make_error_code(ErrorCode::InvalidCacheConfiguration);
    }
    ScopedPlatformLock guard(mount_->mutex);
    config_.cache = cacheConfig;
    mount_->config.cache = cacheConfig;
    return mount_->cache.reconfigure(cacheConfig);
}

void SmartKV::ageCache() noexcept {
    if (mount_ == nullptr) {
        return;
    }
    ScopedPlatformLock guard(mount_->mutex);
    mount_->cache.age();
}

std::error_code SmartKV::setMemoryBudget(uint32_t maxPoolBytes) noexcept {
    if (!initialized_ || pool_ == nullptr) {
        return make_error_code(ErrorCode::NotInitialized);
    }
    SharedRuntime& rt = SharedRuntime::instance();
    ScopedPlatformLock globalGuard(rt.globalMutex);
    const std::error_code ec = pool_->setBudget(maxPoolBytes);
    config_.memory = pool_->config();
    if (mount_ != nullptr) {
        mount_->config.memory = pool_->config();
    }
    SKV_MLOGI_P(ModuleId::Memory, "SKV.MEM",
              "Memory budget updated to %lu B (used=%lu B, idxLimit=%lu B, cchLimit=%lu B)",
              static_cast<unsigned long>(maxPoolBytes),
              static_cast<unsigned long>(pool_->stats().currentBytes),
              static_cast<unsigned long>(pool_->stats().effectiveIndexLimit),
              static_cast<unsigned long>(pool_->stats().effectiveCacheLimit));
    return notifyError(ec, ModuleId::Memory, "setMemoryBudget");
}

void SmartKV::rebalanceMemory() noexcept {
    if (pool_ == nullptr) {
        return;
    }
    SharedRuntime& rt = SharedRuntime::instance();
    ScopedPlatformLock globalGuard(rt.globalMutex);
    pool_->rebalance();
}

void SmartKV::setLogLevel(LogLevel level) noexcept {
    config_.logging.consoleLevel = level;
    Logger::instance().setConsoleLevel(level);
}

void SmartKV::setModuleLogLevel(ModuleId module, LogLevel level) noexcept {
    Logger::instance().setModuleLevel(module, level);
}

void SmartKV::setConsoleLogging(bool enabled) noexcept {
    config_.logging.enabled = enabled;
    Logger::instance().setEnabled(enabled);
}

void SmartKV::setPersistentLogging(bool enabled) noexcept {
#if SKV_ENABLE_PERSISTENT_LOG
    config_.logging.persistentEnabled = enabled;
    Logger::instance().setPersistentEnabled(enabled);
#else
    (void)enabled;
#endif
}

std::error_code SmartKV::rotateLogs() noexcept {
    return Logger::instance().rotatePersistent();
}

} // namespace smartkv
