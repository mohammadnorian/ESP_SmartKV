/**
 * @file MemoryPool.cpp
 * @brief Implementation of SmartKV incremental slab/pool allocator with compact pages,
 *        hard real-heap ceiling, and zero-overhead lazy adaptive balancing.
 */

#include "smartkv/MemoryPool.h"

#include <cstdlib>
#include <cstring>

#include "smartkv/Error.h"

namespace smartkv {

constexpr uint16_t MemoryPool::kClassSizes[MemoryPool::kNumClasses];
constexpr uint8_t  MemoryPool::kSlotsPerPage[MemoryPool::kNumClasses];
constexpr uint8_t  MemoryPool::kCompactSlotsPerPage[MemoryPool::kNumClasses];

MemoryPool::~MemoryPool() noexcept {
    reset();
}

void MemoryPool::configure(const MemoryConfig& config) noexcept {
    config_ = config;
    cooldownCounter_ = 0;
    refreshEffectiveLimits();
}

void MemoryPool::setPressureCallback(PressureCallback cb, void* userData) noexcept {
    pressureCb_ = cb;
    pressureUserData_ = userData;
}

int8_t MemoryPool::findClassIndex(size_t size) noexcept {
    for (uint8_t i = 0; i < kNumClasses; ++i) {
        if (size <= kClassSizes[i]) {
            return static_cast<int8_t>(i);
        }
    }
    return -1;
}

size_t MemoryPool::effectiveSize(size_t requestedSize) noexcept {
    if (requestedSize == 0) {
        return 0;
    }
    const int8_t idx = findClassIndex(requestedSize);
    return (idx >= 0) ? kClassSizes[idx] : requestedSize;
}

void MemoryPool::refreshEffectiveLimits() noexcept {
    uint32_t idxLimit = config_.maxIndexBytes;
    uint32_t cchLimit = config_.maxCacheBytes;
    uint32_t borrowedToCache = 0;
    uint32_t borrowedToIndex = 0;

    if (config_.adaptiveBalancing) {
        if (stats_.cacheBytes > config_.maxCacheBytes) {
            borrowedToCache = stats_.cacheBytes - config_.maxCacheBytes;
            cchLimit = stats_.cacheBytes;
            if (idxLimit > borrowedToCache + config_.minIndexReserveBytes) {
                idxLimit -= borrowedToCache;
            } else {
                idxLimit = (config_.minIndexReserveBytes < config_.maxTotalBytes)
                    ? config_.minIndexReserveBytes
                    : config_.maxIndexBytes;
            }
        }
        if (stats_.indexBytes > config_.maxIndexBytes) {
            borrowedToIndex = stats_.indexBytes - config_.maxIndexBytes;
            idxLimit = stats_.indexBytes;
            if (cchLimit > borrowedToIndex) {
                cchLimit -= borrowedToIndex;
            } else {
                cchLimit = 0;
            }
        }
    }

    hasBorrow_ = (borrowedToCache > 0 || borrowedToIndex > 0);
    stats_.effectiveIndexLimit = idxLimit;
    stats_.effectiveCacheLimit = cchLimit;
    stats_.borrowedToCacheBytes = borrowedToCache;
    stats_.borrowedToIndexBytes = borrowedToIndex;
}

void MemoryPool::rebalance() noexcept {
    // Explicit rebalance bypasses cooldown and trims cache back inside limits.
    cooldownCounter_ = 0;
    if (!config_.adaptiveBalancing) {
        refreshEffectiveLimits();
        return;
    }
    const uint32_t used = config_.enforceHardPageLimit ? stats_.pageAllocatedBytes : stats_.currentBytes;
    if (used > config_.maxTotalBytes && !inReclaim_ && pressureCb_ != nullptr) {
        inReclaim_ = true;
        for (uint8_t step = 0; step < 8 &&
             (config_.enforceHardPageLimit ? stats_.pageAllocatedBytes : stats_.currentBytes) > config_.maxTotalBytes;
             ++step) {
            if (!pressureCb_(used - config_.maxTotalBytes, pressureUserData_)) {
                break;
            }
            releaseEmptyPages();
        }
        inReclaim_ = false;
    }
    refreshEffectiveLimits();
}

std::error_code MemoryPool::setBudget(uint32_t maxTotalBytes) noexcept {
    if (maxTotalBytes < 512u) {
        return make_error_code(ErrorCode::InvalidMemoryBudget);
    }
    config_.maxTotalBytes = maxTotalBytes;
    config_.compactPages = (maxTotalBytes <= 2048u);
    config_.enforceHardPageLimit = (maxTotalBytes <= 2048u);

    if (maxTotalBytes <= 768u) {
        config_.maxIndexBytes = maxTotalBytes - 96u;
        config_.maxCacheBytes = 0u;
    } else if (maxTotalBytes <= 1536u) {
        config_.maxIndexBytes = (maxTotalBytes * 50u) / 100u;
        config_.maxCacheBytes = (maxTotalBytes * 40u) / 100u;
    } else {
        uint32_t idxBytes = (maxTotalBytes * 30u) / 100u;
        uint32_t cchBytes = (maxTotalBytes * 55u) / 100u;
        if (idxBytes < 512u) idxBytes = 512u;
        if (idxBytes > maxTotalBytes - 256u) idxBytes = maxTotalBytes - 256u;
        config_.maxIndexBytes = idxBytes;
        config_.maxCacheBytes = cchBytes;
    }

    rebalance();
    const uint32_t used = config_.enforceHardPageLimit ? stats_.pageAllocatedBytes : stats_.currentBytes;
    return (used <= config_.maxTotalBytes)
        ? ok()
        : make_error_code(ErrorCode::OutOfMemory);
}

bool MemoryPool::checkTagLimit(MemoryTag tag, size_t addBytes) const noexcept {
    if (stats_.currentBytes + addBytes > config_.maxTotalBytes) {
        return false;
    }
    if (tag == MemoryTag::Index && stats_.indexBytes + addBytes > config_.maxIndexBytes) {
        return false;
    }
    if (tag == MemoryTag::Cache && stats_.cacheBytes + addBytes > config_.maxCacheBytes) {
        return false;
    }
    return true;
}

bool MemoryPool::tryBorrowBudget(MemoryTag tag, size_t addBytes) noexcept {
    if (!config_.adaptiveBalancing) {
        return false;
    }
    if (stats_.currentBytes + addBytes > config_.maxTotalBytes) {
        return false;
    }
    const uint32_t globalSlack = config_.maxTotalBytes - static_cast<uint32_t>(stats_.currentBytes);
    if (tag == MemoryTag::Cache) {
        const uint32_t indexPlusReserve = stats_.indexBytes + config_.minIndexReserveBytes;
        if (indexPlusReserve + addBytes <= config_.maxTotalBytes && addBytes <= globalSlack) {
            ++stats_.rebalanceEvents;
            return true;
        }
        return false;
    }
    if (addBytes <= globalSlack) {
        ++stats_.rebalanceEvents;
        return true;
    }
    return false;
}

bool MemoryPool::canAllocate(size_t bytes, MemoryTag tag) const noexcept {
    if (bytes == 0) {
        return true;
    }
    const size_t eff = effectiveSize(bytes);
    if (checkTagLimit(tag, eff)) {
        return true;
    }
    if (!config_.adaptiveBalancing || stats_.currentBytes + eff > config_.maxTotalBytes) {
        return false;
    }
    if (tag == MemoryTag::Cache) {
        return (stats_.indexBytes + config_.minIndexReserveBytes + eff <= config_.maxTotalBytes);
    }
    return true;
}

uint32_t MemoryPool::availableBudgetBytes() const noexcept {
    const uint32_t used = config_.enforceHardPageLimit ? stats_.pageAllocatedBytes : stats_.currentBytes;
    return (config_.maxTotalBytes > used) ? (config_.maxTotalBytes - used) : 0u;
}

uint16_t MemoryPool::largestFreeSlabSlot() const noexcept {
    for (int8_t c = static_cast<int8_t>(kNumClasses) - 1; c >= 0; --c) {
        SlabPage* page = pages_[c];
        while (page != nullptr) {
            if (page->usedCount < page->slotCount) {
                return kClassSizes[c];
            }
            page = page->next;
        }
    }
    return 0u;
}

void MemoryPool::addTagBytes(MemoryTag tag, size_t bytes) noexcept {
    stats_.currentBytes += static_cast<uint32_t>(bytes);
    if (stats_.currentBytes > stats_.peakBytes) {
        stats_.peakBytes = stats_.currentBytes;
    }
    if (tag == MemoryTag::Index) {
        stats_.indexBytes += static_cast<uint32_t>(bytes);
    } else if (tag == MemoryTag::Cache) {
        stats_.cacheBytes += static_cast<uint32_t>(bytes);
    }
    // Zero-overhead fast path: skip limit recalculation unless borrowing is actually active/crossed.
    if (hasBorrow_ ||
        stats_.cacheBytes > config_.maxCacheBytes ||
        stats_.indexBytes > config_.maxIndexBytes) {
        refreshEffectiveLimits();
    }
}

void MemoryPool::subTagBytes(MemoryTag tag, size_t bytes) noexcept {
    const uint32_t dec = static_cast<uint32_t>(bytes);
    stats_.currentBytes = (stats_.currentBytes >= dec) ? (stats_.currentBytes - dec) : 0;
    if (tag == MemoryTag::Index) {
        stats_.indexBytes = (stats_.indexBytes >= dec) ? (stats_.indexBytes - dec) : 0;
    } else if (tag == MemoryTag::Cache) {
        stats_.cacheBytes = (stats_.cacheBytes >= dec) ? (stats_.cacheBytes - dec) : 0;
    }
    // Re-enable reclamation immediately once real memory is freed.
    cooldownCounter_ = 0;
    if (hasBorrow_) {
        refreshEffectiveLimits();
    }
}

MemoryPool::SlabPage* MemoryPool::createPage(uint8_t classIndex) noexcept {
    if (stats_.allocatedPages >= config_.maxTotalPages) {
        return nullptr;
    }
    const size_t slotSize = kClassSizes[classIndex];
    uint8_t slotCount = config_.compactPages
        ? kCompactSlotsPerPage[classIndex]
        : kSlotsPerPage[classIndex];

    // Dynamically shrink slotCount so tight budgets aren't blown by idle slots.
    if ((config_.compactPages || config_.enforceHardPageLimit) &&
        stats_.pageAllocatedBytes < config_.maxTotalBytes) {
        const size_t remaining = config_.maxTotalBytes - stats_.pageAllocatedBytes;
        while (slotCount > 1u &&
               SlabPage::headerSize() + slotSize * slotCount > remaining) {
            --slotCount;
        }
    }

    const size_t totalSize = SlabPage::headerSize() + slotSize * slotCount;
    if (config_.enforceHardPageLimit &&
        stats_.pageAllocatedBytes + totalSize > config_.maxTotalBytes) {
        return nullptr;
    }

    void* raw = nullptr;
#if SKV_USE_STD_ALLOCATOR
    std::allocator<uint8_t> alloc{};
    raw = std::allocator_traits<std::allocator<uint8_t>>::allocate(alloc, totalSize);
#else
    raw = std::malloc(totalSize);
#endif
    if (raw == nullptr) {
        return nullptr;
    }

    auto* page = static_cast<SlabPage*>(raw);
    page->next = pages_[classIndex];
    page->usedMask = 0;
    page->classIndex = classIndex;
    page->usedCount = 0;
    page->slotCount = slotCount;
    page->reserved = 0;

    pages_[classIndex] = page;
    ++stats_.allocatedPages;
    stats_.freeSlots += slotCount;
    stats_.pageAllocatedBytes += static_cast<uint32_t>(totalSize);
    return page;
}

void MemoryPool::destroyPage(SlabPage* page) noexcept {
    const size_t totalSize = SlabPage::headerSize() +
                             static_cast<size_t>(kClassSizes[page->classIndex]) * page->slotCount;
    if (stats_.allocatedPages > 0) {
        --stats_.allocatedPages;
    }
    if (stats_.freeSlots >= page->slotCount) {
        stats_.freeSlots -= page->slotCount;
    } else {
        stats_.freeSlots = 0;
    }
    stats_.pageAllocatedBytes = (stats_.pageAllocatedBytes >= totalSize)
        ? (stats_.pageAllocatedBytes - static_cast<uint32_t>(totalSize))
        : 0;
#if SKV_USE_STD_ALLOCATOR
    std::allocator<uint8_t> alloc{};
    std::allocator_traits<std::allocator<uint8_t>>::deallocate(
        alloc, reinterpret_cast<uint8_t*>(page), totalSize);
#else
    std::free(page);
#endif
}

void* MemoryPool::allocate(size_t size, MemoryTag tag) noexcept {
    if (size == 0) {
        return nullptr;
    }

    const int8_t cls = findClassIndex(size);
    const size_t chargeBytes = (cls >= 0) ? kClassSizes[cls] : size;

    // 1. O(1) fast path check (soft limit -> optional lazy borrow).
    bool allowed = checkTagLimit(tag, chargeBytes) || tryBorrowBudget(tag, chargeBytes);

    // 2. If still tight, reclaim from Cache with cooldown hysteresis to avoid CPU thrashing.
    if (!allowed) {
        ++stats_.pressureEvents;
        if (cooldownCounter_ > 0) {
            --cooldownCounter_;
            ++stats_.allocationFailures;
            return nullptr;
        }
        if (!inReclaim_ && pressureCb_ != nullptr && tag != MemoryTag::Cache) {
            inReclaim_ = true;
            bool reclaimedAny = false;
            for (uint8_t step = 0; step < 8u && !allowed; ++step) {
                if (!pressureCb_(chargeBytes, pressureUserData_)) {
                    break;
                }
                reclaimedAny = true;
                releaseEmptyPages();
                allowed = checkTagLimit(tag, chargeBytes) || tryBorrowBudget(tag, chargeBytes);
            }
            inReclaim_ = false;
            if (!reclaimedAny && !allowed) {
                cooldownCounter_ = config_.rebalanceCooldown;
            }
        }
        if (!allowed) {
            ++stats_.allocationFailures;
            return nullptr;
        }
    }

    // Oversized (> 256 B) request goes straight to system heap / std::allocator, hard-limit tracked.
    if (cls < 0) {
        if (config_.enforceHardPageLimit &&
            stats_.pageAllocatedBytes + chargeBytes > config_.maxTotalBytes) {
            ++stats_.allocationFailures;
            return nullptr;
        }
#if SKV_USE_STD_ALLOCATOR
        std::allocator<uint8_t> alloc{};
        void* ptr = std::allocator_traits<std::allocator<uint8_t>>::allocate(alloc, size);
#else
        void* ptr = std::malloc(size);
#endif
        if (ptr == nullptr) {
            ++stats_.pressureEvents;
            if (!inReclaim_ && pressureCb_ != nullptr && cooldownCounter_ == 0) {
                inReclaim_ = true;
                pressureCb_(size, pressureUserData_);
                releaseEmptyPages();
                inReclaim_ = false;
#if SKV_USE_STD_ALLOCATOR
                ptr = std::allocator_traits<std::allocator<uint8_t>>::allocate(alloc, size);
#else
                ptr = std::malloc(size);
#endif
            }
        }
        if (ptr == nullptr) {
            cooldownCounter_ = config_.rebalanceCooldown;
            ++stats_.allocationFailures;
            return nullptr;
        }
        stats_.pageAllocatedBytes += static_cast<uint32_t>(chargeBytes);
        addTagBytes(tag, chargeBytes);
        return ptr;
    }

    const uint8_t classIndex = static_cast<uint8_t>(cls);

    // Search live pages of this size class for a free slot (zero page overhead!).
    SlabPage* page = pages_[classIndex];
    while (page != nullptr && page->usedCount >= page->slotCount) {
        page = page->next;
    }

    if (page == nullptr) {
        page = createPage(classIndex);
        if (page == nullptr && !inReclaim_ && pressureCb_ != nullptr &&
            tag != MemoryTag::Cache && cooldownCounter_ == 0) {
            ++stats_.pressureEvents;
            inReclaim_ = true;
            bool reclaimedAny = false;
            for (uint8_t step = 0; step < 4u && page == nullptr; ++step) {
                if (!pressureCb_(chargeBytes, pressureUserData_)) {
                    break;
                }
                reclaimedAny = true;
                releaseEmptyPages();
                page = createPage(classIndex);
            }
            inReclaim_ = false;
            if (!reclaimedAny && page == nullptr) {
                cooldownCounter_ = config_.rebalanceCooldown;
            }
        }
        if (page == nullptr) {
            ++stats_.allocationFailures;
            return nullptr;
        }
    }

    for (uint8_t i = 0; i < page->slotCount; ++i) {
        const uint32_t bit = 1u << i;
        if ((page->usedMask & bit) == 0) {
            page->usedMask |= bit;
            ++page->usedCount;
            if (stats_.freeSlots > 0) {
                --stats_.freeSlots;
            }
            addTagBytes(tag, chargeBytes);
            return page->payload() + static_cast<size_t>(i) * kClassSizes[classIndex];
        }
    }

    ++stats_.allocationFailures;
    return nullptr;
}

void MemoryPool::deallocate(void* ptr, size_t size, MemoryTag tag) noexcept {
    if (ptr == nullptr || size == 0) {
        return;
    }

    const int8_t cls = findClassIndex(size);
    if (cls < 0) {
#if SKV_USE_STD_ALLOCATOR
        std::allocator<uint8_t> alloc{};
        std::allocator_traits<std::allocator<uint8_t>>::deallocate(
            alloc, static_cast<uint8_t*>(ptr), size);
#else
        std::free(ptr);
#endif
        const uint32_t dec = static_cast<uint32_t>(size);
        stats_.pageAllocatedBytes = (stats_.pageAllocatedBytes >= dec)
            ? (stats_.pageAllocatedBytes - dec)
            : 0;
        subTagBytes(tag, size);
        return;
    }

    const uint8_t classIndex = static_cast<uint8_t>(cls);
    const size_t slotSize = kClassSizes[classIndex];
    const auto* bytePtr = static_cast<const uint8_t*>(ptr);

    SlabPage* prev = nullptr;
    SlabPage* page = pages_[classIndex];
    while (page != nullptr) {
        uint8_t* base = page->payload();
        const size_t span = slotSize * page->slotCount;
        if (bytePtr >= base && bytePtr < base + span) {
            const size_t offset = static_cast<size_t>(bytePtr - base);
            const uint8_t slot = static_cast<uint8_t>(offset / slotSize);
            const uint32_t bit = 1u << slot;
            if (page->usedMask & bit) {
                page->usedMask &= ~bit;
                if (page->usedCount > 0) {
                    --page->usedCount;
                }
                ++stats_.freeSlots;
                subTagBytes(tag, slotSize);
            }
            if (page->usedCount == 0 && config_.releaseEmptyPages) {
                if (prev != nullptr) {
                    prev->next = page->next;
                } else {
                    pages_[classIndex] = page->next;
                }
                destroyPage(page);
            }
            return;
        }
        prev = page;
        page = page->next;
    }
}

uint16_t MemoryPool::releaseEmptyPages() noexcept {
    uint16_t freed = 0;
    for (uint8_t c = 0; c < kNumClasses; ++c) {
        SlabPage* prev = nullptr;
        SlabPage* page = pages_[c];
        while (page != nullptr) {
            SlabPage* next = page->next;
            if (page->usedCount == 0) {
                if (prev != nullptr) {
                    prev->next = next;
                } else {
                    pages_[c] = next;
                }
                destroyPage(page);
                ++freed;
            } else {
                prev = page;
            }
            page = next;
        }
    }
    return freed;
}

void MemoryPool::reset() noexcept {
    for (uint8_t c = 0; c < kNumClasses; ++c) {
        SlabPage* page = pages_[c];
        while (page != nullptr) {
            SlabPage* next = page->next;
#if SKV_USE_STD_ALLOCATOR
            const size_t totalSize = SlabPage::headerSize() +
                                     static_cast<size_t>(kClassSizes[page->classIndex]) * page->slotCount;
            std::allocator<uint8_t> alloc{};
            std::allocator_traits<std::allocator<uint8_t>>::deallocate(
                alloc, reinterpret_cast<uint8_t*>(page), totalSize);
#else
            std::free(page);
#endif
            page = next;
        }
        pages_[c] = nullptr;
    }
    cooldownCounter_ = 0;
    hasBorrow_ = false;
    stats_ = MemoryStats{};
}

} // namespace smartkv
