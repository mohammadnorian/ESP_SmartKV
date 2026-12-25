/**
 * @file MockFilesystem.h
 * @brief In-memory IFilesystem implementation with optional fault injection for unit tests.
 */

#ifndef SMARTKV_MOCK_FILESYSTEM_H
#define SMARTKV_MOCK_FILESYSTEM_H

#include <algorithm>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "smartkv/Filesystem.h"

namespace smartkv_test {

class MockFilesystem final : public smartkv::IFilesystem {
public:
    bool failNextWrite = false;
    bool failNextRename = false;

    smartkv::IFile* open(const char* path, smartkv::FileMode mode) noexcept override {
        if (path == nullptr || path[0] == '\0') {
            return nullptr;
        }
        std::string p(path);
        if (mode == smartkv::FileMode::Read) {
            auto it = files_.find(p);
            if (it == files_.end()) {
                return nullptr;
            }
            return new MockFile(it->second, 0, true);
        }
        if (mode == smartkv::FileMode::WriteTruncate) {
            auto& data = files_[p];
            data.clear();
            return new MockFile(data, 0, false);
        }
        if (mode == smartkv::FileMode::Append) {
            auto& data = files_[p];
            return new MockFile(data, data.size(), false);
        }
        auto it = files_.find(p);
        if (it == files_.end()) {
            return nullptr;
        }
        return new MockFile(it->second, 0, false);
    }

    void close(smartkv::IFile* file) noexcept override {
        delete file;
    }

    bool exists(const char* path) noexcept override {
        return path != nullptr && files_.find(path) != files_.end();
    }

    bool remove(const char* path) noexcept override {
        if (path == nullptr) return false;
        return files_.erase(path) > 0;
    }

    bool rename(const char* from, const char* to) noexcept override {
        if (failNextRename) {
            failNextRename = false;
            return false;
        }
        if (from == nullptr || to == nullptr) return false;
        auto it = files_.find(from);
        if (it == files_.end()) return false;
        files_[to] = std::move(it->second);
        files_.erase(it);
        return true;
    }

    bool mkdir(const char*) noexcept override {
        return true;
    }

    const char* name() const noexcept override {
        return "MockFS";
    }

    // Fault-injection helpers for recovery tests.
    std::vector<uint8_t>* rawFile(const std::string& path) noexcept {
        auto it = files_.find(path);
        return (it != files_.end()) ? &it->second : nullptr;
    }

    void resetAll() noexcept {
        files_.clear();
    }

private:
    class MockFile final : public smartkv::IFile {
    public:
        MockFile(std::vector<uint8_t>& buf, size_t pos, bool readOnly) noexcept
            : buf_(buf), pos_(pos), readOnly_(readOnly) {}

        size_t read(uint8_t* dst, size_t len) noexcept override {
            if (pos_ >= buf_.size() || dst == nullptr) return 0;
            const size_t avail = std::min(len, buf_.size() - pos_);
            std::memcpy(dst, buf_.data() + pos_, avail);
            pos_ += avail;
            return avail;
        }

        size_t write(const uint8_t* src, size_t len) noexcept override {
            if (readOnly_ || src == nullptr) return 0;
            if (pos_ + len > buf_.size()) {
                buf_.resize(pos_ + len);
            }
            std::memcpy(buf_.data() + pos_, src, len);
            pos_ += len;
            return len;
        }

        bool seek(uint32_t offset, smartkv::FileSeek origin) noexcept override {
            size_t target = 0;
            if (origin == smartkv::FileSeek::Set) target = offset;
            else if (origin == smartkv::FileSeek::Cur) target = pos_ + offset;
            else target = buf_.size() + offset;
            if (target > buf_.size()) return false;
            pos_ = target;
            return true;
        }

        uint32_t position() noexcept override { return static_cast<uint32_t>(pos_); }
        uint32_t size() noexcept override { return static_cast<uint32_t>(buf_.size()); }
        bool flush() noexcept override { return true; }
        bool isOpen() const noexcept override { return true; }

    private:
        std::vector<uint8_t>& buf_;
        size_t pos_;
        bool readOnly_;
    };

    std::map<std::string, std::vector<uint8_t>> files_;
};

} // namespace smartkv_test

#endif // SMARTKV_MOCK_FILESYSTEM_H
