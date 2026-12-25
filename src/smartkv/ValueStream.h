/**
 * @file ValueStream.h
 * @brief High-speed, single-mode RAII ValueStream for SmartKV (inherits Arduino ::Stream).
 *
 * Automatically uses free RAM strictly inside SmartKV's own MemoryPool (never calls raw
 * new[] on the system heap and never evicts Cache or Index entries):
 *
 * 1) Fast snapshot path (when the value fits in 32 B inline or free MemoryPool space):
 *    Reads (and transparently RLE-decompresses) the value in ONE burst without opening a
 *    second LittleFS file handle (~10x-50x faster on ESP8266 LittleFS, 0 B extra handle RAM,
 *    safe even if the mount is modified afterwards). All read(), peek(), readBytes(), and
 *    seek() calls run in O(1) pure RAM.
 * 2) Streaming path (when the value exceeds free MemoryPool space):
 *    Opens a dedicated read handle, borrows the maximum available MemoryPool block (or falls
 *    back to the 32 B inline buffer if the pool is full), streams and RLE-decompresses
 *    block-by-block, and supports O(1) seek() inside the active RAM window.
 *
 * Every borrowed MemoryPool byte and any open file handle are returned immediately on
 * close() or scope exit (RAII).
 */

#ifndef SMARTKV_VALUE_STREAM_H
#define SMARTKV_VALUE_STREAM_H

#include <cstddef>
#include <cstdint>
#include <system_error>

#include "smartkv/Error.h"
#include "smartkv/Types.h"

#if defined(SKV_HAS_ARDUINO)
#  include <Stream.h>
#endif

namespace smartkv {

class IFile;
class IFilesystem;
class MemoryPool;
class StorageEngine;

/**
 * @brief Move-only RAII read stream over a persisted SmartKV value.
 */
class ValueStream final
#if defined(SKV_HAS_ARDUINO)
    : public ::Stream
#endif
{
public:
    /** @brief Constructs an empty/closed ValueStream. */
    ValueStream() noexcept : open_(false), compressed_(false), runIsRepeat_(false) {}

    /** @brief Constructs a failed ValueStream carrying @p ec. */
    explicit ValueStream(std::error_code ec) noexcept
        : error_(ec), open_(false), compressed_(false), runIsRepeat_(false) {}

    /** @brief Automatically closes any open file handle and returns any borrowed pool block. */
    ~ValueStream() noexcept;

    ValueStream(const ValueStream&) = delete;
    ValueStream& operator=(const ValueStream&) = delete;

    ValueStream(ValueStream&& other) noexcept;
    ValueStream& operator=(ValueStream&& other) noexcept;

    /** @brief Returns true if the stream is open and ready for reading. */
    bool isValid() const noexcept { return open_ && !error_; }

    /** @brief Boolean convenience check (true when open with no error). */
    explicit operator bool() const noexcept { return isValid(); }

    /** @brief Returns the last error encountered when opening or reading (empty on success). */
    std::error_code error() const noexcept { return error_; }

    /** @brief Total logical (uncompressed) byte length of the value. */
    ValueLength size() const noexcept { return rawSize_; }

    /** @brief Current logical byte read position within [0 .. size()]. */
    ValueLength position() const noexcept { return pos_; }

    /** @brief Returns true when no unread bytes remain (or stream is closed). */
    bool eof() const noexcept { return !open_ || pos_ >= rawSize_; }

    /** @brief Returns stored TypeId metadata of the streamed value. */
    TypeId typeId() const noexcept { return typeId_; }

    /** @brief Returns stored FormatVersion metadata of the streamed value. */
    FormatVersion typeVersion() const noexcept { return typeVersion_; }

    /** @brief Returns true if the stored value used PackBits RLE compression. */
    bool isCompressed() const noexcept { return compressed_; }

    /** @brief Returns true if a buffer leased from SmartKV's MemoryPool is currently held. */
    bool isUsingPoolBuffer() const noexcept { return poolBuf_ != nullptr; }

    /** @brief Returns true if the whole value was loaded eagerly (no open file handle held). */
    bool isBufferedFull() const noexcept { return open_ && file_ == nullptr; }

    /** @brief Returns active buffer capacity in bytes (32 B inline, >32 B from MemoryPool). */
    uint32_t bufferCapacity() const noexcept { return bufCap_; }

    /** @brief Returns number of unread logical bytes currently hot in RAM. */
    uint32_t bufferedAvailable() const noexcept { return (bufLen_ > bufPos_) ? (bufLen_ - bufPos_) : 0u; }

    /** @brief Closes any open file handle and returns any borrowed pool buffer (idempotent). */
    void close() noexcept;

    /**
     * @brief Seeks to logical byte offset @p offset within [0 .. size()].
     *        O(1) pure RAM when @p offset lies inside the active buffered window (always true
     *        when isBufferedFull() == true).
     */
    bool seek(size_t offset) noexcept;

    /**
     * @brief Reads up to @p len logical bytes into @p dst using the fast bulk path.
     * @return Actual number of bytes copied into @p dst (0 on EOF or error).
     */
    size_t readInto(uint8_t* dst, size_t len) noexcept;

    // -----------------------------------------------------------------------
    // Arduino ::Stream-compatible interface
    // -----------------------------------------------------------------------

#if defined(SKV_HAS_ARDUINO)
    int available() override;
    int read() override;
    int peek() override;
    size_t write(uint8_t) override { return 0; }
    size_t write(const uint8_t*, size_t) override { return 0; }
    void flush() override {}
#else
    int available() noexcept;
    int read() noexcept;
    int peek() noexcept;
#endif

private:
    friend class StorageEngine;

    static constexpr uint32_t kInlineBufSize = 32u;

    /** @brief Attempts to preload entire value into inline or free MemoryPool RAM (no handle kept). */
    bool tryOpenBufferedFull(IFile* readHandle, uint32_t dataStart,
                             ValueLength rawSize, uint32_t compSize,
                             bool compressed, TypeId typeId, FormatVersion typeVersion,
                             MemoryPool* pool) noexcept;

    /** @brief Opens streaming mode using a dedicated read handle + best available pool block. */
    void openStreaming(IFilesystem* fs, MemoryPool* pool, IFile* ownedFile, uint32_t dataStart,
                       ValueLength rawSize, uint32_t compSize,
                       bool compressed, TypeId typeId, FormatVersion typeVersion) noexcept;

    void acquireBestPoolBuffer(uint32_t remaining) noexcept;
    void freePoolSlot() noexcept;
    void moveFrom(ValueStream& other) noexcept;
    int readRawByte() noexcept;
    size_t readRawBlock(uint8_t* dst, size_t len) noexcept;
    bool refillBuffer() noexcept;
    bool advanceRlePacket() noexcept;

    IFilesystem* fs_ = nullptr;
    MemoryPool* pool_ = nullptr;
    IFile* file_ = nullptr;              /**< Non-null only in streaming mode (nullptr in full snapshot). */
    uint8_t* poolBuf_ = nullptr;         /**< Block leased strictly from SmartKV's MemoryPool. */
    uint8_t* activePtr_ = inlineBuf_;    /**< Cached hot-path pointer to poolBuf_ or inlineBuf_. */
    uint32_t poolAllocSize_ = 0;         /**< Exact size passed to MemoryPool::allocate/deallocate. */
    uint32_t dataStart_ = 0;             /**< File byte offset of payload start. */
    ValueLength rawSize_ = 0;            /**< Logical uncompressed value length. */
    ValueLength pos_ = 0;                /**< Current logical read offset. */
    uint32_t compSize_ = 0;              /**< Stored byte length on flash. */
    uint32_t compPos_ = 0;               /**< Current raw offset inside stored flash bytes. */
    uint32_t bufStartPos_ = 0;           /**< Logical value offset corresponding to activePtr_[0]. */
    uint32_t bufPos_ = 0;                /**< Current read cursor inside activePtr_. */
    uint32_t bufLen_ = 0;                /**< Number of valid bytes currently in activePtr_. */
    uint32_t bufCap_ = kInlineBufSize;   /**< Capacity of activePtr_ in bytes. */
    std::error_code error_{};
    TypeId typeId_ = 0;
    FormatVersion typeVersion_ = 0;
    uint8_t inlineBuf_[kInlineBufSize]{};
    uint8_t runRemaining_ = 0;           /**< Remaining bytes in active PackBits RLE packet. */
    uint8_t runByte_ = 0;                /**< Byte value for active repeat RLE packet. */
    bool open_ : 1;
    bool compressed_ : 1;
    bool runIsRepeat_ : 1;
};

} // namespace smartkv

#endif // SMARTKV_VALUE_STREAM_H