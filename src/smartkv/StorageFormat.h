/**
 * @file StorageFormat.h
 * @brief Explicit little-endian on-flash binary format definitions for SmartKV.
 *
 * No C++ struct is ever written directly via raw memcpy. Every field is encoded and
 * decoded with explicit little-endian helpers to guarantee portability and avoid
 * alignment/padding issues across ESP8266, ESP32, and host platforms.
 */

#ifndef SMARTKV_STORAGE_FORMAT_H
#define SMARTKV_STORAGE_FORMAT_H

#include <cstdint>

#include "smartkv/Types.h"

namespace smartkv {
namespace format {

// ---------------------------------------------------------------------------
// Magic constants and version tags
// ---------------------------------------------------------------------------
inline constexpr uint32_t kRecordMagic = 0x534B5631u;     ///< "SKV1"
inline constexpr uint32_t kCommitMarker = 0x434F4D54u;    ///< "COMT"
inline constexpr uint32_t kManifestMagic = 0x534B4D31u;   ///< "SKM1"
inline constexpr uint32_t kCheckpointMagic = 0x534B4331u; ///< "SKC1"
inline constexpr FormatVersion kFormatVersion = 1u;

// Record flags
inline constexpr uint8_t kFlagTombstone = 0x01u;    ///< Deletion tombstone (valueLen == 0).
inline constexpr uint8_t kFlagCompressed = 0x02u;   ///< Payload compressed with PackBits RLE codec.
inline constexpr uint8_t kFlagEncrypted = 0x04u;    ///< Reserved for future authenticated encryption.
inline constexpr uint8_t kFlagExternalBlob = 0x08u; ///< Value stored in external blob_<id>.bin file.

// Exact encoded sizes in bytes
inline constexpr size_t kRecordHeaderSize = 24u;
inline constexpr size_t kRecordTrailerSize = 8u;
inline constexpr size_t kRecordOverhead = kRecordHeaderSize + kRecordTrailerSize; // 32 B
inline constexpr size_t kExternalBlobDescSize = 16u;
inline constexpr size_t kManifestSize = 32u;
inline constexpr size_t kCheckpointHeaderSize = 24u;
inline constexpr size_t kCheckpointEntrySize = 12u;
inline constexpr size_t kCheckpointTrailerSize = 4u;

// Manifest state codes
inline constexpr uint8_t kManifestClean = 0u;
inline constexpr uint8_t kManifestCompacting = 1u;

// ---------------------------------------------------------------------------
// Explicit little-endian serialization helpers
// ---------------------------------------------------------------------------

inline void writeU8(uint8_t* dst, uint8_t v) noexcept {
    dst[0] = v;
}

inline void writeLe16(uint8_t* dst, uint16_t v) noexcept {
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
}

inline void writeLe32(uint8_t* dst, uint32_t v) noexcept {
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
    dst[2] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
    dst[3] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
}

inline uint8_t readU8(const uint8_t* src) noexcept {
    return src[0];
}

inline uint16_t readLe16(const uint8_t* src) noexcept {
    return static_cast<uint16_t>(src[0]) |
           static_cast<uint16_t>(static_cast<uint16_t>(src[1]) << 8u);
}

inline uint32_t readLe32(const uint8_t* src) noexcept {
    return static_cast<uint32_t>(src[0]) |
           (static_cast<uint32_t>(src[1]) << 8u) |
           (static_cast<uint32_t>(src[2]) << 16u) |
           (static_cast<uint32_t>(src[3]) << 24u);
}

// ---------------------------------------------------------------------------
// Decoded metadata structures (in-memory representations)
// ---------------------------------------------------------------------------

/** @brief Decoded append-only record header. */
struct RecordHeader {
    uint32_t magic = kRecordMagic;
    FormatVersion version = kFormatVersion;
    uint8_t flags = 0;
    TypeId typeId = 0;
    FormatVersion typeVersion = 0;
    KeyLength keyLen = 0;
    ValueLength valueLen = 0;
    SequenceNumber seq = 0;
    KeyHash keyHash = 0;

    bool isTombstone() const noexcept { return (flags & kFlagTombstone) != 0; }
    bool isCompressed() const noexcept { return (flags & kFlagCompressed) != 0; }
    bool isExternalBlob() const noexcept { return (flags & kFlagExternalBlob) != 0; }
};

/** @brief Decoded 16-byte descriptor pointing to an external blob_<blobId>.bin file. */
struct ExternalBlobDesc {
    uint32_t blobId = 0;     ///< Unique numeric ID (blob_<blobId>.bin).
    uint32_t rawSize = 0;    ///< Original uncompressed payload length in bytes.
    uint32_t storedSize = 0; ///< Actual byte size written in blob_<blobId>.bin.
    Checksum crc = 0;        ///< IEEE 802.3 CRC32 over stored bytes in blob file.
};

/** @brief Decoded storage manifest (tracks active generation & checkpoint). */
struct ManifestData {
    uint32_t magic = kManifestMagic;
    FormatVersion version = kFormatVersion;
    uint8_t state = kManifestClean;
    GenerationId activeGen = 0;
    GenerationId checkpointGen = 0;
    SequenceNumber nextSeq = 1;
    LogOffset checkpointOffset = 0;
    SequenceNumber checkpointSeq = 0;
    uint32_t activeKeys = 0;
    Checksum crc = 0;
};

/** @brief Decoded checkpoint header. */
struct CheckpointHeader {
    uint32_t magic = kCheckpointMagic;
    FormatVersion version = kFormatVersion;
    GenerationId dataGen = 0;
    LogOffset dataOffset = 0;
    SequenceNumber lastSeq = 0;
    uint32_t entryCount = 0;
    Checksum headerCrc = 0;
};

// ---------------------------------------------------------------------------
// Encoders & decoders
// ---------------------------------------------------------------------------

inline void encodeRecordHeader(const RecordHeader& h, uint8_t out[kRecordHeaderSize]) noexcept {
    writeLe32(out + 0, h.magic);
    writeU8(out + 4, h.version);
    writeU8(out + 5, h.flags);
    writeLe16(out + 6, h.typeId);
    writeU8(out + 8, h.typeVersion);
    writeU8(out + 9, 0u);
    writeLe16(out + 10, h.keyLen);
    writeLe32(out + 12, h.valueLen);
    writeLe32(out + 16, h.seq);
    writeLe32(out + 20, h.keyHash);
}

inline void decodeRecordHeader(const uint8_t in[kRecordHeaderSize], RecordHeader& h) noexcept {
    h.magic = readLe32(in + 0);
    h.version = readU8(in + 4);
    h.flags = readU8(in + 5);
    h.typeId = readLe16(in + 6);
    h.typeVersion = readU8(in + 8);
    h.keyLen = readLe16(in + 10);
    h.valueLen = readLe32(in + 12);
    h.seq = readLe32(in + 16);
    h.keyHash = readLe32(in + 20);
}

inline void encodeRecordTrailer(Checksum crc, uint8_t out[kRecordTrailerSize]) noexcept {
    writeLe32(out + 0, crc);
    writeLe32(out + 4, kCommitMarker);
}

inline void decodeRecordTrailer(const uint8_t in[kRecordTrailerSize],
                                Checksum& outCrc, uint32_t& outCommit) noexcept {
    outCrc = readLe32(in + 0);
    outCommit = readLe32(in + 4);
}

inline void encodeManifest(const ManifestData& m, Checksum crc, uint8_t out[kManifestSize]) noexcept {
    writeLe32(out + 0, kManifestMagic);
    writeU8(out + 4, kFormatVersion);
    writeU8(out + 5, m.state);
    writeLe16(out + 6, m.activeGen);
    writeLe16(out + 8, m.checkpointGen);
    writeLe16(out + 10, 0u);
    writeLe32(out + 12, m.nextSeq);
    writeLe32(out + 16, m.checkpointOffset);
    writeLe32(out + 20, m.checkpointSeq);
    writeLe32(out + 24, m.activeKeys);
    writeLe32(out + 28, crc);
}

inline void decodeManifest(const uint8_t in[kManifestSize], ManifestData& m) noexcept {
    m.magic = readLe32(in + 0);
    m.version = readU8(in + 4);
    m.state = readU8(in + 5);
    m.activeGen = readLe16(in + 6);
    m.checkpointGen = readLe16(in + 8);
    m.nextSeq = readLe32(in + 12);
    m.checkpointOffset = readLe32(in + 16);
    m.checkpointSeq = readLe32(in + 20);
    m.activeKeys = readLe32(in + 24);
    m.crc = readLe32(in + 28);
}

inline void encodeCheckpointHeader(const CheckpointHeader& h, Checksum headerCrc,
                                   uint8_t out[kCheckpointHeaderSize]) noexcept {
    writeLe32(out + 0, kCheckpointMagic);
    writeU8(out + 4, kFormatVersion);
    writeU8(out + 5, 0u);
    writeLe16(out + 6, h.dataGen);
    writeLe32(out + 8, h.dataOffset);
    writeLe32(out + 12, h.lastSeq);
    writeLe32(out + 16, h.entryCount);
    writeLe32(out + 20, headerCrc);
}

inline void decodeCheckpointHeader(const uint8_t in[kCheckpointHeaderSize], CheckpointHeader& h) noexcept {
    h.magic = readLe32(in + 0);
    h.version = readU8(in + 4);
    h.dataGen = readLe16(in + 6);
    h.dataOffset = readLe32(in + 8);
    h.lastSeq = readLe32(in + 12);
    h.entryCount = readLe32(in + 16);
    h.headerCrc = readLe32(in + 20);
}

inline void encodeExternalBlobDesc(const ExternalBlobDesc& d,
                                   uint8_t out[kExternalBlobDescSize]) noexcept {
    writeLe32(out + 0, d.blobId);
    writeLe32(out + 4, d.rawSize);
    writeLe32(out + 8, d.storedSize);
    writeLe32(out + 12, d.crc);
}

inline void decodeExternalBlobDesc(const uint8_t in[kExternalBlobDescSize],
                                   ExternalBlobDesc& d) noexcept {
    d.blobId = readLe32(in + 0);
    d.rawSize = readLe32(in + 4);
    d.storedSize = readLe32(in + 8);
    d.crc = readLe32(in + 12);
}

} // namespace format
} // namespace smartkv

#endif // SMARTKV_STORAGE_FORMAT_H
