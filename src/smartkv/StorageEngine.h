/**
 * @file StorageEngine.h
 * @brief Append-only persistent log storage with checkpoints, safe compaction, and recovery.
 *
 * Manages records on an externally supplied IFilesystem, coordinates with IndexEngine
 * (full key verification on hash match) and MemoryPool (bounded streaming scratch buffers),
 * and guarantees power-loss-safe generation switching during compaction.
 */

#ifndef SMARTKV_STORAGE_ENGINE_H
#define SMARTKV_STORAGE_ENGINE_H

#include <cstdint>
#include <new>
#include <system_error>

#include "smartkv/Config.h"
#include "smartkv/Error.h"
#include "smartkv/Filesystem.h"
#include "smartkv/Hash.h"
#include "smartkv/IndexEngine.h"
#include "smartkv/MemoryPool.h"
#include "smartkv/Serialization.h"
#include "smartkv/StorageFormat.h"
#include "smartkv/Types.h"
#include "smartkv/ValueStream.h"

namespace smartkv {

struct BatchWriteItem;

/**
 * @brief Persistent append-only key-value storage engine.
 */
class StorageEngine {
public:
    StorageEngine() noexcept : initialized_(false), compacting_(false) {}
    ~StorageEngine() noexcept;

    StorageEngine(const StorageEngine&) = delete;
    StorageEngine& operator=(const StorageEngine&) = delete;

    /**
     * @brief Initializes storage, loads manifest/checkpoint, and recovers the active log.
     */
    std::error_code init(IFilesystem* fs, MemoryPool* pool, IndexEngine* index,
                         const StorageConfig& config) noexcept;

    /**
     * @brief Closes any retained file handles without deleting persisted data.
     */
    void shutdown() noexcept;

    /**
     * @brief Appends a serialized key-value record (creates or logically updates @p key).
     */
    std::error_code putRaw(const uint8_t* key, KeyLength keyLen,
                           const uint8_t* value, ValueLength valueLen,
                           TypeId typeId, FormatVersion typeVersion,
                           KeyHash keyHash, uint8_t tag,
                           bool skipDuplicateCheck = false) noexcept;

    /** @brief Increments skippedDuplicateWrites telemetry (used when SmartKV skips via cache). */
    void recordSkippedDuplicate() noexcept { ++stats_.skippedDuplicateWrites; }

    /**
     * @brief Appends multiple raw records using ONE open file handle and a SINGLE flush().
     */
    std::error_code putBatchRaw(const struct BatchWriteItem* items, size_t count,
                                size_t* outCompleted = nullptr) noexcept;

    /**
     * @brief Appends a key-value record using a streaming serializer callback (zero large temp buffer).
     */
    template <typename T>
    std::error_code putTyped(const uint8_t* key, KeyLength keyLen,
                             const T& value, KeyHash keyHash, uint8_t tag) noexcept;

    /**
     * @brief Retrieves record metadata and copies payload into @p outBuffer.
     */
    std::error_code getRaw(KeyHash keyHash, const uint8_t* key, KeyLength keyLen, uint8_t tag,
                           uint8_t* outBuffer, size_t outCapacity,
                           ValueLength& outLen, TypeId& outType, FormatVersion& outVer) noexcept;

    /**
     * @brief Streams a stored record directly into Serializer<T>::deserialize().
     */
    template <typename T>
    std::error_code getTyped(KeyHash keyHash, const uint8_t* key, KeyLength keyLen, uint8_t tag,
                             T& outValue) noexcept;

    /**
     * @brief Retrieves only the stored payload length and type metadata without reading value bytes.
     */
    std::error_code getMeta(KeyHash keyHash, const uint8_t* key, KeyLength keyLen, uint8_t tag,
                            ValueLength& outLen, TypeId& outType, FormatVersion& outVer) noexcept;

    /**
     * @brief Checks whether @p key currently exists in storage.
     */
    bool exists(KeyHash keyHash, const uint8_t* key, KeyLength keyLen, uint8_t tag) noexcept;

    /**
     * @brief Appends a tombstone record and removes @p key from the index.
     */
    std::error_code remove(KeyHash keyHash, const uint8_t* key, KeyLength keyLen, uint8_t tag) noexcept;

    /**
     * @brief Flushes any open/pending write buffers to the filesystem.
     */
    std::error_code sync() noexcept;

    /**
     * @brief Persists an index checkpoint for fast startup recovery.
     */
    std::error_code saveCheckpoint() noexcept;

    /**
     * @brief Safely compacts active records into a new generation and atomically switches manifest.
     *        Automatically supports streaming zero-RAM-index compaction when in fallbackMode.
     */
    std::error_code compact() noexcept;

    /** @brief Returns true if a checkpoint or auto-compaction is currently due. */
    bool needsMaintenance() const noexcept;

    /** @brief Runs at most one pending maintenance task (checkpoint or compaction). */
    std::error_code tick() noexcept;

    /**
     * @brief Streams every active key matching optional @p prefix (nullptr = all keys).
     */
    std::error_code forEachKey(const char* prefix, KeyListVisitor visitor, void* userData) noexcept;

    /** @brief Counts active keys matching optional @p prefix (nullptr = all keys). */
    uint32_t countKeys(const char* prefix = nullptr) noexcept;

    /**
     * @brief Streams a stored value in small stack chunks without loading the whole value into RAM.
     */
    std::error_code streamValue(KeyHash keyHash, const uint8_t* key, KeyLength keyLen, uint8_t tag,
                                ValueChunkVisitor visitor, void* userData,
                                size_t chunkSize = 64u) noexcept;

    /**
     * @brief Reads only bytes [@p offset .. @p offset + @p length) of a stored value directly from flash.
     */
    std::error_code readSlice(KeyHash keyHash, const uint8_t* key, KeyLength keyLen, uint8_t tag,
                              size_t offset, uint8_t* outBuffer, size_t length,
                              size_t& outRead) noexcept;

    /**
     * @brief Opens a zero-heap RAII ValueStream positioned at byte 0 of @p key's logical value.
     */
    ValueStream openValueStream(KeyHash keyHash, const uint8_t* key, KeyLength keyLen,
                                uint8_t tag) noexcept;

    /**
     * @brief Scans the entire active log and validates checksums & commit markers.
     */
    std::error_code verifyIntegrity(uint32_t& outValidRecords, uint32_t& outCorruptRecords) noexcept;

    /**
     * @brief Clears all persisted SmartKV data, checkpoints, and resets manifest generation.
     */
    std::error_code clearAll() noexcept;

    /**
     * @brief Returns storage engine statistics snapshot.
     */
    StorageStats stats() const noexcept { return stats_; }

    bool readOnly() const noexcept { return config_.readOnly; }

    /** @brief Dynamically updates read-only state (used when SharedMount gains/loses writers). */
    void setReadOnly(bool ro) noexcept { config_.readOnly = ro; }

    /**
     * @brief Callback used by IndexEngine to verify complete key bytes on flash.
     */
    static bool matchKeyOnDisk(const IndexEntry& entry, const uint8_t* key,
                               KeyLength keyLen, void* userData) noexcept;

private:
    /** @brief Streaming IWriter wrapping an open IFile and updating CRC32 on the fly. */
    class FileCrcWriter final : public IWriter {
    public:
        FileCrcWriter(IFile* file, Crc32* crc) noexcept : file_(file), crc_(crc) {}
        std::error_code write(const uint8_t* data, size_t len) noexcept override;
        uint32_t bytesWritten() const noexcept { return written_; }
    private:
        IFile* file_;
        Crc32* crc_;
        uint32_t written_ = 0;
    };

    /** @brief Bounded streaming IReader reading exact payload length and updating CRC32 on the fly. */
    class FileBoundedReader final : public IReader {
    public:
        FileBoundedReader(IFile* file, size_t totalLen, Crc32* crc = nullptr) noexcept
            : file_(file), remaining_(totalLen), crc_(crc) {}
        std::error_code read(uint8_t* data, size_t len) noexcept override;
        size_t remaining() const noexcept override { return remaining_; }
    private:
        IFile* file_;
        size_t remaining_;
        Crc32* crc_;
    };

    /** @brief Context allowing IndexEngine::find to reuse an already-open read handle (1 open per op). */
    struct MatchFileCtx {
        StorageEngine* self;
        IFile* file;
    };
    static bool matchKeyWithOpenFile(const IndexEntry& entry, const uint8_t* key,
                                     KeyLength keyLen, void* userData) noexcept;

    void makeDataPath(GenerationId gen, char* out, size_t outSize) const noexcept;
    void makeCheckpointPath(GenerationId gen, char* out, size_t outSize) const noexcept;
    void makeManifestPath(const char* suffix, char* out, size_t outSize) const noexcept;
    void makeBlobPath(uint32_t blobId, char* out, size_t outSize) const noexcept;
    void cleanupOrphanTempFiles() noexcept;
    void deleteBlobIfPresent(uint32_t blobId) noexcept;
    bool readExistingBlobId(KeyHash keyHash, const uint8_t* key, KeyLength keyLen,
                            uint8_t tag, uint32_t& outBlobId) noexcept;
    std::error_code writeExternalBlob(uint32_t blobId, const uint8_t* data, ValueLength rawLen,
                                      bool tryCompress, format::ExternalBlobDesc& outDesc,
                                      uint8_t& outFlags) noexcept;
    std::error_code readExternalBlob(const format::ExternalBlobDesc& desc, bool compressed,
                                     uint8_t* outBuffer, size_t outCapacity) noexcept;

    std::error_code loadManifest(format::ManifestData& out) noexcept;
    std::error_code saveManifest(const format::ManifestData& m) noexcept;
    std::error_code loadCheckpoint(GenerationId gen, format::CheckpointHeader& outHeader) noexcept;
    std::error_code replayLogFrom(LogOffset startOffset, const char* dataPath) noexcept;
    std::error_code readRecordHeaderOnly(IFile* file, LogOffset offset,
                                         format::RecordHeader& outHeader,
                                         uint8_t outHdrBuf[format::kRecordHeaderSize],
                                         LogOffset fileSize) noexcept;
    std::error_code feedKeyIntoCrc(IFile* file, KeyLength keyLen, Crc32& crc) noexcept;
    std::error_code verifyRecordTrailer(IFile* file, const Crc32& crc) noexcept;
    std::error_code readAndValidateRecordAt(IFile* file, LogOffset offset,
                                            format::RecordHeader& outHeader,
                                            bool verifyPayloadCrc,
                                            LogOffset fileSize) noexcept;
    bool compareKeyAt(IFile* file, LogOffset offset, KeyLength keyLen, const uint8_t* key) noexcept;
    bool isStoredValueIdentical(KeyHash keyHash, const uint8_t* key, KeyLength keyLen, uint8_t tag,
                                const uint8_t* value, ValueLength valueLen,
                                TypeId typeId, FormatVersion typeVersion) noexcept;
    bool fallbackFind(KeyHash keyHash, const uint8_t* key, KeyLength keyLen,
                      IndexEntry& outEntry, format::RecordHeader& outHeader) noexcept;
    IFile* openActiveForRead() noexcept;
    void closeReadHandle(IFile* file) noexcept;
    void closeRetainedHandles() noexcept;
    std::error_code compactFallback() noexcept;
    bool copyRecordBytes(IFile* src, LogOffset offset, uint32_t totalLen, IFile* dst) noexcept;
    bool shouldAutoCompact() const noexcept;
    void runPostWriteMaintenance() noexcept;
    std::error_code appendRecordHeaderAndVerify(
        const uint8_t* key, KeyLength keyLen,
        ValueLength valueLen, TypeId typeId, FormatVersion typeVersion,
        uint8_t flags, KeyHash keyHash, uint8_t tag,
        IFile* writeFile, LogOffset recordOffset, SequenceNumber seq,
        const uint8_t* rawValue, void (*streamFn)(const void*, IWriter&, std::error_code&),
        const void* streamCtx) noexcept;

    IFilesystem* fs_ = nullptr;
    MemoryPool* pool_ = nullptr;
    IndexEngine* index_ = nullptr;
    StorageConfig config_{};
    StorageStats stats_{};

    GenerationId activeGen_ = 0;
    GenerationId checkpointGen_ = 0;
    SequenceNumber nextSeq_ = 1;
    LogOffset logEndOffset_ = 0;
    LogOffset checkpointOffset_ = 0;
    SequenceNumber checkpointSeq_ = 0;
    uint16_t writesSinceCheckpoint_ = 0;
    IFile* retainedAppendHandle_ = nullptr;
    IFile* retainedReadHandle_ = nullptr;
    bool initialized_ : 1;
    bool compacting_ : 1;
};

template <typename T>
std::error_code StorageEngine::putTyped(const uint8_t* key, KeyLength keyLen,
                                        const T& value, KeyHash keyHash, uint8_t tag) noexcept {
    static_assert(Serializer<T>::supported, "No smartkv::Serializer<T> specialization found for this type");
    if (!initialized_) {
        return make_error_code(ErrorCode::NotInitialized);
    }
    if (config_.readOnly) {
        return make_error_code(ErrorCode::ReadOnly);
    }
    if (key == nullptr || keyLen == 0) {
        return make_error_code(ErrorCode::InvalidKey);
    }
    if (keyLen > config_.maxKeyLength) {
        return make_error_code(ErrorCode::KeyTooLong);
    }

    const size_t valueLen = Serializer<T>::encodedSize(value);
    if (valueLen > config_.maxValueSize) {
        return make_error_code(ErrorCode::ValueTooLarge);
    }

    // Optional duplicate-value skip for small payloads (avoids unnecessary flash append & wear).
    if (config_.skipUnchangedWrites && valueLen <= 128u) {
        uint8_t cmpBuf[128];
        BufferWriter bw(cmpBuf, valueLen);
        if (!Serializer<T>::serialize(value, bw) && bw.written() == valueLen) {
            if (isStoredValueIdentical(keyHash, key, keyLen, tag, cmpBuf,
                                       static_cast<ValueLength>(valueLen),
                                       resolveTypeId<T>(), Serializer<T>::version)) {
                ++stats_.skippedDuplicateWrites;
                return ok();
            }
        }
    }

    // For values eligible for external blob offload or RLE compression, route through putRaw().
    const bool wantBlob = (config_.externalBlobThreshold > 0u && valueLen >= config_.externalBlobThreshold);
    const bool wantCmp = (config_.enableCompression && valueLen >= config_.compressMinSize);
    if (wantBlob || wantCmp) {
        uint8_t* tmp = new (std::nothrow) uint8_t[valueLen];
        if (tmp != nullptr) {
            BufferWriter bw(tmp, valueLen);
            const std::error_code serEc = Serializer<T>::serialize(value, bw);
            if (!serEc && bw.written() == valueLen) {
                const std::error_code ec = putRaw(key, keyLen, tmp, static_cast<ValueLength>(valueLen),
                                                  resolveTypeId<T>(), Serializer<T>::version,
                                                  keyHash, tag, /*skipDuplicateCheck=*/true);
                delete[] tmp;
                return ec;
            }
            delete[] tmp;
            if (serEc) {
                return serEc;
            }
        }
    }

    const size_t recordSize = format::kRecordOverhead + keyLen + valueLen;
    if (logEndOffset_ + recordSize > config_.maxLogSize) {
        if (config_.autoCompaction && !compacting_) {
            (void)compact();
        }
        if (logEndOffset_ + recordSize > config_.maxLogSize) {
            return make_error_code(ErrorCode::LogFull);
        }
    }

    closeRetainedHandles();
    char path[68];
    makeDataPath(activeGen_, path, sizeof(path));
    IFile* file = fs_->open(path, FileMode::Append);
    if (file == nullptr) {
        return make_error_code(ErrorCode::FileOpenFailed);
    }

    // Ensure logical write starts at known valid end offset.
    const LogOffset recordOffset = file->size();
    const SequenceNumber seq = nextSeq_;

    struct StreamCtx {
        const T* value;
    } ctx{&value};

    auto streamFn = [](const void* rawCtx, IWriter& w, std::error_code& ec) {
        const auto* c = static_cast<const StreamCtx*>(rawCtx);
        ec = Serializer<T>::serialize(*c->value, w);
    };

    const std::error_code ec = appendRecordHeaderAndVerify(
        key, keyLen, static_cast<ValueLength>(valueLen),
        resolveTypeId<T>(), Serializer<T>::version, 0u,
        keyHash, tag, file, recordOffset, seq, nullptr, streamFn, &ctx);

    fs_->close(file);
    if (!ec) {
        runPostWriteMaintenance();
    }
    return ec;
}

template <typename T>
std::error_code StorageEngine::getTyped(KeyHash keyHash, const uint8_t* key, KeyLength keyLen,
                                        uint8_t tag, T& outValue) noexcept {
    static_assert(Serializer<T>::supported, "No smartkv::Serializer<T> specialization found for this type");
    if (!initialized_) {
        return make_error_code(ErrorCode::NotInitialized);
    }
    if (key == nullptr || keyLen == 0) {
        return make_error_code(ErrorCode::InvalidKey);
    }

    if (index_->size() == 0 && !index_->stats().fallbackMode) {
        return make_error_code(ErrorCode::KeyNotFound);
    }

    IFile* file = openActiveForRead();
    if (file == nullptr) {
        return make_error_code(ErrorCode::FileOpenFailed);
    }

    IndexEntry entry{};
    format::RecordHeader hdr{};
    MatchFileCtx mctx{this, file};
    bool found = index_->find(keyHash, key, keyLen, tag, &StorageEngine::matchKeyWithOpenFile, &mctx, entry);
    if (!found && index_->stats().fallbackMode) {
        closeReadHandle(file);
        found = fallbackFind(keyHash, key, keyLen, entry, hdr);
        if (found) {
            file = openActiveForRead();
            if (file == nullptr) {
                return make_error_code(ErrorCode::FileOpenFailed);
            }
        }
    }
    if (!found) {
        closeReadHandle(file);
        return make_error_code(ErrorCode::KeyNotFound);
    }

    // Single-pass streaming CRC32 verification while deserializing directly into outValue.
    uint8_t hdrBuf[format::kRecordHeaderSize];
    const LogOffset fileSize = file->size();
    const std::error_code hdrEc = readRecordHeaderOnly(file, entry.offset, hdr, hdrBuf, fileSize);
    if (hdrEc) {
        closeReadHandle(file);
        return hdrEc;
    }
    if (hdr.typeId != resolveTypeId<T>()) {
        closeReadHandle(file);
        return make_error_code(ErrorCode::TypeMismatch);
    }
    if (hdr.typeVersion != Serializer<T>::version) {
        closeReadHandle(file);
        return make_error_code(ErrorCode::UnsupportedFormatVersion);
    }

    // Transparently handle external blobs and RLE-compressed records via getRaw().
    if (hdr.isExternalBlob() || hdr.isCompressed()) {
        closeReadHandle(file);
        ValueLength rawLen = 0;
        TypeId metaType = 0;
        FormatVersion metaVer = 0;
        const std::error_code metaEc = getMeta(keyHash, key, keyLen, tag, rawLen, metaType, metaVer);
        if (metaEc) {
            return metaEc;
        }
        uint8_t* tmp = new (std::nothrow) uint8_t[rawLen > 0 ? rawLen : 1u];
        if (tmp == nullptr) {
            return make_error_code(ErrorCode::OutOfMemory);
        }
        ValueLength gotLen = 0;
        const std::error_code rawEc = getRaw(keyHash, key, keyLen, tag, tmp, rawLen, gotLen, metaType, metaVer);
        if (rawEc) {
            delete[] tmp;
            return rawEc;
        }
        BufferReader br(tmp, gotLen);
        const std::error_code decEc = Serializer<T>::deserialize(outValue, br);
        delete[] tmp;
        return decEc;
    }

    Crc32 crc;
    crc.update(hdrBuf, sizeof(hdrBuf));
    const std::error_code keyCrcEc = feedKeyIntoCrc(file, hdr.keyLen, crc);
    if (keyCrcEc) {
        closeReadHandle(file);
        return keyCrcEc;
    }

    FileBoundedReader reader(file, hdr.valueLen, &crc);
    const std::error_code decEc = Serializer<T>::deserialize(outValue, reader);
    if (decEc) {
        closeReadHandle(file);
        return decEc;
    }

    // Feed any trailing unread payload bytes (if custom codec stopped early) before checking trailer.
    uint8_t drain[64];
    while (reader.remaining() > 0) {
        const size_t chunk = (reader.remaining() < sizeof(drain)) ? reader.remaining() : sizeof(drain);
        if (reader.read(drain, chunk)) {
            closeReadHandle(file);
            return make_error_code(ErrorCode::FileReadFailed);
        }
    }

    const std::error_code trEc = verifyRecordTrailer(file, crc);
    closeReadHandle(file);
    if (trEc) {
        return trEc;
    }
    ++stats_.getCount;
    return ok();
}

} // namespace smartkv

#endif // SMARTKV_STORAGE_ENGINE_H
