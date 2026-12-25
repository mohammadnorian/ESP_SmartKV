/**
 * @file MemoryPool.h
 * @brief Budget-enforced incremental slab/pool allocator for ESP8266/ESP32 RAM optimization.
 *
 * Uses five fixed-size allocation classes (16, 32, 64, 128, 256 bytes) organized into
 * small incrementally allocated pages with zero per-slot header overhead. Completely unused
 * pages are released immediately when releaseEmptyPages is enabled.
 *
 * Ownership rule: every allocation returned by allocate() must be returned to the same
 * MemoryPool instance via deallocate() with the matching @p size and @p tag.
 */

#ifndef SMARTKV_MEMORY_POOL_H
#define SMARTKV_MEMORY_POOL_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>
#include <vector>

#include "smartkv/Config.h"
#include "smartkv/Types.h"

/**
 * @brief Optional switch to back MemoryPool pages via std::allocator<uint8_t>.
 *
 * Defaults to 0 on -fno-exceptions embedded targets (ESP8266/ESP32) so OOM returns nullptr
 * gracefully instead of calling abort() via throwing ::operator new.
 * PoolAllocator<T> always satisfies the full C++17 std::allocator / allocator_traits contract
 * and falls back to std::allocator<T> whenever no MemoryPool is attached.
 */
#ifndef SKV_USE_STD_ALLOCATOR
#  define SKV_USE_STD_ALLOCATOR 0
#endif

namespace smartkv {

/**
 * @brief Subsystem attribution tag for strict per-module budget accounting.
 */
enum class MemoryTag : uint8_t {
    General = 0, /**< Temporary/general internal buffers. */
    Index = 1,   /**< Linear Hashing index bucket pages and tables. */
    Cache = 2    /**< TinyLFU + LRU cache entries and pooled payloads. */
};

/**
 * @brief Callback invoked under memory pressure so nonessential owners (e.g. CacheEngine)
 *        can evict entries and release pages before an allocation fails.
 *
 * @param neededBytes Approximate bytes required by the pending allocation.
 * @param userData    Opaque owner context pointer.
 * @return True if some memory was reclaimed and the allocator should retry.
 */
using PressureCallback = bool (*)(size_t neededBytes, void* userData);

/**
 * @brief Fixed-size class slab allocator with strict budget tracking and zero per-slot headers.
 */
class MemoryPool {
public:
    static constexpr uint8_t kNumClasses = 5;
    static constexpr uint16_t kClassSizes[kNumClasses] = {16, 32, 64, 128, 256};
    static constexpr uint8_t  kSlotsPerPage[kNumClasses] = {16, 8, 4, 4, 2};
    static constexpr uint8_t  kCompactSlotsPerPage[kNumClasses] = {4, 2, 2, 1, 1};

    MemoryPool() noexcept : hasBorrow_(false), inReclaim_(false) {}
    ~MemoryPool() noexcept;

    MemoryPool(const MemoryPool&) = delete;
    MemoryPool& operator=(const MemoryPool&) = delete;

    /**
     * @brief Configures memory budgets without eagerly allocating any pages.
     */
    void configure(const MemoryConfig& config) noexcept;

    /**
     * @brief Registers a reclamation hook invoked when an allocation hits a limit.
     */
    void setPressureCallback(PressureCallback cb, void* userData) noexcept;

    /**
     * @brief Allocates at least @p size bytes attributed to @p tag.
     *
     * @param size Requested byte count (must be > 0).
     * @param tag  Owning subsystem for per-module limit checks.
     * @return Aligned pointer on success, or nullptr if budget/heap is exhausted.
     */
    void* allocate(size_t size, MemoryTag tag = MemoryTag::General) noexcept;

    /**
     * @brief Returns a previously allocated block to the pool (or heap if oversized).
     *
     * @param ptr  Pointer returned by allocate() (nullptr is ignored safely).
     * @param size Exact size originally passed to allocate().
     * @param tag  Exact MemoryTag originally passed to allocate().
     */
    void deallocate(void* ptr, size_t size, MemoryTag tag = MemoryTag::General) noexcept;

    /**
     * @brief Releases all completely unused slab pages back to the system heap.
     * @return Number of pages freed.
     */
    uint16_t releaseEmptyPages() noexcept;

    /**
     * @brief Releases every page owned by the pool (call only after all users freed blocks).
     */
    void reset() noexcept;

    /**
     * @brief Returns the rounded-up slab size class for @p requestedSize, or @p requestedSize if > 256.
     */
    static size_t effectiveSize(size_t requestedSize) noexcept;

    /**
     * @brief Returns true if allocating @p bytes for @p tag fits inside configured limits.
     */
    bool canAllocate(size_t bytes, MemoryTag tag) const noexcept;

    /**
     * @brief Returns currently unallocated bytes inside the configured MemoryPool budget.
     *        Uses pageAllocatedBytes when enforceHardPageLimit is enabled, else currentBytes.
     */
    uint32_t availableBudgetBytes() const noexcept;

    /**
     * @brief Returns the largest slab size class (in bytes) that currently has at least one
     *        idle free slot in an already-allocated SlabPage (0 if no free slot exists).
     */
    uint16_t largestFreeSlabSlot() const noexcept;

    /**
     * @brief Updates the total hard RAM ceiling at runtime and trims reclaimable memory immediately.
     *
     * Adjusts Index/Cache soft limits proportionally while preserving existing allocations.
     * @return Success if current usage fits within @p maxTotalBytes, or InvalidMemoryBudget/OutOfMemory.
     */
    std::error_code setBudget(uint32_t maxTotalBytes) noexcept;

    /**
     * @brief Dynamically rebalances soft Index/Cache ceilings based on current slack usage.
     */
    void rebalance() noexcept;

    /**
     * @brief Returns current memory telemetry snapshot (including adaptive borrowing metrics).
     */
    MemoryStats stats() const noexcept { return stats_; }

    /**
     * @brief Returns the currently configured MemoryConfig.
     */
    const MemoryConfig& config() const noexcept { return config_; }

private:
    struct SlabPage {
        SlabPage* next = nullptr;
        uint32_t usedMask = 0;     /**< Bit i == 1 means slot i is currently leased. */
        uint8_t classIndex = 0;
        uint8_t usedCount = 0;
        uint8_t slotCount = 0;
        uint8_t reserved = 0;

        uint8_t* payload() noexcept {
            // Aligned right after header (sizeof(SlabPage) padded to 8 bytes on 32/64-bit).
            return reinterpret_cast<uint8_t*>(this) + headerSize();
        }
        static constexpr size_t headerSize() noexcept {
            return (sizeof(SlabPage) + 7u) & ~static_cast<size_t>(7u);
        }
    };

    static int8_t findClassIndex(size_t size) noexcept;
    SlabPage* createPage(uint8_t classIndex) noexcept;
    void destroyPage(SlabPage* page) noexcept;
    void addTagBytes(MemoryTag tag, size_t bytes) noexcept;
    void subTagBytes(MemoryTag tag, size_t bytes) noexcept;
    bool checkTagLimit(MemoryTag tag, size_t addBytes) const noexcept;
    bool tryBorrowBudget(MemoryTag tag, size_t addBytes) noexcept;
    void refreshEffectiveLimits() noexcept;

    MemoryConfig config_{};
    MemoryStats stats_{};
    SlabPage* pages_[kNumClasses]{};
    PressureCallback pressureCb_ = nullptr;
    void* pressureUserData_ = nullptr;
    uint16_t cooldownCounter_ = 0; /**< Skips futile reclaim scans during sustained pressure. */
    bool hasBorrow_ : 1;           /**< Fast-path flag: true only while soft limits are shifted. */
    bool inReclaim_ : 1;
};

// ---------------------------------------------------------------------------
// C++17 std::allocator-compatible adapter backed by MemoryPool (with std::allocator fallback)
// ---------------------------------------------------------------------------

/**
 * @brief STL/C++17 allocator adapter routing container allocations through SmartKV's MemoryPool.
 *
 * When constructed with a valid MemoryPool*, all allocations obey SmartKV's slab size classes,
 * memory budgets, and cooperative cache-eviction pressure hooks.
 * When default-constructed (pool == nullptr), delegates transparently to std::allocator<T>.
 *
 * @tparam T Element type to allocate.
 */
template <typename T>
class PoolAllocator {
public:
    using value_type = T;
    using propagate_on_container_copy_assignment = std::true_type;
    using propagate_on_container_move_assignment = std::true_type;
    using propagate_on_container_swap = std::true_type;
    using is_always_equal = std::false_type;

    template <typename U>
    struct rebind {
        using other = PoolAllocator<U>;
    };

    /** @brief Default constructor using std::allocator<T> fallback. */
    constexpr PoolAllocator() noexcept = default;

    /** @brief Constructs an allocator backed by @p pool and attributed to @p tag. */
    explicit PoolAllocator(MemoryPool* pool, MemoryTag tag = MemoryTag::General) noexcept
        : pool_(pool), tag_(tag) {}

    /** @brief Rebinding converting constructor required by std::allocator_traits. */
    template <typename U>
    PoolAllocator(const PoolAllocator<U>& other) noexcept
        : pool_(other.pool()), tag_(other.tag()) {}

    T* allocate(size_t n) noexcept {
        const size_t bytes = n * sizeof(T);
        if (pool_ != nullptr) {
            void* ptr = pool_->allocate(bytes, tag_);
            if (ptr != nullptr) {
                return static_cast<T*>(ptr);
            }
            return nullptr;
        }
        std::allocator<T> fallback{};
        return std::allocator_traits<std::allocator<T>>::allocate(fallback, n);
    }

    void deallocate(T* ptr, size_t n) noexcept {
        if (ptr == nullptr) {
            return;
        }
        if (pool_ != nullptr) {
            pool_->deallocate(ptr, n * sizeof(T), tag_);
            return;
        }
        std::allocator<T> fallback{};
        std::allocator_traits<std::allocator<T>>::deallocate(fallback, ptr, n);
    }

    MemoryPool* pool() const noexcept { return pool_; }
    MemoryTag tag() const noexcept { return tag_; }

    template <typename U>
    bool operator==(const PoolAllocator<U>& other) const noexcept {
        return pool_ == other.pool();
    }

    template <typename U>
    bool operator!=(const PoolAllocator<U>& other) const noexcept {
        return pool_ != other.pool();
    }

private:
    MemoryPool* pool_ = nullptr;
    MemoryTag tag_ = MemoryTag::General;
};

/** @brief Convenience alias for std::vector backed by SmartKV's MemoryPool. */
template <typename T>
using PooledVector = std::vector<T, PoolAllocator<T>>;

} // namespace smartkv

#endif // SMARTKV_MEMORY_POOL_H
