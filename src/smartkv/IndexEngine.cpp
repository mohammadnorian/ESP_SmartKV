/**
 * @file IndexEngine.cpp
 * @brief Implementation of SmartKV incremental Linear Hashing index.
 */

#include "smartkv/IndexEngine.h"

#include <cstring>

namespace smartkv {

IndexEngine::~IndexEngine() noexcept {
    clear();
}

std::error_code IndexEngine::init(MemoryPool* pool, uint16_t maxActiveKeys, uint16_t maxIndexPages) noexcept {
    if (pool == nullptr || maxActiveKeys == 0) {
        return make_error_code(ErrorCode::InvalidIndexConfiguration);
    }
    clear();
    pool_ = pool;
    maxActiveKeys_ = maxActiveKeys;
    // Allow generous bucket ceiling derived from maxIndexPages (at least initial 4 buckets).
    const uint16_t minBuckets = kInitialBuckets;
    const uint16_t desired = static_cast<uint16_t>(maxIndexPages * 2u);
    maxBuckets_ = (desired < minBuckets) ? minBuckets : desired;
    const uint16_t hardCap = static_cast<uint16_t>(
        (kMaxPrimaryChunks + kMaxOverflowChunks) * kBucketsPerChunk);
    if (maxBuckets_ > hardCap) {
        maxBuckets_ = hardCap;
    }

    // Lazily allocate only the initial 4 buckets (256 B total = 1 slab page).
    for (uint16_t i = 0; i < kInitialBuckets; ++i) {
        SlotIndex idx = kInvalidSlot;
        if (allocatePrimaryBucket(idx) == nullptr) {
            clear();
            return make_error_code(ErrorCode::IndexMemoryLimitReached);
        }
    }
    level_ = 0;
    splitPtr_ = 0;
    stats_.primaryBuckets = primaryCount_;
    stats_.bucketCount = primaryCount_;
    return ok();
}

void IndexEngine::clear() noexcept {
    if (pool_ != nullptr) {
        const size_t chunkBytes = sizeof(IndexBucket*) * kBucketsPerChunk;
        for (uint8_t c = 0; c < kMaxPrimaryChunks; ++c) {
            if (primaryChunks_[c] != nullptr) {
                for (uint8_t s = 0; s < kBucketsPerChunk; ++s) {
                    if (primaryChunks_[c][s] != nullptr) {
                        pool_->deallocate(primaryChunks_[c][s], sizeof(IndexBucket), MemoryTag::Index);
                        primaryChunks_[c][s] = nullptr;
                    }
                }
                pool_->deallocate(primaryChunks_[c], chunkBytes, MemoryTag::Index);
                primaryChunks_[c] = nullptr;
            }
        }
        for (uint8_t c = 0; c < kMaxOverflowChunks; ++c) {
            if (overflowChunks_[c] != nullptr) {
                for (uint8_t s = 0; s < kBucketsPerChunk; ++s) {
                    if (overflowChunks_[c][s] != nullptr) {
                        pool_->deallocate(overflowChunks_[c][s], sizeof(IndexBucket), MemoryTag::Index);
                        overflowChunks_[c][s] = nullptr;
                    }
                }
                pool_->deallocate(overflowChunks_[c], chunkBytes, MemoryTag::Index);
                overflowChunks_[c] = nullptr;
            }
        }
    }
    primaryCount_ = 0;
    overflowCount_ = 0;
    overflowFreeHead_ = kInvalidSlot;
    splitPtr_ = 0;
    level_ = 0;
    stats_ = IndexStats{};
}

SlotIndex IndexEngine::bucketIndexForHash(KeyHash hash) const noexcept {
    const uint32_t span = static_cast<uint32_t>(kInitialBuckets) << level_;
    const uint32_t mask0 = span - 1u;
    uint32_t idx = hash & mask0;
    if (idx < splitPtr_) {
        const uint32_t mask1 = (span << 1u) - 1u;
        idx = hash & mask1;
    }
    return static_cast<SlotIndex>(idx);
}

IndexBucket* IndexEngine::getPrimaryBucket(SlotIndex idx) const noexcept {
    if (idx >= primaryCount_) {
        return nullptr;
    }
    const uint8_t chunk = static_cast<uint8_t>(idx / kBucketsPerChunk);
    const uint8_t slot = static_cast<uint8_t>(idx % kBucketsPerChunk);
    if (chunk >= kMaxPrimaryChunks || primaryChunks_[chunk] == nullptr) {
        return nullptr;
    }
    return primaryChunks_[chunk][slot];
}

IndexBucket* IndexEngine::getOverflowBucket(SlotIndex idx) const noexcept {
    if (idx == kInvalidSlot || idx >= overflowCount_) {
        return nullptr;
    }
    const uint8_t chunk = static_cast<uint8_t>(idx / kBucketsPerChunk);
    const uint8_t slot = static_cast<uint8_t>(idx % kBucketsPerChunk);
    if (chunk >= kMaxOverflowChunks || overflowChunks_[chunk] == nullptr) {
        return nullptr;
    }
    return overflowChunks_[chunk][slot];
}

IndexBucket* IndexEngine::allocatePrimaryBucket(SlotIndex& outIdx) noexcept {
    if (stats_.bucketCount >= maxBuckets_) {
        return nullptr;
    }
    const SlotIndex idx = primaryCount_;
    const uint8_t chunk = static_cast<uint8_t>(idx / kBucketsPerChunk);
    const uint8_t slot = static_cast<uint8_t>(idx % kBucketsPerChunk);
    if (chunk >= kMaxPrimaryChunks) {
        return nullptr;
    }
    if (primaryChunks_[chunk] == nullptr) {
        const size_t chunkBytes = sizeof(IndexBucket*) * kBucketsPerChunk;
        auto** ptrs = static_cast<IndexBucket**>(pool_->allocate(chunkBytes, MemoryTag::Index));
        if (ptrs == nullptr) {
            return nullptr;
        }
        std::memset(ptrs, 0, chunkBytes);
        primaryChunks_[chunk] = ptrs;
    }
    auto* bucket = static_cast<IndexBucket*>(pool_->allocate(sizeof(IndexBucket), MemoryTag::Index));
    if (bucket == nullptr) {
        return nullptr;
    }
    *bucket = IndexBucket{};
    primaryChunks_[chunk][slot] = bucket;
    ++primaryCount_;
    ++stats_.primaryBuckets;
    ++stats_.bucketCount;
    outIdx = idx;
    return bucket;
}

SlotIndex IndexEngine::allocateOverflowBucket() noexcept {
    if (overflowFreeHead_ != kInvalidSlot) {
        const SlotIndex idx = overflowFreeHead_;
        IndexBucket* b = getOverflowBucket(idx);
        overflowFreeHead_ = b->next;
        *b = IndexBucket{};
        ++stats_.overflowBuckets;
        ++stats_.bucketCount;
        return idx;
    }
    if (stats_.bucketCount >= maxBuckets_) {
        return kInvalidSlot;
    }
    const SlotIndex idx = overflowCount_;
    const uint8_t chunk = static_cast<uint8_t>(idx / kBucketsPerChunk);
    const uint8_t slot = static_cast<uint8_t>(idx % kBucketsPerChunk);
    if (chunk >= kMaxOverflowChunks) {
        return kInvalidSlot;
    }
    if (overflowChunks_[chunk] == nullptr) {
        const size_t chunkBytes = sizeof(IndexBucket*) * kBucketsPerChunk;
        auto** ptrs = static_cast<IndexBucket**>(pool_->allocate(chunkBytes, MemoryTag::Index));
        if (ptrs == nullptr) {
            return kInvalidSlot;
        }
        std::memset(ptrs, 0, chunkBytes);
        overflowChunks_[chunk] = ptrs;
    }
    auto* bucket = static_cast<IndexBucket*>(pool_->allocate(sizeof(IndexBucket), MemoryTag::Index));
    if (bucket == nullptr) {
        return kInvalidSlot;
    }
    *bucket = IndexBucket{};
    overflowChunks_[chunk][slot] = bucket;
    ++overflowCount_;
    ++stats_.overflowBuckets;
    ++stats_.bucketCount;
    return idx;
}

void IndexEngine::freeOverflowBucket(SlotIndex idx) noexcept {
    IndexBucket* b = getOverflowBucket(idx);
    if (b == nullptr) {
        return;
    }
    *b = IndexBucket{};
    b->next = overflowFreeHead_;
    overflowFreeHead_ = idx;
    if (stats_.overflowBuckets > 0) --stats_.overflowBuckets;
    if (stats_.bucketCount > 0) --stats_.bucketCount;
}

bool IndexEngine::appendEntryToChain(SlotIndex primaryIdx, const IndexEntry& entry) noexcept {
    IndexBucket* cur = getPrimaryBucket(primaryIdx);
    if (cur == nullptr) {
        return false;
    }
    while (true) {
        if (cur->count < IndexBucket::kCapacity) {
            cur->entries[cur->count] = entry;
            ++cur->count;
            return true;
        }
        if (cur->next == kInvalidSlot) {
            const SlotIndex newOv = allocateOverflowBucket();
            if (newOv == kInvalidSlot) {
                return false;
            }
            cur->next = newOv;
            cur = getOverflowBucket(newOv);
            cur->entries[0] = entry;
            cur->count = 1;
            return true;
        }
        cur = getOverflowBucket(cur->next);
        if (cur == nullptr) {
            return false;
        }
    }
}

void IndexEngine::trySplit() noexcept {
    if (primaryCount_ == 0 || stats_.bucketCount >= maxBuckets_) {
        return;
    }
    // Target ~80% average load factor (4 of 5 entries per primary bucket).
    if (stats_.activeKeys <= static_cast<uint32_t>(primaryCount_) * 4u) {
        return;
    }

    SlotIndex newIdx = kInvalidSlot;
    IndexBucket* newBucket = allocatePrimaryBucket(newIdx);
    if (newBucket == nullptr) {
        return;
    }

    const SlotIndex oldIdx = splitPtr_;
    IndexBucket* oldHead = getPrimaryBucket(oldIdx);
    if (oldHead == nullptr) {
        return;
    }

    const uint32_t spanNext = (static_cast<uint32_t>(kInitialBuckets) << (level_ + 1u));
    const uint32_t maskNext = spanNext - 1u;

    // Pre-count moving entries and ensure newIdx has sufficient overflow capacity BEFORE moving any item.
    uint16_t moveCount = 0;
    IndexBucket* scanCur = oldHead;
    while (scanCur != nullptr) {
        for (uint8_t i = 0; i < scanCur->count; ++i) {
            if ((scanCur->entries[i].hash & maskNext) == newIdx) {
                ++moveCount;
            }
        }
        scanCur = (scanCur->next != kInvalidSlot) ? getOverflowBucket(scanCur->next) : nullptr;
    }

    if (moveCount > IndexBucket::kCapacity) {
        const uint16_t neededOv = static_cast<uint16_t>((moveCount - 1u) / IndexBucket::kCapacity);
        bool canExpand = (static_cast<uint32_t>(stats_.bucketCount) + neededOv <= maxBuckets_);
        IndexBucket* tailNew = newBucket;
        if (canExpand) {
            for (uint16_t k = 0; k < neededOv; ++k) {
                const SlotIndex ov = allocateOverflowBucket();
                if (ov == kInvalidSlot) {
                    canExpand = false;
                    break;
                }
                tailNew->next = ov;
                tailNew = getOverflowBucket(ov);
            }
        }
        if (!canExpand) {
            // Roll back pre-allocated overflow buckets AND new primary bucket cleanly.
            SlotIndex rb = newBucket->next;
            newBucket->next = kInvalidSlot;
            while (rb != kInvalidSlot) {
                IndexBucket* rbPtr = getOverflowBucket(rb);
                const SlotIndex nxt = (rbPtr != nullptr) ? rbPtr->next : kInvalidSlot;
                freeOverflowBucket(rb);
                rb = nxt;
            }
            const uint8_t ch = static_cast<uint8_t>(newIdx / kBucketsPerChunk);
            const uint8_t sl = static_cast<uint8_t>(newIdx % kBucketsPerChunk);
            primaryChunks_[ch][sl] = nullptr;
            pool_->deallocate(newBucket, sizeof(IndexBucket), MemoryTag::Index);
            --primaryCount_;
            if (stats_.primaryBuckets > 0) --stats_.primaryBuckets;
            if (stats_.bucketCount > 0) --stats_.bucketCount;
            return;
        }
    }

    IndexBucket* readCur = oldHead;
    IndexBucket* writeCur = oldHead;
    uint8_t writePos = 0;

    while (readCur != nullptr) {
        const uint8_t readCount = readCur->count;
        for (uint8_t i = 0; i < readCount; ++i) {
            const IndexEntry item = readCur->entries[i];
            if ((item.hash & maskNext) == newIdx) {
                (void)appendEntryToChain(newIdx, item);
            } else {
                if (writePos >= IndexBucket::kCapacity) {
                    writeCur->count = writePos;
                    writeCur = getOverflowBucket(writeCur->next);
                    writePos = 0;
                }
                writeCur->entries[writePos++] = item;
            }
        }
        readCur = (readCur->next != kInvalidSlot) ? getOverflowBucket(readCur->next) : nullptr;
    }

    // Finalize write cursor and release trailing empty overflow buckets from old chain.
    writeCur->count = writePos;
    SlotIndex toFree = writeCur->next;
    writeCur->next = kInvalidSlot;
    while (toFree != kInvalidSlot) {
        IndexBucket* fb = getOverflowBucket(toFree);
        const SlotIndex next = (fb != nullptr) ? fb->next : kInvalidSlot;
        freeOverflowBucket(toFree);
        toFree = next;
    }

    ++stats_.splits;
    ++splitPtr_;
    const uint16_t levelSpan = static_cast<uint16_t>(kInitialBuckets << level_);
    if (splitPtr_ >= levelSpan) {
        splitPtr_ = 0;
        ++level_;
    }
}

bool IndexEngine::find(KeyHash hash, const uint8_t* key, KeyLength keyLen, uint8_t tag,
                       KeyMatchCallback matcher, void* userData, IndexEntry& outEntry) noexcept {
    if (primaryCount_ == 0 || matcher == nullptr) {
        return false;
    }
    const SlotIndex pIdx = bucketIndexForHash(hash);
    IndexBucket* cur = getPrimaryBucket(pIdx);
    while (cur != nullptr) {
        for (uint8_t i = 0; i < cur->count; ++i) {
            const IndexEntry& e = cur->entries[i];
            if (e.occupied() && e.hash == hash && e.keyLen == keyLen && e.tag == tag) {
                if (matcher(e, key, keyLen, userData)) {
                    outEntry = e;
                    return true;
                }
                ++stats_.collisions;
            } else if (e.occupied() && e.hash == hash) {
                ++stats_.collisions;
            }
        }
        cur = (cur->next != kInvalidSlot) ? getOverflowBucket(cur->next) : nullptr;
    }
    return false;
}

std::error_code IndexEngine::upsert(const IndexEntry& entry, const uint8_t* key,
                                    KeyMatchCallback matcher, void* userData,
                                    LogOffset* outReplacedOffset, bool* outWasUpdate) noexcept {
    if (primaryCount_ == 0) {
        return make_error_code(ErrorCode::NotInitialized);
    }
    if (outWasUpdate != nullptr) {
        *outWasUpdate = false;
    }

    const SlotIndex pIdx = bucketIndexForHash(entry.hash);
    IndexBucket* cur = getPrimaryBucket(pIdx);
    while (cur != nullptr && matcher != nullptr) {
        for (uint8_t i = 0; i < cur->count; ++i) {
            IndexEntry& e = cur->entries[i];
            if (e.occupied() && e.hash == entry.hash && e.keyLen == entry.keyLen && e.tag == entry.tag) {
                if (matcher(e, key, entry.keyLen, userData)) {
                    if (outReplacedOffset != nullptr) {
                        *outReplacedOffset = e.offset;
                    }
                    if (outWasUpdate != nullptr) {
                        *outWasUpdate = true;
                    }
                    e.offset = entry.offset;
                    e.flags = IndexEntry::kOccupied;
                    return ok();
                }
                ++stats_.collisions;
            }
        }
        cur = (cur->next != kInvalidSlot) ? getOverflowBucket(cur->next) : nullptr;
    }

    if (stats_.activeKeys >= maxActiveKeys_) {
        stats_.fallbackMode = true;
        return make_error_code(ErrorCode::IndexCapacityReached);
    }

    IndexEntry inserted = entry;
    inserted.flags = IndexEntry::kOccupied;
    if (!appendEntryToChain(pIdx, inserted)) {
        stats_.fallbackMode = true;
        return make_error_code(ErrorCode::IndexMemoryLimitReached);
    }

    ++stats_.activeKeys;
    trySplit();
    return ok();
}

std::error_code IndexEngine::insertRaw(const IndexEntry& entry) noexcept {
    if (primaryCount_ == 0) {
        return make_error_code(ErrorCode::NotInitialized);
    }
    if (stats_.activeKeys >= maxActiveKeys_) {
        stats_.fallbackMode = true;
        return make_error_code(ErrorCode::IndexCapacityReached);
    }
    IndexEntry inserted = entry;
    inserted.flags = IndexEntry::kOccupied;
    const SlotIndex pIdx = bucketIndexForHash(inserted.hash);
    if (!appendEntryToChain(pIdx, inserted)) {
        stats_.fallbackMode = true;
        return make_error_code(ErrorCode::IndexMemoryLimitReached);
    }
    ++stats_.activeKeys;
    trySplit();
    return ok();
}

void IndexEngine::trimEmptyOverflow(SlotIndex primaryIdx) noexcept {
    IndexBucket* prev = getPrimaryBucket(primaryIdx);
    if (prev == nullptr) {
        return;
    }
    while (prev->next != kInvalidSlot) {
        const SlotIndex curIdx = prev->next;
        IndexBucket* cur = getOverflowBucket(curIdx);
        if (cur == nullptr) {
            prev->next = kInvalidSlot;
            break;
        }
        if (cur->count == 0) {
            prev->next = cur->next;
            freeOverflowBucket(curIdx);
        } else {
            prev = cur;
        }
    }
}

void IndexEngine::compactChainAfterErase(IndexBucket* bucket, uint8_t slotPos, SlotIndex parentPrimaryIdx) noexcept {
    // Walk to tail bucket and swap last entry into erased slot for O(1) density preservation.
    IndexBucket* tail = bucket;
    while (tail->next != kInvalidSlot) {
        IndexBucket* next = getOverflowBucket(tail->next);
        if (next == nullptr || next->count == 0) {
            break;
        }
        tail = next;
    }
    if (tail == bucket) {
        const uint8_t last = static_cast<uint8_t>(bucket->count - 1u);
        if (slotPos < last) {
            bucket->entries[slotPos] = bucket->entries[last];
        }
        --bucket->count;
    } else {
        const uint8_t last = static_cast<uint8_t>(tail->count - 1u);
        bucket->entries[slotPos] = tail->entries[last];
        --tail->count;
    }
    trimEmptyOverflow(parentPrimaryIdx);
}

bool IndexEngine::remove(KeyHash hash, const uint8_t* key, KeyLength keyLen, uint8_t tag,
                         KeyMatchCallback matcher, void* userData,
                         LogOffset* outRemovedOffset) noexcept {
    if (primaryCount_ == 0 || matcher == nullptr) {
        return false;
    }
    const SlotIndex pIdx = bucketIndexForHash(hash);
    IndexBucket* cur = getPrimaryBucket(pIdx);
    while (cur != nullptr) {
        for (uint8_t i = 0; i < cur->count; ++i) {
            const IndexEntry& e = cur->entries[i];
            if (e.occupied() && e.hash == hash && e.keyLen == keyLen && e.tag == tag) {
                if (matcher(e, key, keyLen, userData)) {
                    if (outRemovedOffset != nullptr) {
                        *outRemovedOffset = e.offset;
                    }
                    compactChainAfterErase(cur, i, pIdx);
                    if (stats_.activeKeys > 0) {
                        --stats_.activeKeys;
                    }
                    return true;
                }
                ++stats_.collisions;
            }
        }
        cur = (cur->next != kInvalidSlot) ? getOverflowBucket(cur->next) : nullptr;
    }
    return false;
}

void IndexEngine::forEach(IndexVisitor visitor, void* userData) const noexcept {
    if (visitor == nullptr) {
        return;
    }
    for (SlotIndex p = 0; p < primaryCount_; ++p) {
        IndexBucket* cur = getPrimaryBucket(p);
        while (cur != nullptr) {
            for (uint8_t i = 0; i < cur->count; ++i) {
                if (cur->entries[i].occupied()) {
                    if (!visitor(cur->entries[i], userData)) {
                        return;
                    }
                }
            }
            cur = (cur->next != kInvalidSlot) ? getOverflowBucket(cur->next) : nullptr;
        }
    }
}

} // namespace smartkv
