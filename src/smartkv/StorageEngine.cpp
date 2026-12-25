/**
 * @file StorageEngine.cpp
 * @brief Implementation of SmartKV append-only log, checkpoints, recovery, and safe compaction.
 */

#include "smartkv/StorageEngine.h"

#include <cstdio>
#include <cstring>

#include "smartkv/Compression.h"
#include "smartkv/Hash.h"
#include "smartkv/Logging.h"

#include <new>

#if defined(SKV_HAS_ARDUINO)
#  include <Arduino.h>
#endif

namespace smartkv {

namespace {

constexpr const char* kTagStg = "SKV.STG";
constexpr const char* kTagCkp = "SKV.CKP";
constexpr const char* kTagCmp = "SKV.CMP";
constexpr size_t kPathBufSize = 68u; // Fits baseDir (<= 48) + "/manifest.tmp" + null comfortably.

inline void skvYield() noexcept {
#if defined(SKV_TARGET_ESP8266) && defined(SKV_HAS_ARDUINO)
    // ESP.wdtFeed() is safe in both cont and sys contexts and never triggers __yield() panic.
    ESP.wdtFeed();
#elif defined(SKV_HAS_ARDUINO)
    yield();
#endif
}

const char* dirPrefix(const char* dir) noexcept {
    if (dir == nullptr || dir[0] == '\0') {
        return "/smartkv";
    }
    return (dir[0] == '/' && dir[1] == '\0') ? "" : dir;
}

} // namespace

// ---------------------------------------------------------------------------
// Streaming wrappers
// ---------------------------------------------------------------------------

std::error_code StorageEngine::FileCrcWriter::write(const uint8_t* data, size_t len) noexcept {
    if (len == 0) {
        return ok();
    }
    if (file_ == nullptr || data == nullptr) {
        return make_error_code(ErrorCode::FileWriteFailed);
    }
    const size_t n = file_->write(data, len);
    if (n != len) {
        return make_error_code(ErrorCode::FileWriteFailed);
    }
    if (crc_ != nullptr) {
        crc_->update(data, len);
    }
    written_ += static_cast<uint32_t>(n);
    return ok();
}

std::error_code StorageEngine::FileBoundedReader::read(uint8_t* data, size_t len) noexcept {
    if (len > remaining_) {
        return make_error_code(ErrorCode::DeserializationFailed);
    }
    if (len == 0) {
        return ok();
    }
    if (file_ == nullptr || data == nullptr) {
        return make_error_code(ErrorCode::FileReadFailed);
    }
    const size_t n = file_->read(data, len);
    if (n != len) {
        return make_error_code(ErrorCode::FileReadFailed);
    }
    if (crc_ != nullptr) {
        crc_->update(data, len);
    }
    remaining_ -= len;
    return ok();
}

bool StorageEngine::matchKeyWithOpenFile(const IndexEntry& entry, const uint8_t* key,
                                         KeyLength keyLen, void* userData) noexcept {
    auto* ctx = static_cast<MatchFileCtx*>(userData);
    if (ctx == nullptr || ctx->self == nullptr || ctx->file == nullptr || entry.keyLen != keyLen) {
        return false;
    }
    return ctx->self->compareKeyAt(ctx->file, entry.offset, keyLen, key);
}

// ---------------------------------------------------------------------------
// Lifecycle & path helpers
// ---------------------------------------------------------------------------

StorageEngine::~StorageEngine() noexcept {
    shutdown();
}

void StorageEngine::makeDataPath(GenerationId gen, char* out, size_t outSize) const noexcept {
#if SKV_USE_PGM_FMT
    snprintf_P(out, outSize, SKV_PSTR("%s/data_%u.log"), dirPrefix(config_.baseDir), static_cast<unsigned>(gen));
#else
    std::snprintf(out, outSize, "%s/data_%u.log", dirPrefix(config_.baseDir), static_cast<unsigned>(gen));
#endif
}

void StorageEngine::makeCheckpointPath(GenerationId gen, char* out, size_t outSize) const noexcept {
#if SKV_USE_PGM_FMT
    snprintf_P(out, outSize, SKV_PSTR("%s/ckpt_%u.bin"), dirPrefix(config_.baseDir), static_cast<unsigned>(gen));
#else
    std::snprintf(out, outSize, "%s/ckpt_%u.bin", dirPrefix(config_.baseDir), static_cast<unsigned>(gen));
#endif
}

void StorageEngine::makeManifestPath(const char* suffix, char* out, size_t outSize) const noexcept {
#if SKV_USE_PGM_FMT
    snprintf_P(out, outSize, SKV_PSTR("%s/manifest.%s"), dirPrefix(config_.baseDir), suffix);
#else
    std::snprintf(out, outSize, "%s/manifest.%s", dirPrefix(config_.baseDir), suffix);
#endif
}

void StorageEngine::makeBlobPath(uint32_t blobId, char* out, size_t outSize) const noexcept {
#if SKV_USE_PGM_FMT
    snprintf_P(out, outSize, SKV_PSTR("%s/blob_%lu.bin"), dirPrefix(config_.baseDir),
               static_cast<unsigned long>(blobId));
#else
    std::snprintf(out, outSize, "%s/blob_%lu.bin", dirPrefix(config_.baseDir),
                  static_cast<unsigned long>(blobId));
#endif
}

void StorageEngine::deleteBlobIfPresent(uint32_t blobId) noexcept {
    if (fs_ == nullptr || config_.readOnly || blobId == 0u) {
        return;
    }
    char path[kPathBufSize];
    makeBlobPath(blobId, path, sizeof(path));
    if (fs_->exists(path)) {
        fs_->remove(path);
    }
}

bool StorageEngine::readExistingBlobId(KeyHash keyHash, const uint8_t* key, KeyLength keyLen,
                                       uint8_t tag, uint32_t& outBlobId) noexcept {
    outBlobId = 0u;
    if (index_->size() == 0) {
        return false;
    }
    IFile* file = openActiveForRead();
    if (file == nullptr) {
        return false;
    }
    IndexEntry entry{};
    MatchFileCtx mctx{this, file};
    if (!index_->find(keyHash, key, keyLen, tag, &StorageEngine::matchKeyWithOpenFile, &mctx, entry)) {
        closeReadHandle(file);
        return false;
    }
    format::RecordHeader hdr{};
    uint8_t hdrBuf[format::kRecordHeaderSize];
    if (readRecordHeaderOnly(file, entry.offset, hdr, hdrBuf, file->size()) ||
        !hdr.isExternalBlob() || hdr.valueLen != format::kExternalBlobDescSize) {
        closeReadHandle(file);
        return false;
    }
    if (!file->seek(entry.offset + format::kRecordHeaderSize + hdr.keyLen, FileSeek::Set)) {
        closeReadHandle(file);
        return false;
    }
    uint8_t descBuf[format::kExternalBlobDescSize];
    if (file->read(descBuf, sizeof(descBuf)) != sizeof(descBuf)) {
        closeReadHandle(file);
        return false;
    }
    closeReadHandle(file);
    format::ExternalBlobDesc desc{};
    format::decodeExternalBlobDesc(descBuf, desc);
    outBlobId = desc.blobId;
    return (outBlobId != 0u);
}

std::error_code StorageEngine::writeExternalBlob(uint32_t blobId, const uint8_t* data, ValueLength rawLen,
                                                 bool tryCompress, format::ExternalBlobDesc& outDesc,
                                                 uint8_t& outFlags) noexcept {
    outFlags = format::kFlagExternalBlob;
    const uint8_t* writePtr = data;
    uint32_t writeLen = rawLen;
    uint8_t* cmpBuf = nullptr;

    if (tryCompress && rawLen >= config_.compressMinSize && data != nullptr) {
        cmpBuf = new (std::nothrow) uint8_t[rawLen];
        if (cmpBuf != nullptr) {
            size_t cmpLen = 0;
            if (compression::compressRle(data, rawLen, cmpBuf, rawLen, cmpLen)) {
                writePtr = cmpBuf;
                writeLen = static_cast<uint32_t>(cmpLen);
                outFlags |= format::kFlagCompressed;
                ++stats_.compressedWrites;
                stats_.compressionBytesSaved += (rawLen - writeLen);
            } else {
                delete[] cmpBuf;
                cmpBuf = nullptr;
            }
        }
    }

    char path[kPathBufSize];
    makeBlobPath(blobId, path, sizeof(path));
    IFile* f = fs_->open(path, FileMode::WriteTruncate);
    if (f == nullptr) {
        delete[] cmpBuf;
        return make_error_code(ErrorCode::FileOpenFailed);
    }

    const size_t n = (writeLen > 0u) ? f->write(writePtr, writeLen) : 0u;
    const bool flushed = f->flush();
    fs_->close(f);

    if (n != writeLen || !flushed) {
        delete[] cmpBuf;
        fs_->remove(path);
        return make_error_code(ErrorCode::FileWriteFailed);
    }

    outDesc.blobId = blobId;
    outDesc.rawSize = rawLen;
    outDesc.storedSize = writeLen;
    outDesc.crc = crc32(writePtr, writeLen);
    delete[] cmpBuf;
    ++stats_.externalBlobsWritten;
    return ok();
}

std::error_code StorageEngine::readExternalBlob(const format::ExternalBlobDesc& desc, bool compressed,
                                                uint8_t* outBuffer, size_t outCapacity) noexcept {
    if (outBuffer == nullptr || outCapacity < desc.rawSize) {
        return make_error_code(ErrorCode::BufferTooSmall);
    }
    char path[kPathBufSize];
    makeBlobPath(desc.blobId, path, sizeof(path));
    IFile* f = fs_->open(path, FileMode::Read);
    if (f == nullptr) {
        return make_error_code(ErrorCode::FileOpenFailed);
    }
    if (f->size() != desc.storedSize) {
        fs_->close(f);
        return make_error_code(ErrorCode::CorruptedStorage);
    }

    if (compressed) {
        uint8_t* cmpBuf = new (std::nothrow) uint8_t[desc.storedSize > 0 ? desc.storedSize : 1u];
        if (cmpBuf == nullptr) {
            fs_->close(f);
            return make_error_code(ErrorCode::OutOfMemory);
        }
        if (f->read(cmpBuf, desc.storedSize) != desc.storedSize) {
            delete[] cmpBuf;
            fs_->close(f);
            return make_error_code(ErrorCode::FileReadFailed);
        }
        fs_->close(f);
        if (crc32(cmpBuf, desc.storedSize) != desc.crc) {
            delete[] cmpBuf;
            return make_error_code(ErrorCode::ChecksumMismatch);
        }
        size_t outLen = 0;
        const bool okDec = compression::decompressRle(cmpBuf, desc.storedSize, outBuffer, outCapacity, outLen);
        delete[] cmpBuf;
        return (okDec && outLen == desc.rawSize) ? ok() : make_error_code(ErrorCode::DeserializationFailed);
    }

    if (desc.storedSize > 0u && f->read(outBuffer, desc.storedSize) != desc.storedSize) {
        fs_->close(f);
        return make_error_code(ErrorCode::FileReadFailed);
    }
    fs_->close(f);
    if (crc32(outBuffer, desc.storedSize) != desc.crc) {
        return make_error_code(ErrorCode::ChecksumMismatch);
    }
    return ok();
}

void StorageEngine::cleanupOrphanTempFiles() noexcept {
    if (fs_ == nullptr || config_.readOnly) {
        return;
    }
    char path[kPathBufSize];
    uint8_t removed = 0;

    // 1. Remove leftover manifest.tmp left behind by a power loss before rename.
    makeManifestPath("tmp", path, sizeof(path));
    if (fs_->exists(path) && fs_->remove(path)) {
        ++removed;
    }

    // 2. Remove leftover checkpoint temp files around active/checkpoint generations.
    const GenerationId candidates[4] = {
        activeGen_,
        static_cast<GenerationId>(activeGen_ + 1u),
        (activeGen_ > 0u) ? static_cast<GenerationId>(activeGen_ - 1u) : static_cast<GenerationId>(0u),
        checkpointGen_
    };
    for (uint8_t i = 0; i < 4u; ++i) {
        bool dup = false;
        for (uint8_t j = 0; j < i; ++j) {
            if (candidates[j] == candidates[i]) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }
#if SKV_USE_PGM_FMT
        snprintf_P(path, sizeof(path), SKV_PSTR("%s/ckpt_%u.tmp"),
                   dirPrefix(config_.baseDir), static_cast<unsigned>(candidates[i]));
#else
        std::snprintf(path, sizeof(path), "%s/ckpt_%u.tmp",
                      dirPrefix(config_.baseDir), static_cast<unsigned>(candidates[i]));
#endif
        if (fs_->exists(path) && fs_->remove(path)) {
            ++removed;
        }
    }

    if (removed > 0u) {
        SKV_MLOGI_P(ModuleId::Storage, kTagStg,
                  "Cleaned %u orphan *.tmp file(s) during startup", static_cast<unsigned>(removed));
    }
}

void StorageEngine::closeRetainedHandles() noexcept {
    if (retainedReadHandle_ != nullptr && fs_ != nullptr) {
        fs_->close(retainedReadHandle_);
    }
    retainedReadHandle_ = nullptr;
    if (retainedAppendHandle_ != nullptr && fs_ != nullptr) {
        fs_->close(retainedAppendHandle_);
    }
    retainedAppendHandle_ = nullptr;
}

void StorageEngine::shutdown() noexcept {
    closeRetainedHandles();
    initialized_ = false;
}

std::error_code StorageEngine::init(IFilesystem* fs, MemoryPool* pool, IndexEngine* index,
                                    const StorageConfig& config) noexcept {
    if (fs == nullptr || pool == nullptr || index == nullptr) {
        return make_error_code(ErrorCode::InvalidArgument);
    }
    shutdown();
    fs_ = fs;
    pool_ = pool;
    index_ = index;
    config_ = config;
    stats_ = StorageStats{};
    activeGen_ = 0;
    checkpointGen_ = 0;
    nextSeq_ = 1;
    logEndOffset_ = 0;
    checkpointOffset_ = 0;
    checkpointSeq_ = 0;
    writesSinceCheckpoint_ = 0;

    if (!config_.readOnly && config_.baseDir != nullptr) {
        fs_->mkdir(config_.baseDir);
    }

    format::ManifestData manifest{};
    const std::error_code manEc = loadManifest(manifest);
    if (!manEc) {
        activeGen_ = manifest.activeGen;
        checkpointGen_ = manifest.checkpointGen;
        nextSeq_ = (manifest.nextSeq == 0) ? 1u : manifest.nextSeq;
        checkpointOffset_ = manifest.checkpointOffset;
        checkpointSeq_ = manifest.checkpointSeq;
        SKV_MLOGI_P(ModuleId::Storage, kTagStg,
                  "Manifest loaded: gen=%u ckpt=%u offset=%lu nextSeq=%lu",
                  static_cast<unsigned>(activeGen_),
                  static_cast<unsigned>(checkpointGen_),
                  static_cast<unsigned long>(checkpointOffset_),
                  static_cast<unsigned long>(nextSeq_));
    } else {
        SKV_MLOGI_P(ModuleId::Storage, kTagStg, "No valid manifest found; initializing fresh storage gen=0");
    }

    char dataPath[96];
    makeDataPath(activeGen_, dataPath, sizeof(dataPath));

    LogOffset replayFrom = 0;
    if (!manEc && checkpointOffset_ > 0) {
        format::CheckpointHeader ckptHdr{};
        const std::error_code ckEc = loadCheckpoint(checkpointGen_, ckptHdr);
        if (!ckEc && ckptHdr.dataGen == activeGen_) {
            replayFrom = ckptHdr.dataOffset;
            if (ckptHdr.lastSeq >= nextSeq_) {
                nextSeq_ = ckptHdr.lastSeq + 1u;
            }
            SKV_MLOGI_P(ModuleId::Checkpoint, kTagCkp,
                      "Loaded checkpoint gen=%u entries=%lu resumeOffset=%lu",
                      static_cast<unsigned>(checkpointGen_),
                      static_cast<unsigned long>(ckptHdr.entryCount),
                      static_cast<unsigned long>(replayFrom));
        } else {
            SKV_MLOGW_P(ModuleId::Checkpoint, kTagCkp, "Checkpoint invalid/mismatched; performing full log replay");
            index_->clear();
            const std::error_code idxEc = index_->init(pool_, config_.maxActiveKeys, pool_->config().maxIndexPages);
            if (idxEc) {
                return idxEc;
            }
            replayFrom = 0;
        }
    }

    if (fs_->exists(dataPath)) {
        const std::error_code repEc = replayLogFrom(replayFrom, dataPath);
        if (repEc) {
            return repEc;
        }
    } else {
        logEndOffset_ = 0;
    }

    stats_.activeGeneration = activeGen_;
    stats_.nextSequence = nextSeq_;
    stats_.activeLogSize = logEndOffset_;

    initialized_ = true;

    // If trailing incomplete/corrupt bytes were detected during recovery, compact (or reset empty log)
    // immediately so subsequent FileMode::Append writes never land after corrupt bytes.
    if (stats_.skippedCorruptRecords > 0 && config_.autoRecover && !config_.readOnly) {
        if (index_->size() > 0 && !index_->stats().fallbackMode) {
            SKV_MLOGW_P(ModuleId::Storage, kTagStg,
                      "Compacting active log to discard trailing corrupt bytes after recovery");
            (void)compact();
        } else if (index_->size() == 0 && fs_->exists(dataPath)) {
            fs_->remove(dataPath);
            logEndOffset_ = 0;
            stats_.activeLogSize = 0;
        }
    }

    if (manEc && !config_.readOnly) {
        format::ManifestData fresh{};
        fresh.activeGen = activeGen_;
        fresh.checkpointGen = checkpointGen_;
        fresh.nextSeq = nextSeq_;
        fresh.checkpointOffset = 0;
        fresh.checkpointSeq = 0;
        fresh.activeKeys = index_->size();
        (void)saveManifest(fresh);
    }

    if (!config_.readOnly) {
        cleanupOrphanTempFiles();
    }

    SKV_MLOGI_P(ModuleId::Storage, kTagStg,
              "Storage ready: keys=%lu logSize=%lu recovered=%lu skipped=%lu",
              static_cast<unsigned long>(index_->size()),
              static_cast<unsigned long>(logEndOffset_),
              static_cast<unsigned long>(stats_.recoveredRecords),
              static_cast<unsigned long>(stats_.skippedCorruptRecords));
    return ok();
}

// ---------------------------------------------------------------------------
// Manifest & Checkpoint I/O
// ---------------------------------------------------------------------------

std::error_code StorageEngine::loadManifest(format::ManifestData& out) noexcept {
    const char* candidates[2] = {"bin", "bak"};
    for (int i = 0; i < 2; ++i) {
        char path[kPathBufSize];
        makeManifestPath(candidates[i], path, sizeof(path));
        if (!fs_->exists(path)) {
            continue;
        }
        IFile* f = fs_->open(path, FileMode::Read);
        if (f == nullptr) {
            continue;
        }
        uint8_t buf[format::kManifestSize];
        const size_t n = f->read(buf, sizeof(buf));
        fs_->close(f);
        if (n != sizeof(buf)) {
            continue;
        }
        format::ManifestData m{};
        format::decodeManifest(buf, m);
        const Checksum expected = crc32(buf, format::kManifestSize - 4u);
        if (m.magic == format::kManifestMagic &&
            m.version == format::kFormatVersion &&
            m.crc == expected) {
            out = m;
            return ok();
        }
    }
    return make_error_code(ErrorCode::CheckpointInvalid);
}

std::error_code StorageEngine::saveManifest(const format::ManifestData& m) noexcept {
    char pathA[kPathBufSize];
    char pathB[kPathBufSize];
    makeManifestPath("tmp", pathA, sizeof(pathA));

    uint8_t buf[format::kManifestSize];
    format::encodeManifest(m, 0u, buf);
    const Checksum crc = crc32(buf, format::kManifestSize - 4u);
    format::writeLe32(buf + (format::kManifestSize - 4u), crc);

    IFile* f = fs_->open(pathA, FileMode::WriteTruncate);
    if (f == nullptr) {
        return make_error_code(ErrorCode::FileOpenFailed);
    }
    const size_t n = f->write(buf, sizeof(buf));
    const bool flushed = f->flush();
    fs_->close(f);
    if (n != sizeof(buf) || !flushed) {
        fs_->remove(pathA);
        return make_error_code(ErrorCode::FileWriteFailed);
    }

    // Preserve previous valid manifest as backup before switching (reusing 2 small path buffers).
    makeManifestPath("bin", pathA, sizeof(pathA));
    makeManifestPath("bak", pathB, sizeof(pathB));
    if (fs_->exists(pathA)) {
        if (fs_->exists(pathB)) {
            fs_->remove(pathB);
        }
        fs_->rename(pathA, pathB);
    }
    makeManifestPath("tmp", pathB, sizeof(pathB));
    if (!fs_->rename(pathB, pathA)) {
        return make_error_code(ErrorCode::FileRenameFailed);
    }
    return ok();
}

std::error_code StorageEngine::saveCheckpoint() noexcept {
    if (!initialized_) {
        return make_error_code(ErrorCode::NotInitialized);
    }
    if (config_.readOnly) {
        return make_error_code(ErrorCode::ReadOnly);
    }
    if (index_->stats().fallbackMode) {
        return make_error_code(ErrorCode::UnsupportedOperation);
    }

    const GenerationId newCkptGen = activeGen_;
    char tmpPath[kPathBufSize];
    char finalPath[kPathBufSize];
#if SKV_USE_PGM_FMT
    snprintf_P(tmpPath, sizeof(tmpPath), SKV_PSTR("%s/ckpt_%u.tmp"), dirPrefix(config_.baseDir), static_cast<unsigned>(newCkptGen));
#else
    std::snprintf(tmpPath, sizeof(tmpPath), "%s/ckpt_%u.tmp", dirPrefix(config_.baseDir), static_cast<unsigned>(newCkptGen));
#endif
    makeCheckpointPath(newCkptGen, finalPath, sizeof(finalPath));

    IFile* file = fs_->open(tmpPath, FileMode::WriteTruncate);
    if (file == nullptr) {
        return make_error_code(ErrorCode::FileOpenFailed);
    }

    format::CheckpointHeader hdr{};
    hdr.dataGen = activeGen_;
    hdr.dataOffset = logEndOffset_;
    hdr.lastSeq = (nextSeq_ > 0) ? (nextSeq_ - 1u) : 0u;
    hdr.entryCount = index_->size();

    uint8_t hdrBuf[format::kCheckpointHeaderSize];
    format::encodeCheckpointHeader(hdr, 0u, hdrBuf);
    const Checksum hdrCrc = crc32(hdrBuf, format::kCheckpointHeaderSize - 4u);
    format::writeLe32(hdrBuf + (format::kCheckpointHeaderSize - 4u), hdrCrc);

    Crc32 bodyCrc;
    bodyCrc.update(hdrBuf, sizeof(hdrBuf));
    if (file->write(hdrBuf, sizeof(hdrBuf)) != sizeof(hdrBuf)) {
        fs_->close(file);
        fs_->remove(tmpPath);
        return make_error_code(ErrorCode::FileWriteFailed);
    }

    struct WriteCtx {
        IFile* file;
        Crc32* crc;
        bool failed;
    } ctx{file, &bodyCrc, false};

    auto visitor = [](const IndexEntry& e, void* rawCtx) -> bool {
        auto* c = static_cast<WriteCtx*>(rawCtx);
        uint8_t eb[format::kCheckpointEntrySize];
        format::writeLe32(eb + 0, e.hash);
        format::writeLe32(eb + 4, e.offset);
        format::writeLe16(eb + 8, e.keyLen);
        format::writeU8(eb + 10, e.flags);
        format::writeU8(eb + 11, e.tag);
        if (c->file->write(eb, sizeof(eb)) != sizeof(eb)) {
            c->failed = true;
            return false;
        }
        c->crc->update(eb, sizeof(eb));
        return true;
    };

    index_->forEach(visitor, &ctx);
    if (ctx.failed) {
        fs_->close(file);
        fs_->remove(tmpPath);
        return make_error_code(ErrorCode::FileWriteFailed);
    }

    uint8_t trailer[format::kCheckpointTrailerSize];
    format::writeLe32(trailer, bodyCrc.finalize());
    if (file->write(trailer, sizeof(trailer)) != sizeof(trailer) || !file->flush()) {
        fs_->close(file);
        fs_->remove(tmpPath);
        return make_error_code(ErrorCode::FileWriteFailed);
    }
    fs_->close(file);

    if (fs_->exists(finalPath)) {
        fs_->remove(finalPath);
    }
    if (!fs_->rename(tmpPath, finalPath)) {
        return make_error_code(ErrorCode::FileRenameFailed);
    }

    checkpointGen_ = newCkptGen;
    checkpointOffset_ = logEndOffset_;
    checkpointSeq_ = hdr.lastSeq;
    writesSinceCheckpoint_ = 0;
    ++stats_.checkpoints;

    format::ManifestData m{};
    m.activeGen = activeGen_;
    m.checkpointGen = checkpointGen_;
    m.nextSeq = nextSeq_;
    m.checkpointOffset = checkpointOffset_;
    m.checkpointSeq = checkpointSeq_;
    m.activeKeys = index_->size();
    const std::error_code manEc = saveManifest(m);
    if (manEc) {
        return manEc;
    }

    SKV_MLOGD_P(ModuleId::Checkpoint, kTagCkp, "Saved checkpoint gen=%u entries=%lu offset=%lu",
              static_cast<unsigned>(newCkptGen),
              static_cast<unsigned long>(hdr.entryCount),
              static_cast<unsigned long>(checkpointOffset_));
    return ok();
}

std::error_code StorageEngine::loadCheckpoint(GenerationId gen, format::CheckpointHeader& outHeader) noexcept {
    char path[kPathBufSize];
    makeCheckpointPath(gen, path, sizeof(path));
    if (!fs_->exists(path)) {
        return make_error_code(ErrorCode::CheckpointInvalid);
    }
    IFile* file = fs_->open(path, FileMode::Read);
    if (file == nullptr) {
        return make_error_code(ErrorCode::FileOpenFailed);
    }
    const uint32_t fileSize = file->size();
    if (fileSize < format::kCheckpointHeaderSize + format::kCheckpointTrailerSize) {
        fs_->close(file);
        return make_error_code(ErrorCode::CheckpointInvalid);
    }

    uint8_t hdrBuf[format::kCheckpointHeaderSize];
    if (file->read(hdrBuf, sizeof(hdrBuf)) != sizeof(hdrBuf)) {
        fs_->close(file);
        return make_error_code(ErrorCode::FileReadFailed);
    }
    format::decodeCheckpointHeader(hdrBuf, outHeader);
    const Checksum expectedHdrCrc = crc32(hdrBuf, format::kCheckpointHeaderSize - 4u);
    if (outHeader.magic != format::kCheckpointMagic ||
        outHeader.version != format::kFormatVersion ||
        outHeader.headerCrc != expectedHdrCrc) {
        fs_->close(file);
        return make_error_code(ErrorCode::CheckpointInvalid);
    }

    const uint32_t expectedSize = format::kCheckpointHeaderSize +
                                  outHeader.entryCount * format::kCheckpointEntrySize +
                                  format::kCheckpointTrailerSize;
    if (fileSize != expectedSize) {
        fs_->close(file);
        return make_error_code(ErrorCode::CheckpointInvalid);
    }

    // Single-pass load: verify body CRC32 while inserting entries; roll back on mismatch.
    Crc32 bodyCrc;
    bodyCrc.update(hdrBuf, sizeof(hdrBuf));
    uint8_t eb[format::kCheckpointEntrySize];
    for (uint32_t i = 0; i < outHeader.entryCount; ++i) {
        if (file->read(eb, sizeof(eb)) != sizeof(eb)) {
            fs_->close(file);
            index_->clear();
            (void)index_->init(pool_, config_.maxActiveKeys, pool_->config().maxIndexPages);
            return make_error_code(ErrorCode::CheckpointInvalid);
        }
        bodyCrc.update(eb, sizeof(eb));
        IndexEntry e{};
        e.hash = format::readLe32(eb + 0);
        e.offset = format::readLe32(eb + 4);
        e.keyLen = format::readLe16(eb + 8);
        e.flags = format::readU8(eb + 10);
        e.tag = format::readU8(eb + 11);
        const auto idxEc = index_->insertRaw(e);
        if (idxEc) {
            SKV_MLOGW_P(ModuleId::Index, "SKV.IDX", "Index limit reached while loading checkpoint");
        }
    }
    uint8_t trailer[format::kCheckpointTrailerSize];
    if (file->read(trailer, sizeof(trailer)) != sizeof(trailer) ||
        format::readLe32(trailer) != bodyCrc.finalize()) {
        fs_->close(file);
        index_->clear();
        (void)index_->init(pool_, config_.maxActiveKeys, pool_->config().maxIndexPages);
        return make_error_code(ErrorCode::ChecksumMismatch);
    }

    fs_->close(file);
    return ok();
}

// ---------------------------------------------------------------------------
// Record validation & recovery
// ---------------------------------------------------------------------------

IFile* StorageEngine::openActiveForRead() noexcept {
    if (config_.keepLogHandleOpen && retainedReadHandle_ != nullptr) {
        return retainedReadHandle_;
    }
    char path[kPathBufSize];
    makeDataPath(activeGen_, path, sizeof(path));
    IFile* file = fs_->open(path, FileMode::Read);
    if (config_.keepLogHandleOpen && file != nullptr) {
        retainedReadHandle_ = file;
    }
    return file;
}

void StorageEngine::closeReadHandle(IFile* file) noexcept {
    if (file == nullptr) {
        return;
    }
    // Keep handle open when keepLogHandleOpen is enabled; writes/compact close it explicitly.
    if (config_.keepLogHandleOpen && file == retainedReadHandle_) {
        return;
    }
    fs_->close(file);
}

std::error_code StorageEngine::readRecordHeaderOnly(IFile* file, LogOffset offset,
                                                    format::RecordHeader& outHeader,
                                                    uint8_t outHdrBuf[format::kRecordHeaderSize],
                                                    LogOffset fileSize) noexcept {
    if (static_cast<uint64_t>(offset) + format::kRecordOverhead > fileSize) {
        return make_error_code(ErrorCode::IncompleteRecord);
    }
    if (!file->seek(offset, FileSeek::Set)) {
        return make_error_code(ErrorCode::FileSeekFailed);
    }
    if (file->read(outHdrBuf, format::kRecordHeaderSize) != format::kRecordHeaderSize) {
        return make_error_code(ErrorCode::FileReadFailed);
    }
    format::decodeRecordHeader(outHdrBuf, outHeader);
    if (outHeader.magic != format::kRecordMagic) {
        return make_error_code(ErrorCode::InvalidRecord);
    }
    if (outHeader.version != format::kFormatVersion) {
        return make_error_code(ErrorCode::UnsupportedFormatVersion);
    }
    if (outHeader.keyLen == 0 || outHeader.keyLen > config_.maxKeyLength) {
        return make_error_code(ErrorCode::InvalidRecord);
    }
    if (outHeader.valueLen > config_.maxValueSize) {
        return make_error_code(ErrorCode::InvalidRecord);
    }
    const uint64_t totalEnd = static_cast<uint64_t>(offset) + format::kRecordOverhead +
                              outHeader.keyLen + outHeader.valueLen;
    if (totalEnd > fileSize) {
        return make_error_code(ErrorCode::IncompleteRecord);
    }
    return ok();
}

std::error_code StorageEngine::feedKeyIntoCrc(IFile* file, KeyLength keyLen, Crc32& crc) noexcept {
    uint8_t scratch[64];
    KeyLength done = 0;
    while (done < keyLen) {
        const size_t rem = static_cast<size_t>(keyLen - done);
        const size_t chunk = (rem < sizeof(scratch)) ? rem : sizeof(scratch);
        if (file->read(scratch, chunk) != chunk) {
            return make_error_code(ErrorCode::FileReadFailed);
        }
        crc.update(scratch, chunk);
        done = static_cast<KeyLength>(done + chunk);
    }
    return ok();
}

std::error_code StorageEngine::verifyRecordTrailer(IFile* file, const Crc32& crc) noexcept {
    uint8_t trailer[format::kRecordTrailerSize];
    if (file->read(trailer, sizeof(trailer)) != sizeof(trailer)) {
        return make_error_code(ErrorCode::IncompleteRecord);
    }
    Checksum storedCrc = 0;
    uint32_t commit = 0;
    format::decodeRecordTrailer(trailer, storedCrc, commit);
    if (commit != format::kCommitMarker) {
        return make_error_code(ErrorCode::IncompleteRecord);
    }
    if (storedCrc != crc.finalize()) {
        return make_error_code(ErrorCode::ChecksumMismatch);
    }
    return ok();
}

std::error_code StorageEngine::readAndValidateRecordAt(IFile* file, LogOffset offset,
                                                       format::RecordHeader& outHeader,
                                                       bool verifyPayloadCrc,
                                                       LogOffset fileSize) noexcept {
    uint8_t hdrBuf[format::kRecordHeaderSize];
    const std::error_code hdrEc = readRecordHeaderOnly(file, offset, outHeader, hdrBuf, fileSize);
    if (hdrEc) {
        return hdrEc;
    }

    if (verifyPayloadCrc) {
        Crc32 crc;
        crc.update(hdrBuf, sizeof(hdrBuf));
        uint8_t scratch[64];
        uint32_t remain = static_cast<uint32_t>(outHeader.keyLen) + outHeader.valueLen;
        while (remain > 0) {
            const size_t chunk = (remain < sizeof(scratch)) ? remain : sizeof(scratch);
            if (file->read(scratch, chunk) != chunk) {
                return make_error_code(ErrorCode::FileReadFailed);
            }
            crc.update(scratch, chunk);
            remain -= static_cast<uint32_t>(chunk);
        }
        uint8_t trailer[format::kRecordTrailerSize];
        if (file->read(trailer, sizeof(trailer)) != sizeof(trailer)) {
            return make_error_code(ErrorCode::IncompleteRecord);
        }
        Checksum storedCrc = 0;
        uint32_t commit = 0;
        format::decodeRecordTrailer(trailer, storedCrc, commit);
        if (commit != format::kCommitMarker) {
            return make_error_code(ErrorCode::IncompleteRecord);
        }
        if (storedCrc != crc.finalize()) {
            return make_error_code(ErrorCode::ChecksumMismatch);
        }
    }
    return ok();
}

bool StorageEngine::compareKeyAt(IFile* file, LogOffset offset, KeyLength keyLen, const uint8_t* key) noexcept {
    if (!file->seek(offset + format::kRecordHeaderSize, FileSeek::Set)) {
        return false;
    }
    uint8_t scratch[64];
    KeyLength done = 0;
    while (done < keyLen) {
        const size_t remaining = static_cast<size_t>(keyLen - done);
        const size_t chunk = (remaining < sizeof(scratch)) ? remaining : sizeof(scratch);
        if (file->read(scratch, chunk) != chunk) {
            return false;
        }
        if (std::memcmp(scratch, key + done, chunk) != 0) {
            return false;
        }
        done = static_cast<KeyLength>(done + chunk);
    }
    return true;
}

bool StorageEngine::matchKeyOnDisk(const IndexEntry& entry, const uint8_t* key,
                                   KeyLength keyLen, void* userData) noexcept {
    auto* self = static_cast<StorageEngine*>(userData);
    if (self == nullptr || entry.keyLen != keyLen) {
        return false;
    }
    IFile* file = self->openActiveForRead();
    if (file == nullptr) {
        return false;
    }
    const bool matched = self->compareKeyAt(file, entry.offset, keyLen, key);
    self->closeReadHandle(file);
    return matched;
}

std::error_code StorageEngine::replayLogFrom(LogOffset startOffset, const char* dataPath) noexcept {
    IFile* file = fs_->open(dataPath, FileMode::Read);
    if (file == nullptr) {
        return make_error_code(ErrorCode::FileOpenFailed);
    }
    const LogOffset fileSize = file->size();
    LogOffset pos = startOffset;
    uint8_t keyBuf[64];
    uint8_t yieldCounter = 0;

    while (pos < fileSize) {
        if ((++yieldCounter & 0x07u) == 0u) {
            skvYield();
        }
        format::RecordHeader hdr{};
        const std::error_code ec = readAndValidateRecordAt(file, pos, hdr, true, fileSize);
        if (ec) {
            ++stats_.skippedCorruptRecords;
            SKV_MLOGW_P(ModuleId::Storage, kTagStg,
                      "Recovery stopped at offset=%lu (%s)",
                      static_cast<unsigned long>(pos), staticErrorMessage(ec));
            if (!config_.autoRecover) {
                fs_->close(file);
                return ec;
            }
            break;
        }

        if (hdr.seq >= nextSeq_) {
            nextSeq_ = hdr.seq + 1u;
        }

        // Read key bytes to perform collision-safe upsert/remove in index.
        const uint8_t* keyPtr = keyBuf;
        uint8_t* heapKey = nullptr;
        if (hdr.keyLen > sizeof(keyBuf)) {
            heapKey = static_cast<uint8_t*>(pool_->allocate(hdr.keyLen, MemoryTag::General));
            keyPtr = heapKey;
        }
        if (keyPtr != nullptr && file->seek(pos + format::kRecordHeaderSize, FileSeek::Set) &&
            file->read(const_cast<uint8_t*>(keyPtr), hdr.keyLen) == hdr.keyLen) {
            const uint8_t tag = keyTag8(keyPtr, hdr.keyLen);
            if (hdr.isTombstone()) {
                index_->remove(hdr.keyHash, keyPtr, hdr.keyLen, tag,
                               &StorageEngine::matchKeyOnDisk, this, nullptr);
                stats_.deadBytesEstimate += static_cast<uint32_t>(format::kRecordOverhead + hdr.keyLen);
            } else {
                IndexEntry e{};
                e.hash = hdr.keyHash;
                e.offset = pos;
                e.keyLen = hdr.keyLen;
                e.flags = IndexEntry::kOccupied;
                e.tag = tag;
                bool wasUpdate = false;
                const auto idxEc = index_->upsert(e, keyPtr, &StorageEngine::matchKeyOnDisk, this,
                                                  nullptr, &wasUpdate);
                if (wasUpdate) {
                    stats_.deadBytesEstimate += static_cast<uint32_t>(format::kRecordOverhead + hdr.keyLen + hdr.valueLen);
                }
                if (idxEc) {
                    SKV_MLOGW_P(ModuleId::Index, "SKV.IDX", "Entering fallback mode during recovery (%s)",
                              staticErrorMessage(idxEc));
                }
            }
        }
        if (heapKey != nullptr) {
            pool_->deallocate(heapKey, hdr.keyLen, MemoryTag::General);
        }

        ++stats_.recoveredRecords;
        pos += static_cast<LogOffset>(format::kRecordOverhead + hdr.keyLen + hdr.valueLen);
    }

    logEndOffset_ = pos;
    fs_->close(file);
    return ok();
}

// ---------------------------------------------------------------------------
// Core Read / Write / Delete
// ---------------------------------------------------------------------------

std::error_code StorageEngine::appendRecordHeaderAndVerify(
    const uint8_t* key, KeyLength keyLen,
    ValueLength valueLen, TypeId typeId, FormatVersion typeVersion,
    uint8_t flags, KeyHash keyHash, uint8_t tag,
    IFile* writeFile, LogOffset recordOffset, SequenceNumber seq,
    const uint8_t* rawValue, void (*streamFn)(const void*, IWriter&, std::error_code&),
    const void* streamCtx) noexcept {
    format::RecordHeader hdr{};
    hdr.magic = format::kRecordMagic;
    hdr.version = format::kFormatVersion;
    hdr.flags = flags;
    hdr.typeId = typeId;
    hdr.typeVersion = typeVersion;
    hdr.keyLen = keyLen;
    hdr.valueLen = valueLen;
    hdr.seq = seq;
    hdr.keyHash = keyHash;

    uint8_t hdrBuf[format::kRecordHeaderSize];
    format::encodeRecordHeader(hdr, hdrBuf);

    Crc32 crc;
    FileCrcWriter writer(writeFile, &crc);
    std::error_code ec = writer.write(hdrBuf, sizeof(hdrBuf));
    if (!ec) {
        ec = writer.write(key, keyLen);
    }
    if (!ec && valueLen > 0) {
        if (streamFn != nullptr) {
            streamFn(streamCtx, writer, ec);
        } else if (rawValue != nullptr) {
            ec = writer.write(rawValue, valueLen);
        } else {
            ec = make_error_code(ErrorCode::InvalidArgument);
        }
    }
    if (ec) {
        return ec;
    }
    if (writer.bytesWritten() != format::kRecordHeaderSize + keyLen + valueLen) {
        return make_error_code(ErrorCode::SerializationFailed);
    }

    uint8_t trailer[format::kRecordTrailerSize];
    format::encodeRecordTrailer(crc.finalize(), trailer);
    if (writeFile->write(trailer, sizeof(trailer)) != sizeof(trailer)) {
        return make_error_code(ErrorCode::FileWriteFailed);
    }
    if (config_.flushOnWrite && !writeFile->flush()) {
        return make_error_code(ErrorCode::FileFlushFailed);
    }

    nextSeq_ = seq + 1u;
    logEndOffset_ = recordOffset + static_cast<LogOffset>(format::kRecordOverhead + keyLen + valueLen);
    stats_.activeLogSize = logEndOffset_;
    stats_.nextSequence = nextSeq_;

    if ((flags & format::kFlagTombstone) != 0) {
        LogOffset removedOff = 0;
        if (index_->remove(keyHash, key, keyLen, tag, &StorageEngine::matchKeyOnDisk, this, &removedOff)) {
            stats_.deadBytesEstimate += static_cast<uint32_t>(format::kRecordOverhead + keyLen);
        }
        ++stats_.removeCount;
    } else {
        IndexEntry entry{};
        entry.hash = keyHash;
        entry.offset = recordOffset;
        entry.keyLen = keyLen;
        entry.flags = IndexEntry::kOccupied;
        entry.tag = tag;
        bool wasUpdate = false;
        const auto idxEc = index_->upsert(entry, key, &StorageEngine::matchKeyOnDisk, this,
                                          nullptr, &wasUpdate);
        if (wasUpdate) {
            stats_.deadBytesEstimate += static_cast<uint32_t>(format::kRecordOverhead + keyLen + valueLen);
        }
        if (idxEc) {
            SKV_MLOGW_P(ModuleId::Index, "SKV.IDX", "Index full; key persisted using fallback mode");
        }
        ++stats_.putCount;
    }

    ++writesSinceCheckpoint_;
    return ok();
}

bool StorageEngine::needsMaintenance() const noexcept {
    if (!initialized_ || config_.readOnly || compacting_) {
        return false;
    }
    const bool ckptDue = (config_.checkpointInterval > 0 &&
                          writesSinceCheckpoint_ >= config_.checkpointInterval &&
                          !index_->stats().fallbackMode);
    return ckptDue || shouldAutoCompact();
}

std::error_code StorageEngine::tick() noexcept {
    if (!initialized_) {
        return make_error_code(ErrorCode::NotInitialized);
    }
    if (config_.readOnly || compacting_) {
        return ok();
    }
    // Run at most ONE maintenance operation per tick() call to keep loop() latency bounded.
    if (shouldAutoCompact()) {
        return compact();
    }
    if (config_.checkpointInterval > 0 &&
        writesSinceCheckpoint_ >= config_.checkpointInterval &&
        !index_->stats().fallbackMode) {
        return saveCheckpoint();
    }
    return ok();
}

void StorageEngine::runPostWriteMaintenance() noexcept {
    if (compacting_ || config_.readOnly || config_.deferredMaintenance) {
        return;
    }
    if (config_.checkpointInterval > 0 &&
        writesSinceCheckpoint_ >= config_.checkpointInterval &&
        !index_->stats().fallbackMode) {
        (void)saveCheckpoint();
    }
    if (shouldAutoCompact()) {
        (void)compact();
    }
}

bool StorageEngine::isStoredValueIdentical(KeyHash keyHash, const uint8_t* key, KeyLength keyLen, uint8_t tag,
                                           const uint8_t* value, ValueLength valueLen,
                                           TypeId typeId, FormatVersion typeVersion) noexcept {
    if (index_->size() == 0) {
        return false;
    }
    IFile* file = openActiveForRead();
    if (file == nullptr) {
        return false;
    }
    IndexEntry entry{};
    MatchFileCtx mctx{this, file};
    if (!index_->find(keyHash, key, keyLen, tag, &StorageEngine::matchKeyWithOpenFile, &mctx, entry)) {
        closeReadHandle(file);
        return false;
    }
    format::RecordHeader hdr{};
    uint8_t hdrBuf[format::kRecordHeaderSize];
    const LogOffset fileSize = file->size();
    if (readRecordHeaderOnly(file, entry.offset, hdr, hdrBuf, fileSize) ||
        hdr.isExternalBlob() || hdr.isCompressed() ||
        hdr.typeId != typeId || hdr.typeVersion != typeVersion || hdr.valueLen != valueLen) {
        closeReadHandle(file);
        return false;
    }
    if (valueLen == 0) {
        closeReadHandle(file);
        return true;
    }
    if (value == nullptr ||
        !file->seek(entry.offset + format::kRecordHeaderSize + hdr.keyLen, FileSeek::Set)) {
        closeReadHandle(file);
        return false;
    }
    uint8_t scratch[64];
    ValueLength done = 0;
    while (done < valueLen) {
        const size_t remaining = static_cast<size_t>(valueLen - done);
        const size_t chunk = (remaining < sizeof(scratch)) ? remaining : sizeof(scratch);
        if (file->read(scratch, chunk) != chunk || std::memcmp(scratch, value + done, chunk) != 0) {
            closeReadHandle(file);
            return false;
        }
        done += static_cast<ValueLength>(chunk);
    }
    closeReadHandle(file);
    return true;
}

std::error_code StorageEngine::putRaw(const uint8_t* key, KeyLength keyLen,
                                      const uint8_t* value, ValueLength valueLen,
                                      TypeId typeId, FormatVersion typeVersion,
                                      KeyHash keyHash, uint8_t tag,
                                      bool skipDuplicateCheck) noexcept {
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
    if (valueLen > config_.maxValueSize) {
        return make_error_code(ErrorCode::ValueTooLarge);
    }

    if (!skipDuplicateCheck && config_.skipUnchangedWrites &&
        isStoredValueIdentical(keyHash, key, keyLen, tag, value, valueLen, typeId, typeVersion)) {
        ++stats_.skippedDuplicateWrites;
        return ok();
    }

    // Track previous external blob so it can be deleted ONLY after new record commits.
    uint32_t oldBlobId = 0u;
    (void)readExistingBlobId(keyHash, key, keyLen, tag, oldBlobId);

    // Path 1: Large value offloaded transparently to external blob_<id>.bin file.
    if (config_.externalBlobThreshold > 0u && valueLen >= config_.externalBlobThreshold) {
        const SequenceNumber seq = nextSeq_;
        format::ExternalBlobDesc desc{};
        uint8_t flags = format::kFlagExternalBlob;
        const std::error_code bEc = writeExternalBlob(seq, value, valueLen,
                                                      config_.enableCompression, desc, flags);
        if (bEc) {
            return bEc;
        }
        uint8_t descBuf[format::kExternalBlobDescSize];
        format::encodeExternalBlobDesc(desc, descBuf);

        const size_t recordSize = format::kRecordOverhead + keyLen + sizeof(descBuf);
        if (logEndOffset_ + recordSize > config_.maxLogSize) {
            if (config_.autoCompaction && !compacting_) {
                (void)compact();
            }
            if (logEndOffset_ + recordSize > config_.maxLogSize) {
                deleteBlobIfPresent(desc.blobId);
                return make_error_code(ErrorCode::LogFull);
            }
        }

        closeRetainedHandles();
        char path[kPathBufSize];
        makeDataPath(activeGen_, path, sizeof(path));
        IFile* file = fs_->open(path, FileMode::Append);
        if (file == nullptr) {
            deleteBlobIfPresent(desc.blobId);
            return make_error_code(ErrorCode::FileOpenFailed);
        }
        const LogOffset recordOffset = file->size();
        const std::error_code ec = appendRecordHeaderAndVerify(
            key, keyLen, static_cast<ValueLength>(sizeof(descBuf)),
            typeId, typeVersion, flags, keyHash, tag, file, recordOffset, seq,
            descBuf, nullptr, nullptr);
        fs_->close(file);
        if (ec) {
            deleteBlobIfPresent(desc.blobId);
            return ec;
        }
        if (oldBlobId != 0u && oldBlobId != desc.blobId) {
            deleteBlobIfPresent(oldBlobId);
        }
        runPostWriteMaintenance();
        return ok();
    }

    // Path 2: Inline record with optional zero-RAM PackBits RLE compression.
    uint8_t* cmpBuf = nullptr;
    const uint8_t* payloadPtr = value;
    ValueLength payloadLen = valueLen;
    uint8_t flags = 0u;
    if (config_.enableCompression && valueLen >= config_.compressMinSize && value != nullptr) {
        cmpBuf = new (std::nothrow) uint8_t[valueLen];
        if (cmpBuf != nullptr) {
            size_t cmpLen = 0;
            if (compression::compressRle(value, valueLen, cmpBuf, valueLen, cmpLen)) {
                payloadPtr = cmpBuf;
                payloadLen = static_cast<ValueLength>(cmpLen);
                flags = format::kFlagCompressed;
                ++stats_.compressedWrites;
                stats_.compressionBytesSaved += (valueLen - payloadLen);
            } else {
                delete[] cmpBuf;
                cmpBuf = nullptr;
            }
        }
    }

    const size_t recordSize = format::kRecordOverhead + keyLen + payloadLen;
    if (logEndOffset_ + recordSize > config_.maxLogSize) {
        if (config_.autoCompaction && !compacting_) {
            (void)compact();
        }
        if (logEndOffset_ + recordSize > config_.maxLogSize) {
            delete[] cmpBuf;
            return make_error_code(ErrorCode::LogFull);
        }
    }

    closeRetainedHandles();
    char path[kPathBufSize];
    makeDataPath(activeGen_, path, sizeof(path));
    IFile* file = fs_->open(path, FileMode::Append);
    if (file == nullptr) {
        delete[] cmpBuf;
        return make_error_code(ErrorCode::FileOpenFailed);
    }
    const LogOffset recordOffset = file->size();
    const SequenceNumber seq = nextSeq_;

    const std::error_code ec = appendRecordHeaderAndVerify(
        key, keyLen, payloadLen, typeId, typeVersion, flags,
        keyHash, tag, file, recordOffset, seq, payloadPtr, nullptr, nullptr);
    fs_->close(file);
    delete[] cmpBuf;
    if (!ec) {
        if (oldBlobId != 0u) {
            deleteBlobIfPresent(oldBlobId);
        }
        runPostWriteMaintenance();
    }
    return ec;
}

std::error_code StorageEngine::putBatchRaw(const BatchWriteItem* items, size_t count,
                                           size_t* outCompleted) noexcept {
    if (outCompleted != nullptr) {
        *outCompleted = 0;
    }
    if (!initialized_) {
        return make_error_code(ErrorCode::NotInitialized);
    }
    if (config_.readOnly) {
        return make_error_code(ErrorCode::ReadOnly);
    }
    if (items == nullptr && count > 0) {
        return make_error_code(ErrorCode::InvalidArgument);
    }
    if (count == 0) {
        return ok();
    }

    // Open ONE append handle for the whole batch and flush ONCE at the end.
    const bool savedFlush = config_.flushOnWrite;
    config_.flushOnWrite = false;

    char path[kPathBufSize];
    makeDataPath(activeGen_, path, sizeof(path));
    IFile* file = nullptr;
    LogOffset cursor = 0;
    bool wroteAny = false;
    std::error_code finalEc = ok();

    for (size_t i = 0; i < count; ++i) {
        const BatchWriteItem& item = items[i];
        if (item.key == nullptr || item.key[0] == '\0') {
            finalEc = make_error_code(ErrorCode::InvalidKey);
            break;
        }
        const size_t keyLenSz = std::strlen(item.key);
        if (keyLenSz > config_.maxKeyLength) {
            finalEc = make_error_code(ErrorCode::KeyTooLong);
            break;
        }
        if (item.value.size > config_.maxValueSize) {
            finalEc = make_error_code(ErrorCode::ValueTooLarge);
            break;
        }
        if (item.value.size > 0 && item.value.data == nullptr) {
            finalEc = make_error_code(ErrorCode::InvalidArgument);
            break;
        }

        const auto keyLen = static_cast<KeyLength>(keyLenSz);
        const auto valLen = static_cast<ValueLength>(item.value.size);
        const auto* keyBytes = reinterpret_cast<const uint8_t*>(item.key);
        const KeyHash keyHash = xxhash32(keyBytes, keyLen);
        const uint8_t tag = keyTag8(keyBytes, keyLen);

        // Pre-check unchanged value BEFORE opening append handle (safe across all LittleFS builds).
        if (file == nullptr && config_.skipUnchangedWrites &&
            isStoredValueIdentical(keyHash, keyBytes, keyLen, tag, item.value.data, valLen,
                                   item.typeId, item.typeVersion)) {
            ++stats_.skippedDuplicateWrites;
            if (outCompleted != nullptr) *outCompleted = i + 1u;
            continue;
        }

        const size_t recordSize = format::kRecordOverhead + keyLen + valLen;
        if (logEndOffset_ + recordSize > config_.maxLogSize) {
            if (file != nullptr) {
                file->flush();
                fs_->close(file);
                file = nullptr;
            }
            if (config_.autoCompaction && !compacting_) {
                (void)compact();
                makeDataPath(activeGen_, path, sizeof(path));
            }
            if (logEndOffset_ + recordSize > config_.maxLogSize) {
                finalEc = make_error_code(ErrorCode::LogFull);
                break;
            }
        }

        if (file == nullptr) {
            closeRetainedHandles();
            file = fs_->open(path, FileMode::Append);
            if (file == nullptr) {
                finalEc = make_error_code(ErrorCode::FileOpenFailed);
                break;
            }
            cursor = file->size();
        }

        const SequenceNumber seq = nextSeq_;
        finalEc = appendRecordHeaderAndVerify(
            keyBytes, keyLen, valLen, item.typeId, item.typeVersion, 0u,
            keyHash, tag, file, cursor, seq, item.value.data, nullptr, nullptr);
        if (finalEc) {
            break;
        }
        cursor = logEndOffset_;
        wroteAny = true;
        if (outCompleted != nullptr) {
            *outCompleted = i + 1u;
        }
    }

    if (file != nullptr) {
        if (savedFlush && wroteAny && !file->flush() && !finalEc) {
            finalEc = make_error_code(ErrorCode::FileFlushFailed);
        }
        fs_->close(file);
    }

    config_.flushOnWrite = savedFlush;
    if (wroteAny && !finalEc) {
        runPostWriteMaintenance();
    }
    return finalEc;
}

bool StorageEngine::fallbackFind(KeyHash keyHash, const uint8_t* key, KeyLength keyLen,
                                 IndexEntry& outEntry, format::RecordHeader& outHeader) noexcept {
    index_->recordFallbackLookup();
    IFile* file = openActiveForRead();
    if (file == nullptr) {
        return false;
    }
    const LogOffset fileSize = file->size();
    LogOffset pos = 0;
    bool found = false;

    while (pos < fileSize) {
        format::RecordHeader hdr{};
        if (readAndValidateRecordAt(file, pos, hdr, false, fileSize)) {
            break;
        }
        if (hdr.keyHash == keyHash && hdr.keyLen == keyLen && compareKeyAt(file, pos, keyLen, key)) {
            if (hdr.isTombstone()) {
                found = false;
            } else {
                outEntry.hash = hdr.keyHash;
                outEntry.offset = pos;
                outEntry.keyLen = hdr.keyLen;
                outEntry.flags = IndexEntry::kOccupied;
                outEntry.tag = keyTag8(key, keyLen);
                outHeader = hdr;
                found = true;
            }
        }
        pos += static_cast<LogOffset>(format::kRecordOverhead + hdr.keyLen + hdr.valueLen);
    }

    closeReadHandle(file);
    return found;
}

std::error_code StorageEngine::getRaw(KeyHash keyHash, const uint8_t* key, KeyLength keyLen, uint8_t tag,
                                      uint8_t* outBuffer, size_t outCapacity,
                                      ValueLength& outLen, TypeId& outType, FormatVersion& outVer) noexcept {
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

    // Single-pass header + transparent external-blob / RLE-decompression handling.
    uint8_t hdrBuf[format::kRecordHeaderSize];
    const LogOffset fileSize = file->size();
    const std::error_code hdrEc = readRecordHeaderOnly(file, entry.offset, hdr, hdrBuf, fileSize);
    if (hdrEc) {
        closeReadHandle(file);
        return hdrEc;
    }

    outType = hdr.typeId;
    outVer = hdr.typeVersion;

    // External blob path: read 16 B descriptor, verify log CRC, then load blob file.
    if (hdr.isExternalBlob()) {
        if (hdr.valueLen != format::kExternalBlobDescSize) {
            closeReadHandle(file);
            return make_error_code(ErrorCode::InvalidRecord);
        }
        Crc32 crc;
        crc.update(hdrBuf, sizeof(hdrBuf));
        const std::error_code keyCrcEc = feedKeyIntoCrc(file, hdr.keyLen, crc);
        if (keyCrcEc) {
            closeReadHandle(file);
            return keyCrcEc;
        }
        uint8_t descBuf[format::kExternalBlobDescSize];
        if (file->read(descBuf, sizeof(descBuf)) != sizeof(descBuf)) {
            closeReadHandle(file);
            return make_error_code(ErrorCode::FileReadFailed);
        }
        crc.update(descBuf, sizeof(descBuf));
        const std::error_code trEc = verifyRecordTrailer(file, crc);
        closeReadHandle(file);
        if (trEc) {
            return trEc;
        }
        format::ExternalBlobDesc desc{};
        format::decodeExternalBlobDesc(descBuf, desc);
        outLen = desc.rawSize;
        if (outBuffer == nullptr || outCapacity < desc.rawSize) {
            return make_error_code(ErrorCode::BufferTooSmall);
        }
        const std::error_code bEc = readExternalBlob(desc, hdr.isCompressed(), outBuffer, outCapacity);
        if (!bEc) {
            ++stats_.getCount;
        }
        return bEc;
    }

    // Inline RLE-compressed path.
    if (hdr.isCompressed()) {
        uint8_t* cmpBuf = new (std::nothrow) uint8_t[hdr.valueLen > 0 ? hdr.valueLen : 1u];
        if (cmpBuf == nullptr) {
            closeReadHandle(file);
            return make_error_code(ErrorCode::OutOfMemory);
        }
        Crc32 crc;
        crc.update(hdrBuf, sizeof(hdrBuf));
        const std::error_code keyCrcEc = feedKeyIntoCrc(file, hdr.keyLen, crc);
        if (keyCrcEc) {
            delete[] cmpBuf;
            closeReadHandle(file);
            return keyCrcEc;
        }
        if (hdr.valueLen > 0 && file->read(cmpBuf, hdr.valueLen) != hdr.valueLen) {
            delete[] cmpBuf;
            closeReadHandle(file);
            return make_error_code(ErrorCode::FileReadFailed);
        }
        crc.update(cmpBuf, hdr.valueLen);
        const std::error_code trEc = verifyRecordTrailer(file, crc);
        closeReadHandle(file);
        if (trEc) {
            delete[] cmpBuf;
            return trEc;
        }
        uint32_t rawLen = 0;
        if (!compression::peekRawSize(cmpBuf, hdr.valueLen, rawLen)) {
            delete[] cmpBuf;
            return make_error_code(ErrorCode::DeserializationFailed);
        }
        outLen = rawLen;
        if (outBuffer == nullptr || outCapacity < rawLen) {
            delete[] cmpBuf;
            return make_error_code(ErrorCode::BufferTooSmall);
        }
        size_t decoded = 0;
        const bool okDec = compression::decompressRle(cmpBuf, hdr.valueLen, outBuffer, outCapacity, decoded);
        delete[] cmpBuf;
        if (!okDec || decoded != rawLen) {
            return make_error_code(ErrorCode::DeserializationFailed);
        }
        ++stats_.getCount;
        return ok();
    }

    // Standard raw inline fast path.
    outLen = hdr.valueLen;
    if (outBuffer == nullptr || outCapacity < hdr.valueLen) {
        closeReadHandle(file);
        return make_error_code(ErrorCode::BufferTooSmall);
    }

    Crc32 crc;
    crc.update(hdrBuf, sizeof(hdrBuf));
    const std::error_code keyCrcEc = feedKeyIntoCrc(file, hdr.keyLen, crc);
    if (keyCrcEc) {
        closeReadHandle(file);
        return keyCrcEc;
    }

    if (hdr.valueLen > 0) {
        if (file->read(outBuffer, hdr.valueLen) != hdr.valueLen) {
            closeReadHandle(file);
            return make_error_code(ErrorCode::FileReadFailed);
        }
        crc.update(outBuffer, hdr.valueLen);
    }

    const std::error_code trEc = verifyRecordTrailer(file, crc);
    closeReadHandle(file);
    if (trEc) {
        return trEc;
    }
    ++stats_.getCount;
    return ok();
}

std::error_code StorageEngine::getMeta(KeyHash keyHash, const uint8_t* key, KeyLength keyLen, uint8_t tag,
                                       ValueLength& outLen, TypeId& outType, FormatVersion& outVer) noexcept {
    if (!initialized_) {
        return make_error_code(ErrorCode::NotInitialized);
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
    uint8_t hdrBuf[format::kRecordHeaderSize];
    const std::error_code hdrEc = readRecordHeaderOnly(file, entry.offset, hdr, hdrBuf, file->size());
    if (hdrEc) {
        closeReadHandle(file);
        return hdrEc;
    }
    if (hdr.isExternalBlob() && hdr.valueLen == format::kExternalBlobDescSize &&
        file->seek(entry.offset + format::kRecordHeaderSize + hdr.keyLen, FileSeek::Set)) {
        uint8_t descBuf[format::kExternalBlobDescSize];
        if (file->read(descBuf, sizeof(descBuf)) == sizeof(descBuf)) {
            format::ExternalBlobDesc desc{};
            format::decodeExternalBlobDesc(descBuf, desc);
            outLen = desc.rawSize;
        } else {
            outLen = 0;
        }
    } else if (hdr.isCompressed() && hdr.valueLen >= compression::kHeaderSize &&
               file->seek(entry.offset + format::kRecordHeaderSize + hdr.keyLen, FileSeek::Set)) {
        uint8_t rawLenBuf[compression::kHeaderSize];
        if (file->read(rawLenBuf, sizeof(rawLenBuf)) == sizeof(rawLenBuf)) {
            outLen = format::readLe32(rawLenBuf);
        } else {
            outLen = hdr.valueLen;
        }
    } else {
        outLen = hdr.valueLen;
    }
    closeReadHandle(file);
    outType = hdr.typeId;
    outVer = hdr.typeVersion;
    return ok();
}

bool StorageEngine::exists(KeyHash keyHash, const uint8_t* key, KeyLength keyLen, uint8_t tag) noexcept {
    if (!initialized_ || key == nullptr || keyLen == 0) {
        return false;
    }
    IndexEntry entry{};
    if (index_->find(keyHash, key, keyLen, tag, &StorageEngine::matchKeyOnDisk, this, entry)) {
        return true;
    }
    if (index_->stats().fallbackMode) {
        format::RecordHeader hdr{};
        return fallbackFind(keyHash, key, keyLen, entry, hdr);
    }
    return false;
}

std::error_code StorageEngine::remove(KeyHash keyHash, const uint8_t* key, KeyLength keyLen, uint8_t tag) noexcept {
    if (!initialized_) {
        return make_error_code(ErrorCode::NotInitialized);
    }
    if (config_.readOnly) {
        return make_error_code(ErrorCode::ReadOnly);
    }
    if (!exists(keyHash, key, keyLen, tag)) {
        return make_error_code(ErrorCode::KeyNotFound);
    }

    uint32_t oldBlobId = 0u;
    (void)readExistingBlobId(keyHash, key, keyLen, tag, oldBlobId);

    closeRetainedHandles();
    char path[kPathBufSize];
    makeDataPath(activeGen_, path, sizeof(path));
    IFile* file = fs_->open(path, FileMode::Append);
    if (file == nullptr) {
        return make_error_code(ErrorCode::FileOpenFailed);
    }
    const LogOffset recordOffset = file->size();
    const SequenceNumber seq = nextSeq_;

    const std::error_code ec = appendRecordHeaderAndVerify(
        key, keyLen, 0u, TypeIds::kUnknown, 0u, format::kFlagTombstone,
        keyHash, tag, file, recordOffset, seq, nullptr, nullptr, nullptr);
    fs_->close(file);
    if (!ec) {
        if (oldBlobId != 0u) {
            deleteBlobIfPresent(oldBlobId);
        }
        runPostWriteMaintenance();
    }
    return ec;
}

std::error_code StorageEngine::sync() noexcept {
    if (!initialized_) {
        return make_error_code(ErrorCode::NotInitialized);
    }
    if (config_.readOnly) {
        return ok();
    }
    if (retainedAppendHandle_ != nullptr) {
        return retainedAppendHandle_->flush() ? ok() : make_error_code(ErrorCode::FileFlushFailed);
    }
    return ok();
}

// ---------------------------------------------------------------------------
// Safe two-generation compaction
// ---------------------------------------------------------------------------

bool StorageEngine::shouldAutoCompact() const noexcept {
    if (!config_.autoCompaction || logEndOffset_ < config_.minCompactionLogSize) {
        return false;
    }
    const uint32_t deadPct = (logEndOffset_ > 0)
        ? static_cast<uint32_t>((static_cast<uint64_t>(stats_.deadBytesEstimate) * 100u) / logEndOffset_)
        : 0u;
    return deadPct >= static_cast<uint32_t>(config_.compactionDeadPercent);
}

bool StorageEngine::copyRecordBytes(IFile* src, LogOffset offset, uint32_t totalLen, IFile* dst) noexcept {
    if (!src->seek(offset, FileSeek::Set)) {
        return false;
    }
#if defined(SKV_TARGET_ESP32)
    uint8_t buf[256];
#else
    uint8_t buf[128];
#endif
    uint32_t remain = totalLen;
    while (remain > 0) {
        const size_t chunk = (remain < sizeof(buf)) ? remain : sizeof(buf);
        if (src->read(buf, chunk) != chunk || dst->write(buf, chunk) != chunk) {
            return false;
        }
        remain -= static_cast<uint32_t>(chunk);
    }
    return true;
}

std::error_code StorageEngine::compactFallback() noexcept {
    // Streaming two-pass log-to-log compaction requiring ZERO RAM index entries.
    compacting_ = true;
    closeRetainedHandles();
    const uint32_t startMs = platformMillis();
    const GenerationId oldGen = activeGen_;
    const GenerationId newGen = static_cast<GenerationId>(oldGen + 1u);

    char oldPath[kPathBufSize];
    char newPath[kPathBufSize];
    makeDataPath(oldGen, oldPath, sizeof(oldPath));
    makeDataPath(newGen, newPath, sizeof(newPath));

    IFile* src = fs_->open(oldPath, FileMode::Read);
    if (src == nullptr) {
        compacting_ = false;
        return make_error_code(ErrorCode::FileOpenFailed);
    }
    IFile* dst = fs_->open(newPath, FileMode::WriteTruncate);
    if (dst == nullptr) {
        fs_->close(src);
        compacting_ = false;
        return make_error_code(ErrorCode::FileOpenFailed);
    }

    const LogOffset srcSize = src->size();
    LogOffset pos = 0;
    bool failed = false;
    uint8_t keyBuf[128];

    while (pos < srcSize) {
        format::RecordHeader hdr{};
        if (readAndValidateRecordAt(src, pos, hdr, true, srcSize)) {
            break; // Stop at trailing corrupt/incomplete bytes.
        }
        const uint32_t totalLen = static_cast<uint32_t>(format::kRecordOverhead + hdr.keyLen + hdr.valueLen);
        const LogOffset nextPos = pos + totalLen;

        if (!hdr.isTombstone()) {
            // Read key (bounded stack buffer; skip oversized keys safely via heap if needed).
            uint8_t* keyPtr = keyBuf;
            uint8_t* heapKey = nullptr;
            if (hdr.keyLen > sizeof(keyBuf)) {
                heapKey = static_cast<uint8_t*>(pool_->allocate(hdr.keyLen, MemoryTag::General));
                keyPtr = heapKey;
            }
            if (keyPtr == nullptr ||
                !src->seek(pos + format::kRecordHeaderSize, FileSeek::Set) ||
                src->read(keyPtr, hdr.keyLen) != hdr.keyLen) {
                if (heapKey != nullptr) pool_->deallocate(heapKey, hdr.keyLen, MemoryTag::General);
                failed = true;
                break;
            }

            // Check if any LATER record supersedes this key (newer value or tombstone).
            bool superseded = false;
            LogOffset scanPos = nextPos;
            while (scanPos < srcSize) {
                format::RecordHeader scanHdr{};
                if (readAndValidateRecordAt(src, scanPos, scanHdr, false, srcSize)) {
                    break;
                }
                if (scanHdr.keyHash == hdr.keyHash &&
                    scanHdr.keyLen == hdr.keyLen &&
                    compareKeyAt(src, scanPos, hdr.keyLen, keyPtr)) {
                    superseded = true;
                    break;
                }
                scanPos += static_cast<LogOffset>(format::kRecordOverhead + scanHdr.keyLen + scanHdr.valueLen);
            }

            if (heapKey != nullptr) {
                pool_->deallocate(heapKey, hdr.keyLen, MemoryTag::General);
            }

            if (!superseded && !copyRecordBytes(src, pos, totalLen, dst)) {
                failed = true;
                break;
            }
        }
        pos = nextPos;
    }

    const bool flushed = dst->flush();
    fs_->close(src);
    fs_->close(dst);

    if (failed || !flushed) {
        fs_->remove(newPath);
        compacting_ = false;
        return make_error_code(ErrorCode::CompactionFailed);
    }

    activeGen_ = newGen;
    index_->clear();
    const std::error_code idxEc = index_->init(pool_, config_.maxActiveKeys, pool_->config().maxIndexPages);
    if (idxEc) {
        activeGen_ = oldGen;
        fs_->remove(newPath);
        compacting_ = false;
        return idxEc;
    }
    const std::error_code repEc = replayLogFrom(0u, newPath);
    if (repEc) {
        activeGen_ = oldGen;
        index_->clear();
        (void)index_->init(pool_, config_.maxActiveKeys, pool_->config().maxIndexPages);
        (void)replayLogFrom(0u, oldPath);
        fs_->remove(newPath);
        compacting_ = false;
        return make_error_code(ErrorCode::CompactionFailed);
    }

    stats_.deadBytesEstimate = 0;
    stats_.activeGeneration = activeGen_;
    stats_.activeLogSize = logEndOffset_;
    ++stats_.compactions;
    stats_.lastCompactionMs = platformMillis() - startMs;

    format::ManifestData m{};
    m.activeGen = activeGen_;
    m.checkpointGen = checkpointGen_;
    m.nextSeq = nextSeq_;
    m.checkpointOffset = 0;
    m.checkpointSeq = 0;
    m.activeKeys = index_->size();
    (void)saveManifest(m);

    if (fs_->exists(oldPath)) fs_->remove(oldPath);
    makeCheckpointPath(oldGen, oldPath, sizeof(oldPath));
    if (fs_->exists(oldPath)) fs_->remove(oldPath);

    compacting_ = false;
    SKV_MLOGI_P(ModuleId::Compaction, kTagCmp,
              "Fallback compaction done: gen %u->%u size=%lu time=%lums",
              static_cast<unsigned>(oldGen),
              static_cast<unsigned>(newGen),
              static_cast<unsigned long>(logEndOffset_),
              static_cast<unsigned long>(stats_.lastCompactionMs));
    return ok();
}

std::error_code StorageEngine::compact() noexcept {
    if (!initialized_) {
        return make_error_code(ErrorCode::NotInitialized);
    }
    if (config_.readOnly) {
        return make_error_code(ErrorCode::ReadOnly);
    }
    if (compacting_) {
        return make_error_code(ErrorCode::Busy);
    }
    if (index_->stats().fallbackMode) {
        return compactFallback();
    }

    compacting_ = true;
    closeRetainedHandles();
    const uint32_t startMs = platformMillis();
    const GenerationId oldGen = activeGen_;
    const GenerationId newGen = static_cast<GenerationId>(oldGen + 1u);

    char oldPath[kPathBufSize];
    char newPath[kPathBufSize];
    makeDataPath(oldGen, oldPath, sizeof(oldPath));
    makeDataPath(newGen, newPath, sizeof(newPath));

    IFile* src = fs_->open(oldPath, FileMode::Read);
    if (src == nullptr) {
        compacting_ = false;
        return make_error_code(ErrorCode::FileOpenFailed);
    }
    IFile* dst = fs_->open(newPath, FileMode::WriteTruncate);
    if (dst == nullptr) {
        fs_->close(src);
        compacting_ = false;
        return make_error_code(ErrorCode::FileOpenFailed);
    }

    const LogOffset srcSize = src->size();
    struct CompactCtx {
        IFile* src;
        IFile* dst;
        LogOffset srcSize;
        LogOffset newOffset;
        StorageEngine* self;
        uint8_t copied;
        bool failed;
    } ctx{src, dst, srcSize, 0u, this, 0u, false};

    auto copyVisitor = [](const IndexEntry& e, void* rawCtx) -> bool {
        auto* c = static_cast<CompactCtx*>(rawCtx);
        if ((++c->copied & 0x03u) == 0u) {
            skvYield();
        }
        format::RecordHeader hdr{};
        if (c->self->readAndValidateRecordAt(c->src, e.offset, hdr, true, c->srcSize)) {
            c->failed = true;
            return false;
        }
        const uint32_t totalLen = static_cast<uint32_t>(format::kRecordOverhead + hdr.keyLen + hdr.valueLen);
        if (!c->self->copyRecordBytes(c->src, e.offset, totalLen, c->dst)) {
            c->failed = true;
            return false;
        }
        c->newOffset += totalLen;
        return true;
    };

    index_->forEach(copyVisitor, &ctx);
    const bool flushed = dst->flush();
    fs_->close(src);
    fs_->close(dst);

    if (ctx.failed || !flushed) {
        fs_->remove(newPath);
        compacting_ = false;
        SKV_MLOGE_P(ModuleId::Compaction, kTagCmp, "Compaction copy failed; keeping old gen=%u",
                  static_cast<unsigned>(oldGen));
        return make_error_code(ErrorCode::CompactionFailed);
    }

    // Validate compacted generation by replaying into a clean index only after copy succeeds.
    activeGen_ = newGen;
    index_->clear();
    const std::error_code idxEc = index_->init(pool_, config_.maxActiveKeys, pool_->config().maxIndexPages);
    if (idxEc) {
        activeGen_ = oldGen;
        fs_->remove(newPath);
        compacting_ = false;
        return idxEc;
    }

    const std::error_code repEc = replayLogFrom(0u, newPath);
    if (repEc) {
        activeGen_ = oldGen;
        index_->clear();
        (void)index_->init(pool_, config_.maxActiveKeys, pool_->config().maxIndexPages);
        (void)replayLogFrom(0u, oldPath);
        fs_->remove(newPath);
        compacting_ = false;
        return make_error_code(ErrorCode::CompactionFailed);
    }

    stats_.deadBytesEstimate = 0;
    stats_.activeGeneration = activeGen_;
    stats_.activeLogSize = logEndOffset_;
    ++stats_.compactions;
    stats_.lastCompactionMs = platformMillis() - startMs;

    // Commit manifest + checkpoint pointing to the verified new generation before deleting old files.
    const std::error_code ckptEc = saveCheckpoint();
    if (ckptEc) {
        format::ManifestData m{};
        m.activeGen = activeGen_;
        m.checkpointGen = checkpointGen_;
        m.nextSeq = nextSeq_;
        m.checkpointOffset = 0;
        m.checkpointSeq = 0;
        m.activeKeys = index_->size();
        (void)saveManifest(m);
    }

    // Only now safely remove superseded generation files (reuse oldPath to keep stack tiny).
    if (fs_->exists(oldPath)) {
        fs_->remove(oldPath);
    }
    makeCheckpointPath(oldGen, oldPath, sizeof(oldPath));
    if (fs_->exists(oldPath)) {
        fs_->remove(oldPath);
    }

    compacting_ = false;
    SKV_MLOGI_P(ModuleId::Compaction, kTagCmp,
              "Compaction done: gen %u->%u keys=%lu size=%lu time=%lums",
              static_cast<unsigned>(oldGen),
              static_cast<unsigned>(newGen),
              static_cast<unsigned long>(index_->size()),
              static_cast<unsigned long>(logEndOffset_),
              static_cast<unsigned long>(stats_.lastCompactionMs));
    return ok();
}

std::error_code StorageEngine::verifyIntegrity(uint32_t& outValidRecords,
                                               uint32_t& outCorruptRecords) noexcept {
    outValidRecords = 0;
    outCorruptRecords = 0;
    if (!initialized_) {
        return make_error_code(ErrorCode::NotInitialized);
    }
    IFile* file = openActiveForRead();
    if (file == nullptr) {
        return ok(); // Empty log.
    }
    const LogOffset fileSize = file->size();
    LogOffset pos = 0;
    uint8_t yieldCounter = 0;
    while (pos < fileSize) {
        if ((++yieldCounter & 0x07u) == 0u) {
            skvYield();
        }
        format::RecordHeader hdr{};
        const std::error_code ec = readAndValidateRecordAt(file, pos, hdr, true, fileSize);
        if (ec) {
            ++outCorruptRecords;
            break;
        }
        ++outValidRecords;
        pos += static_cast<LogOffset>(format::kRecordOverhead + hdr.keyLen + hdr.valueLen);
    }
    closeReadHandle(file);
    return (outCorruptRecords == 0) ? ok() : make_error_code(ErrorCode::CorruptedStorage);
}

std::error_code StorageEngine::forEachKey(const char* prefix,
                                         KeyListVisitor visitor,
                                         void* userData) noexcept {
    if (!initialized_) {
        return make_error_code(ErrorCode::NotInitialized);
    }
    if (visitor == nullptr) {
        return make_error_code(ErrorCode::InvalidArgument);
    }
    if (index_->size() == 0) {
        return ok();
    }

    IFile* file = openActiveForRead();
    if (file == nullptr) {
        return ok();
    }
    const LogOffset fileSize = file->size();
    const size_t prefixLen = (prefix != nullptr) ? std::strlen(prefix) : 0u;

    struct IterCtx {
        StorageEngine* self;
        IFile* file;
        LogOffset fileSize;
        const char* prefix;
        size_t prefixLen;
        KeyListVisitor visitor;
        void* userData;
    } ctx{this, file, fileSize, prefix, prefixLen, visitor, userData};

    auto visitEntry = [](const IndexEntry& e, void* rawCtx) -> bool {
        auto* c = static_cast<IterCtx*>(rawCtx);
        format::RecordHeader hdr{};
        uint8_t hdrBuf[format::kRecordHeaderSize];
        if (c->self->readRecordHeaderOnly(c->file, e.offset, hdr, hdrBuf, c->fileSize)) {
            return true;
        }
        if (hdr.keyLen >= 128u) {
            return true; // Skip keys exceeding bounded stack buffer.
        }
        char keyBuf[128];
        if (c->file->read(reinterpret_cast<uint8_t*>(keyBuf), hdr.keyLen) != hdr.keyLen) {
            return true;
        }
        keyBuf[hdr.keyLen] = '\0';
        if (c->prefixLen > 0u &&
            (hdr.keyLen < c->prefixLen || std::memcmp(keyBuf, c->prefix, c->prefixLen) != 0)) {
            return true;
        }
        ValueLength reportedLen = hdr.valueLen;
        if (hdr.isExternalBlob() && hdr.valueLen == format::kExternalBlobDescSize) {
            uint8_t descBuf[format::kExternalBlobDescSize];
            if (c->file->read(descBuf, sizeof(descBuf)) == sizeof(descBuf)) {
                format::ExternalBlobDesc desc{};
                format::decodeExternalBlobDesc(descBuf, desc);
                reportedLen = desc.rawSize;
            }
        } else if (hdr.isCompressed() && hdr.valueLen >= compression::kHeaderSize) {
            uint8_t rawBuf[compression::kHeaderSize];
            if (c->file->read(rawBuf, sizeof(rawBuf)) == sizeof(rawBuf)) {
                reportedLen = format::readLe32(rawBuf);
            }
        }
        return c->visitor(keyBuf, reportedLen, hdr.typeId, c->userData);
    };

    index_->forEach(visitEntry, &ctx);
    closeReadHandle(file);
    return ok();
}

std::error_code StorageEngine::streamValue(KeyHash keyHash, const uint8_t* key, KeyLength keyLen, uint8_t tag,
                                           ValueChunkVisitor visitor, void* userData,
                                           size_t chunkSize) noexcept {
    if (!initialized_) {
        return make_error_code(ErrorCode::NotInitialized);
    }
    if (key == nullptr || keyLen == 0 || visitor == nullptr) {
        return make_error_code(ErrorCode::InvalidArgument);
    }
    if (index_->size() == 0 && !index_->stats().fallbackMode) {
        return make_error_code(ErrorCode::KeyNotFound);
    }

    uint8_t buf[64];
    const size_t cap = (chunkSize == 0u || chunkSize > sizeof(buf)) ? sizeof(buf) : chunkSize;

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

    uint8_t hdrBuf[format::kRecordHeaderSize];
    const std::error_code hdrEc = readRecordHeaderOnly(file, entry.offset, hdr, hdrBuf, file->size());
    if (hdrEc) {
        closeReadHandle(file);
        return hdrEc;
    }

    // Compressed inline or compressed external blob: decompress once, then stream in bounded chunks.
    if (hdr.isCompressed()) {
        closeReadHandle(file);
        ValueLength rawLen = 0;
        TypeId metaType = 0;
        FormatVersion metaVer = 0;
        const std::error_code metaEc = getMeta(keyHash, key, keyLen, tag, rawLen, metaType, metaVer);
        if (metaEc) {
            return metaEc;
        }
        uint8_t* tmp = new (std::nothrow) uint8_t[rawLen > 0u ? rawLen : 1u];
        if (tmp == nullptr) {
            return make_error_code(ErrorCode::OutOfMemory);
        }
        ValueLength gotLen = 0;
        const std::error_code rawEc = getRaw(keyHash, key, keyLen, tag, tmp, rawLen, gotLen, metaType, metaVer);
        if (rawEc) {
            delete[] tmp;
            return rawEc;
        }
        size_t offset = 0;
        uint8_t yieldCounter = 0;
        while (offset < gotLen) {
            if ((++yieldCounter & 0x07u) == 0u) {
                skvYield();
            }
            const size_t n = ((gotLen - offset) < cap) ? (gotLen - offset) : cap;
            if (!visitor(tmp + offset, n, offset, gotLen, userData)) {
                break;
            }
            offset += n;
        }
        delete[] tmp;
        return ok();
    }

    // Uncompressed external blob: stream directly from blob_<id>.bin in bounded stack chunks.
    if (hdr.isExternalBlob()) {
        if (hdr.valueLen != format::kExternalBlobDescSize) {
            closeReadHandle(file);
            return make_error_code(ErrorCode::InvalidRecord);
        }
        Crc32 logCrc;
        logCrc.update(hdrBuf, sizeof(hdrBuf));
        const std::error_code keyCrcEc = feedKeyIntoCrc(file, hdr.keyLen, logCrc);
        if (keyCrcEc) {
            closeReadHandle(file);
            return keyCrcEc;
        }
        uint8_t descBuf[format::kExternalBlobDescSize];
        if (file->read(descBuf, sizeof(descBuf)) != sizeof(descBuf)) {
            closeReadHandle(file);
            return make_error_code(ErrorCode::FileReadFailed);
        }
        logCrc.update(descBuf, sizeof(descBuf));
        const std::error_code trEc = verifyRecordTrailer(file, logCrc);
        closeReadHandle(file);
        if (trEc) {
            return trEc;
        }
        format::ExternalBlobDesc desc{};
        format::decodeExternalBlobDesc(descBuf, desc);

        char blobPath[kPathBufSize];
        makeBlobPath(desc.blobId, blobPath, sizeof(blobPath));
        IFile* bf = fs_->open(blobPath, FileMode::Read);
        if (bf == nullptr) {
            return make_error_code(ErrorCode::FileOpenFailed);
        }
        if (bf->size() != desc.storedSize) {
            fs_->close(bf);
            return make_error_code(ErrorCode::CorruptedStorage);
        }

        Crc32 blobCrc;
        size_t offset = 0;
        uint8_t yieldCounter = 0;
        bool stoppedEarly = false;
        while (offset < desc.storedSize) {
            if ((++yieldCounter & 0x07u) == 0u) {
                skvYield();
            }
            const size_t n = ((desc.storedSize - offset) < cap) ? (desc.storedSize - offset) : cap;
            if (bf->read(buf, n) != n) {
                fs_->close(bf);
                return make_error_code(ErrorCode::FileReadFailed);
            }
            blobCrc.update(buf, n);
            if (!visitor(buf, n, offset, desc.rawSize, userData)) {
                stoppedEarly = true;
                break;
            }
            offset += n;
        }
        fs_->close(bf);
        if (!stoppedEarly && blobCrc.finalize() != desc.crc) {
            return make_error_code(ErrorCode::ChecksumMismatch);
        }
        ++stats_.getCount;
        return ok();
    }

    // Standard inline uncompressed path: stream directly from active log with live CRC32.
    Crc32 crc;
    crc.update(hdrBuf, sizeof(hdrBuf));
    const std::error_code keyCrcEc = feedKeyIntoCrc(file, hdr.keyLen, crc);
    if (keyCrcEc) {
        closeReadHandle(file);
        return keyCrcEc;
    }

    size_t offset = 0;
    uint8_t yieldCounter = 0;
    bool stoppedEarly = false;
    while (offset < hdr.valueLen) {
        if ((++yieldCounter & 0x07u) == 0u) {
            skvYield();
        }
        const size_t rem = static_cast<size_t>(hdr.valueLen - offset);
        const size_t n = (rem < cap) ? rem : cap;
        if (file->read(buf, n) != n) {
            closeReadHandle(file);
            return make_error_code(ErrorCode::FileReadFailed);
        }
        crc.update(buf, n);
        if (!visitor(buf, n, offset, hdr.valueLen, userData)) {
            stoppedEarly = true;
            break;
        }
        offset += n;
    }

    if (stoppedEarly) {
        closeReadHandle(file);
        return ok();
    }
    const std::error_code trEc = verifyRecordTrailer(file, crc);
    closeReadHandle(file);
    if (trEc) {
        return trEc;
    }
    ++stats_.getCount;
    return ok();
}

std::error_code StorageEngine::readSlice(KeyHash keyHash, const uint8_t* key, KeyLength keyLen, uint8_t tag,
                                         size_t offset, uint8_t* outBuffer, size_t length,
                                         size_t& outRead) noexcept {
    outRead = 0;
    if (!initialized_) {
        return make_error_code(ErrorCode::NotInitialized);
    }
    if (key == nullptr || keyLen == 0) {
        return make_error_code(ErrorCode::InvalidKey);
    }
    if (length > 0u && outBuffer == nullptr) {
        return make_error_code(ErrorCode::InvalidArgument);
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

    uint8_t hdrBuf[format::kRecordHeaderSize];
    const std::error_code hdrEc = readRecordHeaderOnly(file, entry.offset, hdr, hdrBuf, file->size());
    if (hdrEc) {
        closeReadHandle(file);
        return hdrEc;
    }

    // Compressed inline or compressed external blob: decompress once, then copy requested slice.
    if (hdr.isCompressed()) {
        closeReadHandle(file);
        ValueLength rawLen = 0;
        TypeId metaType = 0;
        FormatVersion metaVer = 0;
        const std::error_code metaEc = getMeta(keyHash, key, keyLen, tag, rawLen, metaType, metaVer);
        if (metaEc) {
            return metaEc;
        }
        if (offset >= rawLen || length == 0u) {
            return ok();
        }
        uint8_t* tmp = new (std::nothrow) uint8_t[rawLen > 0u ? rawLen : 1u];
        if (tmp == nullptr) {
            return make_error_code(ErrorCode::OutOfMemory);
        }
        ValueLength gotLen = 0;
        const std::error_code rawEc = getRaw(keyHash, key, keyLen, tag, tmp, rawLen, gotLen, metaType, metaVer);
        if (rawEc) {
            delete[] tmp;
            return rawEc;
        }
        if (offset < gotLen) {
            const size_t avail = static_cast<size_t>(gotLen - offset);
            const size_t n = (length < avail) ? length : avail;
            std::memcpy(outBuffer, tmp + offset, n);
            outRead = n;
        }
        delete[] tmp;
        return ok();
    }

    // Uncompressed external blob: direct seek + partial read from blob_<id>.bin.
    if (hdr.isExternalBlob()) {
        if (hdr.valueLen != format::kExternalBlobDescSize ||
            !file->seek(entry.offset + format::kRecordHeaderSize + hdr.keyLen, FileSeek::Set)) {
            closeReadHandle(file);
            return make_error_code(ErrorCode::InvalidRecord);
        }
        uint8_t descBuf[format::kExternalBlobDescSize];
        if (file->read(descBuf, sizeof(descBuf)) != sizeof(descBuf)) {
            closeReadHandle(file);
            return make_error_code(ErrorCode::FileReadFailed);
        }
        closeReadHandle(file);
        format::ExternalBlobDesc desc{};
        format::decodeExternalBlobDesc(descBuf, desc);
        if (offset >= desc.rawSize || length == 0u) {
            return ok();
        }
        char blobPath[kPathBufSize];
        makeBlobPath(desc.blobId, blobPath, sizeof(blobPath));
        IFile* bf = fs_->open(blobPath, FileMode::Read);
        if (bf == nullptr) {
            return make_error_code(ErrorCode::FileOpenFailed);
        }
        if (bf->size() != desc.storedSize || !bf->seek(static_cast<LogOffset>(offset), FileSeek::Set)) {
            fs_->close(bf);
            return make_error_code(ErrorCode::FileSeekFailed);
        }
        const size_t avail = static_cast<size_t>(desc.storedSize - offset);
        const size_t n = (length < avail) ? length : avail;
        const size_t got = bf->read(outBuffer, n);
        fs_->close(bf);
        if (got != n) {
            return make_error_code(ErrorCode::FileReadFailed);
        }
        outRead = got;
        ++stats_.getCount;
        return ok();
    }

    // Standard inline uncompressed path: direct seek + partial read (skips full-record CRC for speed).
    if (offset >= hdr.valueLen || length == 0u) {
        closeReadHandle(file);
        return ok();
    }
    const LogOffset slicePos = entry.offset + format::kRecordHeaderSize + hdr.keyLen +
                               static_cast<LogOffset>(offset);
    if (!file->seek(slicePos, FileSeek::Set)) {
        closeReadHandle(file);
        return make_error_code(ErrorCode::FileSeekFailed);
    }
    const size_t avail = static_cast<size_t>(hdr.valueLen - offset);
    const size_t n = (length < avail) ? length : avail;
    const size_t got = file->read(outBuffer, n);
    closeReadHandle(file);
    if (got != n) {
        return make_error_code(ErrorCode::FileReadFailed);
    }
    outRead = got;
    ++stats_.getCount;
    return ok();
}

ValueStream StorageEngine::openValueStream(KeyHash keyHash, const uint8_t* key,
                                           KeyLength keyLen, uint8_t tag) noexcept {
    if (!initialized_) {
        return ValueStream(make_error_code(ErrorCode::NotInitialized));
    }
    if (key == nullptr || keyLen == 0u) {
        return ValueStream(make_error_code(ErrorCode::InvalidKey));
    }
    if (index_->size() == 0 && !index_->stats().fallbackMode) {
        return ValueStream(make_error_code(ErrorCode::KeyNotFound));
    }

    IFile* file = openActiveForRead();
    if (file == nullptr) {
        return ValueStream(make_error_code(ErrorCode::FileOpenFailed));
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
                return ValueStream(make_error_code(ErrorCode::FileOpenFailed));
            }
        }
    }
    if (!found) {
        closeReadHandle(file);
        return ValueStream(make_error_code(ErrorCode::KeyNotFound));
    }

    uint8_t hdrBuf[format::kRecordHeaderSize];
    const std::error_code hdrEc = readRecordHeaderOnly(file, entry.offset, hdr, hdrBuf, file->size());
    if (hdrEc) {
        closeReadHandle(file);
        return ValueStream(hdrEc);
    }

    // External blob (uncompressed or RLE-compressed): open dedicated handle to blob_<id>.bin.
    if (hdr.isExternalBlob()) {
        if (hdr.valueLen != format::kExternalBlobDescSize ||
            !file->seek(entry.offset + format::kRecordHeaderSize + hdr.keyLen, FileSeek::Set)) {
            closeReadHandle(file);
            return ValueStream(make_error_code(ErrorCode::InvalidRecord));
        }
        uint8_t descBuf[format::kExternalBlobDescSize];
        if (file->read(descBuf, sizeof(descBuf)) != sizeof(descBuf)) {
            closeReadHandle(file);
            return ValueStream(make_error_code(ErrorCode::FileReadFailed));
        }
        closeReadHandle(file);

        format::ExternalBlobDesc desc{};
        format::decodeExternalBlobDesc(descBuf, desc);
        if (hdr.isCompressed() && desc.storedSize < compression::kHeaderSize) {
            return ValueStream(make_error_code(ErrorCode::InvalidRecord));
        }

        char blobPath[kPathBufSize];
        makeBlobPath(desc.blobId, blobPath, sizeof(blobPath));
        IFile* bf = fs_->open(blobPath, FileMode::Read);
        if (bf == nullptr) {
            return ValueStream(make_error_code(ErrorCode::FileOpenFailed));
        }
        if (bf->size() != desc.storedSize) {
            fs_->close(bf);
            return ValueStream(make_error_code(ErrorCode::CorruptedStorage));
        }
        if (hdr.isCompressed() && !bf->seek(static_cast<LogOffset>(compression::kHeaderSize), FileSeek::Set)) {
            fs_->close(bf);
            return ValueStream(make_error_code(ErrorCode::FileSeekFailed));
        }

        // Fast path: if full value fits in 32 B inline or free MemoryPool space, load & close handle NOW.
        ValueStream stream;
        if (stream.tryOpenBufferedFull(bf, 0u, desc.rawSize, desc.storedSize,
                                       hdr.isCompressed(), hdr.typeId, hdr.typeVersion, pool_)) {
            fs_->close(bf);
            ++stats_.getCount;
            return stream;
        }

        const LogOffset blobStart = hdr.isCompressed() ? static_cast<LogOffset>(compression::kHeaderSize) : 0u;
        if (!bf->seek(blobStart, FileSeek::Set)) {
            fs_->close(bf);
            return ValueStream(make_error_code(ErrorCode::FileSeekFailed));
        }
        stream.openStreaming(fs_, pool_, bf, 0u, desc.rawSize, desc.storedSize,
                             hdr.isCompressed(), hdr.typeId, hdr.typeVersion);
        ++stats_.getCount;
        return stream;
    }

    // Inline record (uncompressed or RLE-compressed).
    const uint32_t dataStart = entry.offset + format::kRecordHeaderSize + hdr.keyLen;
    ValueLength logicalSize = hdr.valueLen;
    uint32_t firstReadPos = dataStart;

    if (hdr.isCompressed()) {
        if (hdr.valueLen < compression::kHeaderSize ||
            !file->seek(dataStart, FileSeek::Set)) {
            closeReadHandle(file);
            return ValueStream(make_error_code(ErrorCode::InvalidRecord));
        }
        uint8_t rawLenBuf[compression::kHeaderSize];
        if (file->read(rawLenBuf, sizeof(rawLenBuf)) != sizeof(rawLenBuf)) {
            closeReadHandle(file);
            return ValueStream(make_error_code(ErrorCode::FileReadFailed));
        }
        logicalSize = format::readLe32(rawLenBuf);
        firstReadPos = dataStart + static_cast<uint32_t>(compression::kHeaderSize);
    }

    // Fast path: preload entire value via already-open handle -> ZERO extra open()/close() on LittleFS!
    if (file->seek(static_cast<LogOffset>(firstReadPos), FileSeek::Set)) {
        ValueStream stream;
        if (stream.tryOpenBufferedFull(file, dataStart, logicalSize, hdr.valueLen,
                                       hdr.isCompressed(), hdr.typeId, hdr.typeVersion, pool_)) {
            closeReadHandle(file);
            ++stats_.getCount;
            return stream;
        }
    }

    // Streaming fallback (value larger than free MemoryPool space): give ValueStream its own handle.
    IFile* streamFile = file;
    if (config_.keepLogHandleOpen && file == retainedReadHandle_) {
        char path[kPathBufSize];
        makeDataPath(activeGen_, path, sizeof(path));
        streamFile = fs_->open(path, FileMode::Read);
        if (streamFile == nullptr) {
            return ValueStream(make_error_code(ErrorCode::FileOpenFailed));
        }
    }

    if (!streamFile->seek(static_cast<LogOffset>(firstReadPos), FileSeek::Set)) {
        fs_->close(streamFile);
        return ValueStream(make_error_code(ErrorCode::FileSeekFailed));
    }

    ValueStream stream;
    stream.openStreaming(fs_, pool_, streamFile, dataStart, logicalSize, hdr.valueLen,
                         hdr.isCompressed(), hdr.typeId, hdr.typeVersion);
    ++stats_.getCount;
    return stream;
}

uint32_t StorageEngine::countKeys(const char* prefix) noexcept {
    if (!initialized_) {
        return 0;
    }
    if (prefix == nullptr || prefix[0] == '\0') {
        return index_->size();
    }
    uint32_t count = 0;
    auto counter = [](const char*, ValueLength, TypeId, void* ud) -> bool {
        ++(*static_cast<uint32_t*>(ud));
        return true;
    };
    (void)forEachKey(prefix, counter, &count);
    return count;
}

std::error_code StorageEngine::clearAll() noexcept {
    if (!initialized_) {
        return make_error_code(ErrorCode::NotInitialized);
    }
    if (config_.readOnly) {
        return make_error_code(ErrorCode::ReadOnly);
    }
    closeRetainedHandles();
    // Clean up active external blob_<id>.bin files referenced by the live index before wiping log.
    if (index_->size() > 0) {
        IFile* dataFile = openActiveForRead();
        if (dataFile != nullptr) {
            struct CleanupCtx {
                StorageEngine* self;
                IFile* file;
                LogOffset fileSize;
            } cctx{this, dataFile, dataFile->size()};
            auto blobCleaner = [](const IndexEntry& e, void* ud) -> bool {
                auto* c = static_cast<CleanupCtx*>(ud);
                format::RecordHeader hdr{};
                uint8_t hdrBuf[format::kRecordHeaderSize];
                if (!c->self->readRecordHeaderOnly(c->file, e.offset, hdr, hdrBuf, c->fileSize) &&
                    hdr.isExternalBlob() && hdr.valueLen == format::kExternalBlobDescSize &&
                    c->file->seek(e.offset + format::kRecordHeaderSize + hdr.keyLen, FileSeek::Set)) {
                    uint8_t descBuf[format::kExternalBlobDescSize];
                    if (c->file->read(descBuf, sizeof(descBuf)) == sizeof(descBuf)) {
                        format::ExternalBlobDesc desc{};
                        format::decodeExternalBlobDesc(descBuf, desc);
                        c->self->deleteBlobIfPresent(desc.blobId);
                    }
                }
                return true;
            };
            index_->forEach(blobCleaner, &cctx);
            closeReadHandle(dataFile);
        }
    }
    char path[kPathBufSize];
    makeDataPath(activeGen_, path, sizeof(path));
    if (fs_->exists(path)) fs_->remove(path);
    makeCheckpointPath(checkpointGen_, path, sizeof(path));
    if (fs_->exists(path)) fs_->remove(path);
    makeManifestPath("bin", path, sizeof(path));
    if (fs_->exists(path)) fs_->remove(path);
    makeManifestPath("bak", path, sizeof(path));
    if (fs_->exists(path)) fs_->remove(path);

    index_->clear();
    const std::error_code idxEc = index_->init(pool_, config_.maxActiveKeys, pool_->config().maxIndexPages);
    if (idxEc) {
        return idxEc;
    }

    activeGen_ = 0;
    checkpointGen_ = 0;
    nextSeq_ = 1;
    logEndOffset_ = 0;
    checkpointOffset_ = 0;
    checkpointSeq_ = 0;
    writesSinceCheckpoint_ = 0;
    stats_.activeGeneration = 0;
    stats_.activeLogSize = 0;
    stats_.deadBytesEstimate = 0;
    stats_.nextSequence = 1;
    return ok();
}

} // namespace smartkv
