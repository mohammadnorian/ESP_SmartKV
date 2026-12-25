/**
 * @file ValueStream.cpp
 * @brief High-speed, single-mode ValueStream backed strictly by SmartKV's MemoryPool.
 */

#include "smartkv/ValueStream.h"

#include <climits>
#include <cstring>

#include "smartkv/Compression.h"
#include "smartkv/Filesystem.h"
#include "smartkv/MemoryPool.h"

namespace smartkv {

ValueStream::~ValueStream() noexcept {
    close();
}

ValueStream::ValueStream(ValueStream&& other) noexcept {
    moveFrom(other);
}

ValueStream& ValueStream::operator=(ValueStream&& other) noexcept {
    if (this != &other) {
        close();
        moveFrom(other);
    }
    return *this;
}

void ValueStream::moveFrom(ValueStream& other) noexcept {
    fs_ = other.fs_;
    pool_ = other.pool_;
    file_ = other.file_;
    poolBuf_ = other.poolBuf_;
    poolAllocSize_ = other.poolAllocSize_;
    dataStart_ = other.dataStart_;
    rawSize_ = other.rawSize_;
    pos_ = other.pos_;
    compSize_ = other.compSize_;
    compPos_ = other.compPos_;
    bufStartPos_ = other.bufStartPos_;
    bufPos_ = other.bufPos_;
    bufLen_ = other.bufLen_;
    bufCap_ = other.bufCap_;
    error_ = other.error_;
    typeId_ = other.typeId_;
    typeVersion_ = other.typeVersion_;
    if (poolBuf_ == nullptr && bufLen_ > bufPos_) {
        std::memcpy(inlineBuf_, other.inlineBuf_, bufLen_);
    }
    activePtr_ = (poolBuf_ != nullptr) ? poolBuf_ : inlineBuf_;
    runRemaining_ = other.runRemaining_;
    runByte_ = other.runByte_;
    open_ = other.open_;
    compressed_ = other.compressed_;
    runIsRepeat_ = other.runIsRepeat_;

    other.fs_ = nullptr;
    other.pool_ = nullptr;
    other.file_ = nullptr;
    other.poolBuf_ = nullptr;
    other.activePtr_ = other.inlineBuf_;
    other.poolAllocSize_ = 0;
    other.dataStart_ = 0;
    other.rawSize_ = 0;
    other.pos_ = 0;
    other.compSize_ = 0;
    other.compPos_ = 0;
    other.bufStartPos_ = 0;
    other.bufPos_ = 0;
    other.bufLen_ = 0;
    other.bufCap_ = kInlineBufSize;
    other.runRemaining_ = 0;
    other.runByte_ = 0;
    other.open_ = false;
    other.compressed_ = false;
    other.runIsRepeat_ = false;
}

void ValueStream::freePoolSlot() noexcept {
    if (poolBuf_ != nullptr && pool_ != nullptr && poolAllocSize_ > 0u) {
        pool_->deallocate(poolBuf_, poolAllocSize_, MemoryTag::General);
    }
    poolBuf_ = nullptr;
    poolAllocSize_ = 0u;
    activePtr_ = inlineBuf_;
    bufCap_ = kInlineBufSize;
}

void ValueStream::acquireBestPoolBuffer(uint32_t remaining) noexcept {
    if (poolBuf_ != nullptr || pool_ == nullptr || remaining <= kInlineBufSize) {
        return;
    }

    const uint16_t idleSlot = pool_->largestFreeSlabSlot();
    const uint32_t poolAvail = pool_->availableBudgetBytes();

    // 1. If an already-live idle slab slot covers the entire remaining value, reuse it (0 malloc!).
    if (idleSlot >= remaining && idleSlot > kInlineBufSize && poolAvail >= idleSlot) {
        void* p = pool_->allocate(idleSlot, MemoryTag::General);
        if (p != nullptr) {
            poolBuf_ = static_cast<uint8_t*>(p);
            poolAllocSize_ = idleSlot;
            activePtr_ = poolBuf_;
            bufCap_ = idleSlot;
            return;
        }
    }

    // 2. Borrow maximum useful block strictly from remaining MemoryPool budget (zero eviction!).
    uint32_t target = (remaining < poolAvail) ? remaining : poolAvail;
    uint32_t chargeSize = target;
    if (target > kInlineBufSize && target <= 256u) {
        chargeSize = static_cast<uint32_t>(MemoryPool::effectiveSize(target));
        if (chargeSize > poolAvail) {
            if (poolAvail >= 128u) chargeSize = 128u;
            else if (poolAvail >= 64u) chargeSize = 64u;
            else chargeSize = 0u;
        }
    } else if (target > 256u && target < remaining) {
        chargeSize = target & ~31u;
    }

    if (chargeSize > kInlineBufSize && poolAvail >= chargeSize) {
        void* p = pool_->allocate(chargeSize, MemoryTag::General);
        if (p != nullptr) {
            poolBuf_ = static_cast<uint8_t*>(p);
            poolAllocSize_ = chargeSize;
            activePtr_ = poolBuf_;
            bufCap_ = chargeSize;
            return;
        }
    }

    // 3. Fallback: reuse largest available idle slab slot (0 malloc!) before inline 32 B.
    if (idleSlot > kInlineBufSize && poolAvail >= idleSlot) {
        void* p = pool_->allocate(idleSlot, MemoryTag::General);
        if (p != nullptr) {
            poolBuf_ = static_cast<uint8_t*>(p);
            poolAllocSize_ = idleSlot;
            activePtr_ = poolBuf_;
            bufCap_ = idleSlot;
        }
    }
}

bool ValueStream::tryOpenBufferedFull(IFile* readHandle, uint32_t dataStart,
                                      ValueLength rawSize, uint32_t compSize,
                                      bool compressed, TypeId typeId, FormatVersion typeVersion,
                                      MemoryPool* pool) noexcept {
    if (readHandle == nullptr) {
        return false;
    }
    if (rawSize > kInlineBufSize) {
        if (pool == nullptr) {
            return false;
        }
        const uint32_t poolAvail = pool->availableBudgetBytes();
        const uint32_t need = (rawSize <= 256u)
            ? static_cast<uint32_t>(MemoryPool::effectiveSize(rawSize))
            : rawSize;
        if (poolAvail < need) {
            return false; // Won't fit entirely -> caller uses streaming mode.
        }
    }

    close();
    pool_ = pool;
    file_ = readHandle; // Borrowed temporarily ONLY for this burst read; detached before return.
    dataStart_ = dataStart;
    rawSize_ = rawSize;
    pos_ = 0;
    compSize_ = compSize;
    compPos_ = compressed ? static_cast<uint32_t>(compression::kHeaderSize) : 0u;
    error_ = ok();
    typeId_ = typeId;
    typeVersion_ = typeVersion;
    bufStartPos_ = 0;
    bufPos_ = 0;
    bufLen_ = 0;
    runRemaining_ = 0;
    runByte_ = 0;
    compressed_ = compressed;
    runIsRepeat_ = false;

    if (rawSize > kInlineBufSize) {
        acquireBestPoolBuffer(rawSize);
        if (poolBuf_ == nullptr || bufCap_ < rawSize) {
            file_ = nullptr; // Don't close caller's handle.
            freePoolSlot();
            return false;
        }
    }

    if (rawSize > 0u) {
        if (!refillBuffer() || bufLen_ != rawSize || error_) {
            file_ = nullptr; // Don't close caller's handle.
            freePoolSlot();
            return false;
        }
    }

    // Whole value is now hot in RAM! Detach handle so 0 LittleFS handles stay open.
    file_ = nullptr;
    open_ = true;
    return true;
}

void ValueStream::openStreaming(IFilesystem* fs, MemoryPool* pool, IFile* ownedFile,
                                uint32_t dataStart, ValueLength rawSize, uint32_t compSize,
                                bool compressed, TypeId typeId, FormatVersion typeVersion) noexcept {
    close();
    fs_ = fs;
    pool_ = pool;
    file_ = ownedFile;
    dataStart_ = dataStart;
    rawSize_ = rawSize;
    pos_ = 0;
    compSize_ = compSize;
    compPos_ = compressed ? static_cast<uint32_t>(compression::kHeaderSize) : 0u;
    error_ = ok();
    typeId_ = typeId;
    typeVersion_ = typeVersion;
    bufStartPos_ = 0;
    bufPos_ = 0;
    bufLen_ = 0;
    runRemaining_ = 0;
    runByte_ = 0;
    compressed_ = compressed;
    runIsRepeat_ = false;
    open_ = (ownedFile != nullptr);

    if (open_ && rawSize > kInlineBufSize) {
        acquireBestPoolBuffer(rawSize);
    }
}

void ValueStream::close() noexcept {
    freePoolSlot();
    if (file_ != nullptr && fs_ != nullptr) {
        fs_->close(file_);
    }
    file_ = nullptr;
    fs_ = nullptr;
    pool_ = nullptr;
    bufStartPos_ = 0;
    bufPos_ = 0;
    bufLen_ = 0;
    runRemaining_ = 0;
    open_ = false;
}

int ValueStream::readRawByte() noexcept {
    if (file_ == nullptr || compPos_ >= compSize_) {
        return -1;
    }
    uint8_t b = 0;
    if (file_->read(&b, 1u) != 1u) {
        error_ = make_error_code(ErrorCode::FileReadFailed);
        return -1;
    }
    ++compPos_;
    return static_cast<int>(b);
}

size_t ValueStream::readRawBlock(uint8_t* dst, size_t len) noexcept {
    if (file_ == nullptr || dst == nullptr || len == 0u || compPos_ >= compSize_) {
        return 0u;
    }
    const uint32_t rem = compSize_ - compPos_;
    const size_t want = (len < rem) ? len : static_cast<size_t>(rem);
    const size_t got = file_->read(dst, want);
    compPos_ += static_cast<uint32_t>(got);
    if (got != want) {
        error_ = make_error_code(ErrorCode::FileReadFailed);
    }
    return got;
}

bool ValueStream::advanceRlePacket() noexcept {
    const int ctrl = readRawByte();
    if (ctrl < 0) {
        if (!error_) {
            error_ = make_error_code(ErrorCode::DeserializationFailed);
        }
        return false;
    }
    if (ctrl < 128) {
        runIsRepeat_ = false;
        runRemaining_ = static_cast<uint8_t>(ctrl + 1);
    } else {
        const int val = readRawByte();
        if (val < 0) {
            error_ = make_error_code(ErrorCode::DeserializationFailed);
            return false;
        }
        runIsRepeat_ = true;
        runRemaining_ = static_cast<uint8_t>(257 - ctrl);
        runByte_ = static_cast<uint8_t>(val);
    }
    return true;
}

bool ValueStream::refillBuffer() noexcept {
    if (file_ == nullptr || error_ || pos_ >= rawSize_) {
        return false;
    }
    const uint32_t remaining = rawSize_ - pos_;
    uint8_t* buf = activePtr_;
    bufStartPos_ = pos_;
    bufPos_ = 0;
    bufLen_ = 0;

    if (!compressed_) {
        const size_t want = (remaining < bufCap_) ? static_cast<size_t>(remaining) : static_cast<size_t>(bufCap_);
        const size_t got = readRawBlock(buf, want);
        bufLen_ = static_cast<uint32_t>(got);
        return got > 0u;
    }

    // Zero-extra-allocation PackBits RLE streaming decode straight into activePtr_[0..bufCap_).
    while (bufLen_ < bufCap_ && (pos_ + bufLen_) < rawSize_) {
        if (runRemaining_ == 0u && !advanceRlePacket()) {
            return bufLen_ > 0u;
        }
        const uint32_t logicalRem = rawSize_ - (pos_ + bufLen_);
        size_t take = static_cast<size_t>(bufCap_ - bufLen_);
        if (runRemaining_ < take) {
            take = runRemaining_;
        }
        if (logicalRem < take) {
            take = static_cast<size_t>(logicalRem);
        }
        if (runIsRepeat_) {
            std::memset(buf + bufLen_, runByte_, take);
            bufLen_ += static_cast<uint32_t>(take);
            runRemaining_ = static_cast<uint8_t>(runRemaining_ - take);
        } else {
            const size_t got = readRawBlock(buf + bufLen_, take);
            if (got == 0u) {
                return bufLen_ > 0u;
            }
            bufLen_ += static_cast<uint32_t>(got);
            runRemaining_ = static_cast<uint8_t>(runRemaining_ - got);
        }
    }
    return bufLen_ > 0u;
}

#if defined(SKV_HAS_ARDUINO)
int ValueStream::available()
#else
int ValueStream::available() noexcept
#endif
{
    if (!open_ || error_ || pos_ >= rawSize_) {
        return 0;
    }
    const uint32_t rem = rawSize_ - pos_;
    return (rem > static_cast<uint32_t>(INT_MAX)) ? INT_MAX : static_cast<int>(rem);
}

#if defined(SKV_HAS_ARDUINO)
int ValueStream::peek()
#else
int ValueStream::peek() noexcept
#endif
{
    if (bufPos_ < bufLen_) {
        return static_cast<int>(activePtr_[bufPos_]);
    }
    if (!open_ || error_ || pos_ >= rawSize_ || !refillBuffer()) {
        return -1;
    }
    return static_cast<int>(activePtr_[bufPos_]);
}

#if defined(SKV_HAS_ARDUINO)
int ValueStream::read()
#else
int ValueStream::read() noexcept
#endif
{
    if (bufPos_ < bufLen_) {
        ++pos_;
        return static_cast<int>(activePtr_[bufPos_++]);
    }
    if (!open_ || error_ || pos_ >= rawSize_ || !refillBuffer()) {
        return -1;
    }
    ++pos_;
    return static_cast<int>(activePtr_[bufPos_++]);
}

size_t ValueStream::readInto(uint8_t* dst, size_t len) noexcept {
    if (!open_ || error_ || dst == nullptr || len == 0u || pos_ >= rawSize_) {
        return 0u;
    }
    size_t total = 0u;

    // 1. Hot path: copy from buffered RAM window.
    if (bufPos_ < bufLen_) {
        const size_t avail = static_cast<size_t>(bufLen_ - bufPos_);
        const size_t take = (len < avail) ? len : avail;
        std::memcpy(dst, activePtr_ + bufPos_, take);
        bufPos_ += static_cast<uint32_t>(take);
        pos_ += static_cast<ValueLength>(take);
        dst += take;
        len -= take;
        total += take;
    }

    if (len == 0u || file_ == nullptr || pos_ >= rawSize_) {
        return total;
    }

    // 2. For large uncompressed streaming reads, bypass prefetch buffer straight from flash.
    if (!compressed_ && len >= bufCap_) {
        const uint32_t rem = rawSize_ - pos_;
        const size_t want = (len < rem) ? len : static_cast<size_t>(rem);
        const size_t got = readRawBlock(dst, want);
        pos_ += static_cast<ValueLength>(got);
        bufStartPos_ = pos_;
        bufPos_ = 0;
        bufLen_ = 0;
        return total + got;
    }

    // 3. Refill pool/inline block & copy (handles RLE decompression transparently).
    while (len > 0u && pos_ < rawSize_) {
        if (!refillBuffer()) {
            break;
        }
        const size_t avail = static_cast<size_t>(bufLen_ - bufPos_);
        const size_t take = (len < avail) ? len : avail;
        std::memcpy(dst, activePtr_ + bufPos_, take);
        bufPos_ += static_cast<uint32_t>(take);
        pos_ += static_cast<ValueLength>(take);
        dst += take;
        len -= take;
        total += take;
    }
    return total;
}

bool ValueStream::seek(size_t offset) noexcept {
    if (!open_ || error_ || offset > rawSize_) {
        return false;
    }
    if (offset == pos_) {
        return true;
    }

    // O(1) pure-RAM seek inside the buffered window (always hits when isBufferedFull() == true!).
    if (bufLen_ > 0u && offset >= bufStartPos_ && offset < (static_cast<size_t>(bufStartPos_) + bufLen_)) {
        bufPos_ = static_cast<uint32_t>(offset - bufStartPos_);
        pos_ = static_cast<ValueLength>(offset);
        return true;
    }
    if (file_ == nullptr) {
        // Full-RAM snapshot seeking exactly to EOF (offset == rawSize_).
        if (offset == rawSize_) {
            bufPos_ = bufLen_;
            pos_ = rawSize_;
            return true;
        }
        return false;
    }

    if (!compressed_) {
        if (!file_->seek(static_cast<LogOffset>(dataStart_ + offset), FileSeek::Set)) {
            error_ = make_error_code(ErrorCode::FileSeekFailed);
            return false;
        }
        pos_ = static_cast<ValueLength>(offset);
        compPos_ = static_cast<uint32_t>(offset);
        bufStartPos_ = pos_;
        bufPos_ = 0;
        bufLen_ = 0;
        return true;
    }

    // RLE-compressed streaming seek missing buffered window.
    const uint32_t bufEnd = bufStartPos_ + bufLen_;
    if (offset < bufEnd) {
        const uint32_t rleStart = dataStart_ + static_cast<uint32_t>(compression::kHeaderSize);
        if (!file_->seek(static_cast<LogOffset>(rleStart), FileSeek::Set)) {
            error_ = make_error_code(ErrorCode::FileSeekFailed);
            return false;
        }
        pos_ = 0;
        compPos_ = static_cast<uint32_t>(compression::kHeaderSize);
        runRemaining_ = 0;
        runIsRepeat_ = false;
    } else {
        pos_ = bufEnd;
    }
    bufStartPos_ = pos_;
    bufPos_ = 0;
    bufLen_ = 0;

    while (pos_ < offset) {
        const size_t remainSkip = offset - pos_;
        if (runRemaining_ == 0u && !advanceRlePacket()) {
            return false;
        }
        const size_t take = (remainSkip < runRemaining_) ? remainSkip : runRemaining_;
        if (runIsRepeat_) {
            runRemaining_ = static_cast<uint8_t>(runRemaining_ - take);
            pos_ += static_cast<ValueLength>(take);
        } else {
            const size_t chunk = (take < bufCap_) ? take : static_cast<size_t>(bufCap_);
            const size_t got = readRawBlock(activePtr_, chunk);
            if (got == 0u) {
                return false;
            }
            runRemaining_ = static_cast<uint8_t>(runRemaining_ - got);
            pos_ += static_cast<ValueLength>(got);
        }
    }
    bufStartPos_ = pos_;
    return true;
}

} // namespace smartkv