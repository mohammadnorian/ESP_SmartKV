/**
 * @file Filesystem.h
 * @brief Filesystem abstraction interface and Arduino LittleFS adapter (ESP8266 & ESP32).
 *
 * The application retains full ownership of the underlying filesystem instance (e.g. LittleFS)
 * and passes it to SmartKV. The core storage engine never references global filesystem objects.
 */

#ifndef SMARTKV_FILESYSTEM_H
#define SMARTKV_FILESYSTEM_H

#include <cstddef>
#include <cstdint>

#include "smartkv/Types.h"

#if defined(SKV_HAS_ARDUINO)
#  include <FS.h>
#endif

namespace smartkv {

/**
 * @brief Portable file access modes mapped cleanly to underlying filesystem APIs.
 */
enum class FileMode : uint8_t {
    Read = 0,          /**< Open existing file for reading ("r"). */
    WriteTruncate = 1, /**< Create or truncate file for writing ("w"). */
    Append = 2,        /**< Open or create file for appending ("a"). */
    ReadWrite = 3      /**< Open existing file for reading and writing without truncation ("r+"). */
};

/**
 * @brief Seek origin compatible with standard POSIX / Arduino SeekMode values.
 */
enum class FileSeek : uint8_t {
    Set = 0, /**< Offset from beginning of file. */
    Cur = 1, /**< Offset relative to current position. */
    End = 2  /**< Offset relative to end of file. */
};

/**
 * @brief Abstract file handle returned by IFilesystem::open().
 */
class IFile {
public:
    virtual ~IFile() = default;

    /** @brief Reads up to @p len bytes into @p buffer. Returns number of bytes read. */
    virtual size_t read(uint8_t* buffer, size_t len) noexcept = 0;

    /** @brief Writes @p len bytes from @p buffer. Returns number of bytes written. */
    virtual size_t write(const uint8_t* buffer, size_t len) noexcept = 0;

    /** @brief Seeks to @p offset relative to @p origin. Returns true on success. */
    virtual bool seek(uint32_t offset, FileSeek origin = FileSeek::Set) noexcept = 0;

    /** @brief Returns current read/write byte position. */
    virtual uint32_t position() noexcept = 0;

    /** @brief Returns total file size in bytes. */
    virtual uint32_t size() noexcept = 0;

    /** @brief Flushes buffered writes to the underlying storage backend. */
    virtual bool flush() noexcept = 0;

    /** @brief Returns true if the handle is currently open and valid. */
    virtual bool isOpen() const noexcept = 0;
};

/**
 * @brief Abstract filesystem backend interface consumed by SmartKV StorageEngine & Logger.
 */
class IFilesystem {
public:
    virtual ~IFilesystem() = default;

    /** @brief Opens @p path with @p mode. Returns nullptr on failure. */
    virtual IFile* open(const char* path, FileMode mode) noexcept = 0;

    /** @brief Closes and releases a handle previously obtained from open(). */
    virtual void close(IFile* file) noexcept = 0;

    /** @brief Returns true if @p path exists. */
    virtual bool exists(const char* path) noexcept = 0;

    /** @brief Removes the file at @p path. Returns true on success. */
    virtual bool remove(const char* path) noexcept = 0;

    /** @brief Renames @p from to @p to. Returns true on success. */
    virtual bool rename(const char* from, const char* to) noexcept = 0;

    /** @brief Ensures directory @p path exists (best effort). Returns true on success or if exists. */
    virtual bool mkdir(const char* path) noexcept = 0;

    /** @brief Returns backend name for diagnostics (e.g. "LittleFS"). */
    virtual const char* name() const noexcept = 0;
};

#if defined(SKV_HAS_ARDUINO)

#ifndef SKV_MAX_OPEN_HANDLES
#  define SKV_MAX_OPEN_HANDLES 4
#endif

/**
 * @brief Zero-heap-allocation Arduino fs::FS adapter (supports LittleFS on ESP8266 and ESP32).
 *
 * Uses a tiny fixed pool of file handle slots (SKV_MAX_OPEN_HANDLES) so open()/close() never
 * fragment the heap. The caller owns the passed fs::FS reference and must keep it alive.
 */
class ArduinoFSAdapter final : public IFilesystem {
public:
    static constexpr uint8_t kMaxOpenHandles = SKV_MAX_OPEN_HANDLES;
    static_assert(kMaxOpenHandles <= 8u, "SKV_MAX_OPEN_HANDLES must be <= 8 for uint8_t bitmask");

    /**
     * @brief Constructs an adapter wrapping an initialized Arduino filesystem (e.g. LittleFS).
     * @param fs   Reference to caller-owned mounted fs::FS instance.
     * @param name Optional human-readable backend label.
     */
    explicit ArduinoFSAdapter(fs::FS& fs, const char* name = "LittleFS") noexcept
        : fs_(fs), name_(name) {}

    IFile* open(const char* path, FileMode mode) noexcept override {
        if (path == nullptr || path[0] == '\0') {
            return nullptr;
        }
        int8_t slot = -1;
        for (uint8_t i = 0; i < kMaxOpenHandles; ++i) {
            if ((inUseMask_ & static_cast<uint8_t>(1u << i)) == 0u) {
                slot = static_cast<int8_t>(i);
                break;
            }
        }
        if (slot < 0) {
            return nullptr;
        }

        const char* modeStr = toModeString(mode);
        File f = fs_.open(path, modeStr);
        if (!f) {
            return nullptr;
        }
        handles_[slot].reset(f);
        inUseMask_ |= static_cast<uint8_t>(1u << slot);
        return &handles_[slot];
    }

    void close(IFile* file) noexcept override {
        if (file == nullptr) {
            return;
        }
        for (uint8_t i = 0; i < kMaxOpenHandles; ++i) {
            const uint8_t bit = static_cast<uint8_t>(1u << i);
            if (&handles_[i] == file && (inUseMask_ & bit) != 0u) {
                handles_[i].closeFile();
                inUseMask_ &= static_cast<uint8_t>(~bit);
                return;
            }
        }
    }

    bool exists(const char* path) noexcept override {
        return (path != nullptr) && fs_.exists(path);
    }

    bool remove(const char* path) noexcept override {
        return (path != nullptr) && fs_.remove(path);
    }

    bool rename(const char* from, const char* to) noexcept override {
        if (from == nullptr || to == nullptr) {
            return false;
        }
        // ESP32 LittleFS fails rename if destination exists; remove only after caller expects overwrite.
        return fs_.rename(from, to);
    }

    bool mkdir(const char* path) noexcept override {
        if (path == nullptr || path[0] == '\0') {
            return false;
        }
        if (fs_.exists(path)) {
            return true;
        }
        return fs_.mkdir(path);
    }

    const char* name() const noexcept override {
        return name_;
    }

private:
    class ArduinoFile final : public IFile {
    public:
        void reset(File& f) noexcept {
            file_ = f;
            open_ = true;
        }
        void closeFile() noexcept {
            if (open_) {
                file_.close();
                open_ = false;
            }
        }
        size_t read(uint8_t* buffer, size_t len) noexcept override {
            if (!open_ || buffer == nullptr || len == 0) {
                return 0;
            }
            const int n = file_.read(buffer, len);
            return (n > 0) ? static_cast<size_t>(n) : 0;
        }
        size_t write(const uint8_t* buffer, size_t len) noexcept override {
            if (!open_ || buffer == nullptr || len == 0) {
                return 0;
            }
            return file_.write(buffer, len);
        }
        bool seek(uint32_t offset, FileSeek origin) noexcept override {
            if (!open_) {
                return false;
            }
            SeekMode sm = SeekSet;
            if (origin == FileSeek::Cur) sm = SeekCur;
            else if (origin == FileSeek::End) sm = SeekEnd;
            return file_.seek(offset, sm);
        }
        uint32_t position() noexcept override {
            return open_ ? static_cast<uint32_t>(file_.position()) : 0;
        }
        uint32_t size() noexcept override {
            return open_ ? static_cast<uint32_t>(file_.size()) : 0;
        }
        bool flush() noexcept override {
            if (!open_) {
                return false;
            }
            file_.flush();
            return true;
        }
        bool isOpen() const noexcept override {
            return open_ && static_cast<bool>(file_);
        }

    private:
        File file_{};
        bool open_ = false;
    };

    static const char* toModeString(FileMode mode) noexcept {
        switch (mode) {
            case FileMode::Read:          return "r";
            case FileMode::WriteTruncate: return "w";
            case FileMode::Append:        return "a";
            case FileMode::ReadWrite:     return "r+";
            default:                      return "r";
        }
    }

    fs::FS& fs_;
    const char* name_;
    ArduinoFile handles_[kMaxOpenHandles]{};
    uint8_t inUseMask_ = 0u; /**< 1 bit per handle slot (replaces bool[kMaxOpenHandles]). */
};

/** @brief Convenience alias emphasizing LittleFS as the primary supported backend. */
using LittleFSAdapter = ArduinoFSAdapter;

#endif // SKV_HAS_ARDUINO

} // namespace smartkv

#endif // SMARTKV_FILESYSTEM_H
