/**
 * @file CacheEngine.cpp
 * @brief Implementation of SmartKV TinyLFU + LRU cache engine.
 */

#include "smartkv/CacheEngine.h"

#include <cstring>

namespace smartkv {

namespace {

// Mix key hash into 4 independent row indices for Count-Min Sketch.
inline uint16_t sketchCol(KeyHash h, uint8_t row, uint16_t mask) noexcept {
    constexpr uint32_t kSeeds[4] = {
        0x9E3779B1u, 0x85EBCA77u, 0xC2B2AE3Du, 0x27D4EB2Fu
    };
    uint32_t x = h ^ kSeeds[row];
    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    return static_cast<uint16_t>(x & mask);
}

} // namespace

CacheEngine::~CacheEngine() noexcept {
    shutdown();
}

size_t CacheEngine::sketchByteSize() const noexcept {
    // 4 rows * width counters * 4 bits = 2 * width bytes.
    return (static_cast<size_t>(kSketchRows) * static_cast<size_t>(sketchWidth_)) / 2u;
}

size_t CacheEngine::nodeArrayBytes() const noexcept {
    return sizeof(CacheNode) * static_cast<size_t>(nodeCapacity_);
}

std::error_code CacheEngine::init(MemoryPool* pool, const CacheConfig& config) noexcept {
    shutdown();
    pool_ = pool;
    config_ = config;
    if (pool_ == nullptr || !config_.enabled) {
        return ok();
    }

    // Allocate compact node metadata array and 4-bit sketch via MemoryPool.
    nodeCapacity_ = config_.maxEntries;
    const size_t nodesBytes = sizeof(CacheNode) * nodeCapacity_;
    nodes_ = static_cast<CacheNode*>(pool_->allocate(nodesBytes, MemoryTag::Cache));
    if (nodes_ == nullptr) {
        nodeCapacity_ = 0;
        config_.enabled = false;
        return make_error_code(ErrorCode::CacheAllocationFailed);
    }
    for (uint16_t i = 0; i < nodeCapacity_; ++i) {
        nodes_[i] = CacheNode{};
    }

    sketchWidth_ = config_.frequencySketchWidth;
    const size_t skBytes = sketchByteSize();
    sketch_ = static_cast<uint8_t*>(pool_->allocate(skBytes, MemoryTag::Cache));
    if (sketch_ == nullptr) {
        pool_->deallocate(nodes_, nodesBytes, MemoryTag::Cache);
        nodes_ = nullptr;
        nodeCapacity_ = 0;
        sketchWidth_ = 0;
        config_.enabled = false;
        return make_error_code(ErrorCode::CacheAllocationFailed);
    }
    std::memset(sketch_, 0, skBytes);
    head_ = kInvalidSlot;
    tail_ = kInvalidSlot;
    accessesSinceAge_ = 0;
    return ok();
}

std::error_code CacheEngine::reconfigure(const CacheConfig& config) noexcept {
    if (pool_ == nullptr) {
        config_ = config;
        return ok();
    }
    if (!config.enabled) {
        shutdown();
        config_ = config;
        return ok();
    }
    if (config.maxEntries != nodeCapacity_ || config.frequencySketchWidth != sketchWidth_) {
        return init(pool_, config);
    }
    config_ = config;
    while (stats_.currentBytes > config_.maxBytes && tail_ != kInvalidSlot) {
        evictOne();
    }
    return ok();
}

void CacheEngine::freeNodeData(CacheNode& node) noexcept {
    if (node.data != nullptr && pool_ != nullptr) {
        const size_t len = node.dataSize();
        pool_->deallocate(node.data, len, MemoryTag::Cache);
        const uint32_t dec = static_cast<uint32_t>(len);
        stats_.currentBytes = (stats_.currentBytes >= dec) ? (stats_.currentBytes - dec) : 0;
    }
    node.data = nullptr;
    node.keyLen = 0;
    node.valueLen = 0;
}

void CacheEngine::clear() noexcept {
    if (nodes_ != nullptr) {
        for (uint16_t i = 0; i < nodeCapacity_; ++i) {
            if (nodes_[i].data != nullptr) {
                freeNodeData(nodes_[i]);
            }
            nodes_[i].prev = kInvalidSlot;
            nodes_[i].next = kInvalidSlot;
        }
    }
    head_ = kInvalidSlot;
    tail_ = kInvalidSlot;
    stats_.currentEntries = 0;
    stats_.currentBytes = 0;
}

void CacheEngine::shutdown() noexcept {
    clear();
    if (pool_ != nullptr) {
        if (sketch_ != nullptr) {
            pool_->deallocate(sketch_, sketchByteSize(), MemoryTag::Cache);
        }
        if (nodes_ != nullptr) {
            pool_->deallocate(nodes_, nodeArrayBytes(), MemoryTag::Cache);
        }
    }
    sketch_ = nullptr;
    nodes_ = nullptr;
    sketchWidth_ = 0;
    nodeCapacity_ = 0;
    accessesSinceAge_ = 0;
}

void CacheEngine::incrementSketch(KeyHash keyHash) noexcept {
    if (sketch_ == nullptr || sketchWidth_ == 0) {
        return;
    }
    const uint16_t mask = static_cast<uint16_t>(sketchWidth_ - 1u);
    for (uint8_t r = 0; r < kSketchRows; ++r) {
        const uint16_t col = sketchCol(keyHash, r, mask);
        const size_t flat = static_cast<size_t>(r) * sketchWidth_ + col;
        uint8_t& byte = sketch_[flat >> 1u];
        if ((flat & 1u) == 0) {
            uint8_t v = byte & 0x0Fu;
            if (v < 15u) {
                byte = static_cast<uint8_t>((byte & 0xF0u) | (v + 1u));
            }
        } else {
            uint8_t v = (byte >> 4u) & 0x0Fu;
            if (v < 15u) {
                byte = static_cast<uint8_t>((byte & 0x0Fu) | ((v + 1u) << 4u));
            }
        }
    }
}

uint8_t CacheEngine::estimateFrequency(KeyHash keyHash) const noexcept {
    if (sketch_ == nullptr || sketchWidth_ == 0) {
        return 0;
    }
    const uint16_t mask = static_cast<uint16_t>(sketchWidth_ - 1u);
    uint8_t minCount = 15;
    for (uint8_t r = 0; r < kSketchRows; ++r) {
        const uint16_t col = sketchCol(keyHash, r, mask);
        const size_t flat = static_cast<size_t>(r) * sketchWidth_ + col;
        const uint8_t byte = sketch_[flat >> 1u];
        const uint8_t v = ((flat & 1u) == 0) ? (byte & 0x0Fu) : ((byte >> 4u) & 0x0Fu);
        if (v < minCount) {
            minCount = v;
        }
    }
    return minCount;
}

void CacheEngine::age() noexcept {
    if (sketch_ == nullptr) {
        return;
    }
    const size_t bytes = sketchByteSize();
    for (size_t i = 0; i < bytes; ++i) {
        // Halve both 4-bit nibbles simultaneously without cross-nibble bleed.
        sketch_[i] = static_cast<uint8_t>((sketch_[i] >> 1u) & 0x77u);
    }
    accessesSinceAge_ = 0;
    ++stats_.agingEvents;
}

void CacheEngine::recordAccess(KeyHash keyHash) noexcept {
    if (!enabled() || sketch_ == nullptr) {
        return;
    }
    incrementSketch(keyHash);
    ++accessesSinceAge_;
    if (config_.agingInterval > 0 && accessesSinceAge_ >= config_.agingInterval) {
        age();
    }
}

SlotIndex CacheEngine::findNode(KeyHash keyHash, const uint8_t* key, KeyLength keyLen) const noexcept {
    SlotIndex cur = head_;
    while (cur != kInvalidSlot) {
        const CacheNode& n = nodes_[cur];
        if (n.data != nullptr && n.hash == keyHash && n.keyLen == keyLen) {
            if (keyLen == 0 || std::memcmp(n.data, key, keyLen) == 0) {
                return cur;
            }
        }
        cur = n.next;
    }
    return kInvalidSlot;
}

void CacheEngine::unlinkNode(SlotIndex idx) noexcept {
    CacheNode& n = nodes_[idx];
    if (n.prev != kInvalidSlot) {
        nodes_[n.prev].next = n.next;
    } else if (head_ == idx) {
        head_ = n.next;
    }
    if (n.next != kInvalidSlot) {
        nodes_[n.next].prev = n.prev;
    } else if (tail_ == idx) {
        tail_ = n.prev;
    }
    n.prev = kInvalidSlot;
    n.next = kInvalidSlot;
}

void CacheEngine::moveToHead(SlotIndex idx) noexcept {
    if (head_ == idx) {
        return;
    }
    unlinkNode(idx);
    CacheNode& n = nodes_[idx];
    n.prev = kInvalidSlot;
    n.next = head_;
    if (head_ != kInvalidSlot) {
        nodes_[head_].prev = idx;
    }
    head_ = idx;
    if (tail_ == kInvalidSlot) {
        tail_ = idx;
    }
}

void CacheEngine::dropNodeAt(SlotIndex idx) noexcept {
    if (idx == kInvalidSlot || idx >= nodeCapacity_) {
        return;
    }
    unlinkNode(idx);
    freeNodeData(nodes_[idx]);
    if (stats_.currentEntries > 0) {
        --stats_.currentEntries;
    }
}

bool CacheEngine::evictOne() noexcept {
    if (tail_ == kInvalidSlot || nodes_ == nullptr) {
        return false;
    }
    dropNodeAt(tail_);
    ++stats_.evictions;
    return true;
}

bool CacheEngine::get(KeyHash keyHash, const uint8_t* key, KeyLength keyLen,
                      uint8_t* outBuffer, size_t outCapacity,
                      ValueLength& outLen, TypeId& outType, FormatVersion& outVer) noexcept {
    if (!enabled() || nodes_ == nullptr) {
        return false;
    }
    recordAccess(keyHash);

    const SlotIndex idx = findNode(keyHash, key, keyLen);
    if (idx == kInvalidSlot) {
        ++stats_.misses;
        return false;
    }

    CacheNode& n = nodes_[idx];
    outLen = n.valueLen;
    outType = n.typeId;
    outVer = n.typeVer;
    if (outBuffer != nullptr && outCapacity >= n.valueLen && n.valueLen > 0) {
        std::memcpy(outBuffer, n.data + n.keyLen, n.valueLen);
    }
    moveToHead(idx);
    ++stats_.hits;
    return true;
}

bool CacheEngine::put(KeyHash keyHash, const uint8_t* key, KeyLength keyLen,
                      const uint8_t* value, ValueLength valueLen,
                      TypeId typeId, FormatVersion typeVersion,
                      bool forceUpdate) noexcept {
    if (!enabled() || nodes_ == nullptr) {
        return false;
    }
    if (config_.bypassLargeValues && valueLen > config_.maxCachedValueSize) {
        ++stats_.bypasses;
        invalidate(keyHash, key, keyLen);
        return false;
    }
    const size_t totalBytes = static_cast<size_t>(keyLen) + static_cast<size_t>(valueLen);
    if (totalBytes == 0 || totalBytes > config_.maxBytes) {
        ++stats_.bypasses;
        invalidate(keyHash, key, keyLen);
        return false;
    }

    // Update in place if key is already cached.
    SlotIndex idx = findNode(keyHash, key, keyLen);
    if (idx != kInvalidSlot) {
        CacheNode& existing = nodes_[idx];
        freeNodeData(existing);
        while (stats_.currentBytes + totalBytes > config_.maxBytes && tail_ != kInvalidSlot) {
            if (tail_ == idx) {
                break;
            }
            evictOne();
        }
        uint8_t* buf = static_cast<uint8_t*>(pool_->allocate(totalBytes, MemoryTag::Cache));
        if (buf == nullptr) {
            dropNodeAt(idx);
            return false;
        }
        if (keyLen > 0) std::memcpy(buf, key, keyLen);
        if (valueLen > 0) std::memcpy(buf + keyLen, value, valueLen);
        existing.data = buf;
        existing.keyLen = keyLen;
        existing.valueLen = static_cast<uint16_t>(valueLen);
        existing.typeId = typeId;
        existing.typeVer = typeVersion;
        stats_.currentBytes += static_cast<uint32_t>(totalBytes);
        moveToHead(idx);
        return true;
    }

    // Need a new slot: check TinyLFU admission against LRU victim when full.
    const bool atEntryCap = (stats_.currentEntries >= nodeCapacity_);
    const bool atByteCap = (stats_.currentBytes + totalBytes > config_.maxBytes);
    if ((atEntryCap || atByteCap) && tail_ != kInvalidSlot &&
        config_.policy == CachePolicy::TinyLFU && !forceUpdate) {
        const uint8_t candidateFreq = estimateFrequency(keyHash);
        const uint8_t victimFreq = estimateFrequency(nodes_[tail_].hash);
        if (candidateFreq < victimFreq) {
            ++stats_.admissionRejections;
            return false;
        }
    }

    // Evict LRU victims until both entry and byte budgets can fit.
    while ((stats_.currentEntries >= nodeCapacity_ ||
            stats_.currentBytes + totalBytes > config_.maxBytes) &&
           tail_ != kInvalidSlot) {
        evictOne();
    }

    // Locate an empty node slot.
    SlotIndex freeIdx = kInvalidSlot;
    for (uint16_t i = 0; i < nodeCapacity_; ++i) {
        if (nodes_[i].data == nullptr) {
            freeIdx = i;
            break;
        }
    }
    if (freeIdx == kInvalidSlot) {
        return false;
    }

    uint8_t* buf = static_cast<uint8_t*>(pool_->allocate(totalBytes, MemoryTag::Cache));
    if (buf == nullptr) {
        // Attempt evicting one more entry to reclaim slab space.
        if (evictOne()) {
            buf = static_cast<uint8_t*>(pool_->allocate(totalBytes, MemoryTag::Cache));
        }
        if (buf == nullptr) {
            return false;
        }
    }

    if (keyLen > 0) std::memcpy(buf, key, keyLen);
    if (valueLen > 0) std::memcpy(buf + keyLen, value, valueLen);

    CacheNode& node = nodes_[freeIdx];
    node.hash = keyHash;
    node.keyLen = keyLen;
    node.valueLen = static_cast<uint16_t>(valueLen);
    node.typeId = typeId;
    node.typeVer = typeVersion;
    node.data = buf;
    node.prev = kInvalidSlot;
    node.next = kInvalidSlot;

    stats_.currentBytes += static_cast<uint32_t>(totalBytes);
    ++stats_.currentEntries;
    moveToHead(freeIdx);
    return true;
}

bool CacheEngine::matchesExact(KeyHash keyHash, const uint8_t* key, KeyLength keyLen,
                               const uint8_t* value, ValueLength valueLen,
                               TypeId typeId, FormatVersion typeVersion) const noexcept {
    if (!enabled() || nodes_ == nullptr) {
        return false;
    }
    const SlotIndex idx = findNode(keyHash, key, keyLen);
    if (idx == kInvalidSlot) {
        return false;
    }
    const CacheNode& n = nodes_[idx];
    if (n.typeId != typeId || n.typeVer != typeVersion || n.valueLen != valueLen) {
        return false;
    }
    if (valueLen == 0) {
        return true;
    }
    return (value != nullptr) && (std::memcmp(n.data + n.keyLen, value, valueLen) == 0);
}

void CacheEngine::invalidate(KeyHash keyHash, const uint8_t* key, KeyLength keyLen) noexcept {
    if (!enabled() || nodes_ == nullptr) {
        return;
    }
    const SlotIndex idx = findNode(keyHash, key, keyLen);
    if (idx != kInvalidSlot) {
        dropNodeAt(idx);
    }
}

} // namespace smartkv
