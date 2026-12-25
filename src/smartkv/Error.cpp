/**
 * @file Error.cpp
 * @brief Implementation of SmartKV std::error_category and static error messages.
 */

#include "smartkv/Error.h"

#if defined(SKV_TARGET_ESP8266) && defined(SKV_HAS_ARDUINO)
#  include <pgmspace.h>
#  define SKV_ERR_PGM 1
#  define SKV_ERR_STR(s) PSTR(s)
#else
#  define SKV_ERR_PGM 0
#  define SKV_ERR_STR(s) (s)
#endif

namespace smartkv {

const char* errorMessage(ErrorCode code) noexcept {
    const char* raw = nullptr;
    switch (code) {
        case ErrorCode::Success:                   raw = SKV_ERR_STR("Success"); break;
        case ErrorCode::InvalidArgument:           raw = SKV_ERR_STR("Invalid argument"); break;
        case ErrorCode::NotInitialized:            raw = SKV_ERR_STR("Engine not initialized"); break;
        case ErrorCode::AlreadyInitialized:        raw = SKV_ERR_STR("Engine already initialized"); break;
        case ErrorCode::Busy:                      raw = SKV_ERR_STR("Engine busy"); break;
        case ErrorCode::UnsupportedOperation:      raw = SKV_ERR_STR("Unsupported operation"); break;
        case ErrorCode::ReadOnly:                  raw = SKV_ERR_STR("Storage opened in read-only mode"); break;

        case ErrorCode::KeyNotFound:               raw = SKV_ERR_STR("Key not found"); break;
        case ErrorCode::KeyAlreadyExists:          raw = SKV_ERR_STR("Key already exists"); break;
        case ErrorCode::InvalidKey:                raw = SKV_ERR_STR("Invalid key"); break;
        case ErrorCode::KeyTooLong:                raw = SKV_ERR_STR("Key exceeds maximum length"); break;

        case ErrorCode::ValueTooLarge:             raw = SKV_ERR_STR("Value exceeds maximum size"); break;
        case ErrorCode::TypeMismatch:              raw = SKV_ERR_STR("Stored type mismatch"); break;
        case ErrorCode::SerializationFailed:       raw = SKV_ERR_STR("Serialization failed"); break;
        case ErrorCode::DeserializationFailed:     raw = SKV_ERR_STR("Deserialization failed"); break;
        case ErrorCode::BufferTooSmall:            raw = SKV_ERR_STR("Output buffer too small"); break;
        case ErrorCode::UnsupportedType:           raw = SKV_ERR_STR("Unsupported data type"); break;

        case ErrorCode::OutOfMemory:               raw = SKV_ERR_STR("Out of memory"); break;
        case ErrorCode::IndexMemoryLimitReached:   raw = SKV_ERR_STR("Index memory limit reached"); break;
        case ErrorCode::CacheMemoryLimitReached:   raw = SKV_ERR_STR("Cache memory limit reached"); break;
        case ErrorCode::AllocationFailed:          raw = SKV_ERR_STR("Internal allocation failed"); break;
        case ErrorCode::IndexCapacityReached:      raw = SKV_ERR_STR("Index capacity reached"); break;

        case ErrorCode::FilesystemUnavailable:     raw = SKV_ERR_STR("Filesystem unavailable"); break;
        case ErrorCode::FileOpenFailed:            raw = SKV_ERR_STR("File open failed"); break;
        case ErrorCode::FileReadFailed:            raw = SKV_ERR_STR("File read failed"); break;
        case ErrorCode::FileWriteFailed:           raw = SKV_ERR_STR("File write failed"); break;
        case ErrorCode::FileSeekFailed:            raw = SKV_ERR_STR("File seek failed"); break;
        case ErrorCode::FileFlushFailed:           raw = SKV_ERR_STR("File flush failed"); break;
        case ErrorCode::FileRenameFailed:          raw = SKV_ERR_STR("File rename failed"); break;
        case ErrorCode::FileRemoveFailed:          raw = SKV_ERR_STR("File remove failed"); break;

        case ErrorCode::InvalidRecord:             raw = SKV_ERR_STR("Invalid record header"); break;
        case ErrorCode::CorruptedStorage:          raw = SKV_ERR_STR("Corrupted storage data"); break;
        case ErrorCode::ChecksumMismatch:          raw = SKV_ERR_STR("Record checksum mismatch"); break;
        case ErrorCode::IncompleteRecord:          raw = SKV_ERR_STR("Incomplete record"); break;
        case ErrorCode::UnsupportedFormatVersion:  raw = SKV_ERR_STR("Unsupported format version"); break;
        case ErrorCode::SequenceConflict:          raw = SKV_ERR_STR("Record sequence conflict"); break;
        case ErrorCode::CompactionFailed:          raw = SKV_ERR_STR("Compaction failed"); break;
        case ErrorCode::CheckpointInvalid:         raw = SKV_ERR_STR("Checkpoint invalid"); break;
        case ErrorCode::RecoveryFailed:            raw = SKV_ERR_STR("Storage recovery failed"); break;
        case ErrorCode::LogFull:                   raw = SKV_ERR_STR("Storage log size limit reached"); break;

        case ErrorCode::CacheUnavailable:          raw = SKV_ERR_STR("Cache unavailable"); break;
        case ErrorCode::CacheCapacityReached:      raw = SKV_ERR_STR("Cache capacity reached"); break;
        case ErrorCode::CacheAllocationFailed:     raw = SKV_ERR_STR("Cache allocation failed"); break;

        case ErrorCode::InvalidConfiguration:      raw = SKV_ERR_STR("Invalid configuration"); break;
        case ErrorCode::InvalidMemoryBudget:       raw = SKV_ERR_STR("Invalid memory budget"); break;
        case ErrorCode::InvalidCacheConfiguration: raw = SKV_ERR_STR("Invalid cache configuration"); break;
        case ErrorCode::InvalidIndexConfiguration: raw = SKV_ERR_STR("Invalid index configuration"); break;

        case ErrorCode::LoggingUnavailable:        raw = SKV_ERR_STR("Logging unavailable"); break;
        case ErrorCode::DiagnosticWriteFailed:     raw = SKV_ERR_STR("Diagnostic log write failed"); break;
        case ErrorCode::LogRotationFailed:         raw = SKV_ERR_STR("Diagnostic log rotation failed"); break;

        default:                                   raw = SKV_ERR_STR("Unknown SmartKV error"); break;
    }

#if SKV_ERR_PGM
    // Safely copy from PROGMEM into a single 40 B DRAM buffer so %s / Serial.printf never triggers Exception 9.
    static char ramBuf[40];
    strncpy_P(ramBuf, raw, sizeof(ramBuf) - 1u);
    ramBuf[sizeof(ramBuf) - 1u] = '\0';
    return ramBuf;
#else
    return raw;
#endif
}

ErrorDomain errorDomain(ErrorCode code) noexcept {
    const uint8_t v = static_cast<uint8_t>(code);
    if (v >= 80) return ErrorDomain::Diagnostics;
    if (v >= 70) return ErrorDomain::Configuration;
    if (v >= 50 && v < 65) return ErrorDomain::Storage;
    if (v >= 40 && v < 50) return ErrorDomain::Filesystem;
    if (v >= 20 && v < 30) return ErrorDomain::Serialization;
    return ErrorDomain::General;
}

const char* SmartKVErrorCategory::name() const noexcept {
    return "smartkv";
}

std::string SmartKVErrorCategory::message(int condition) const {
    return std::string(errorMessage(static_cast<ErrorCode>(condition)));
}

const std::error_category& smartkvCategory() noexcept {
    static const SmartKVErrorCategory instance{};
    return instance;
}

const char* staticErrorMessage(const std::error_code& ec) noexcept {
    if (!ec) {
        return "Success";
    }
    if (ec.category() == smartkvCategory()) {
        return errorMessage(static_cast<ErrorCode>(ec.value()));
    }
    return "External error";
}

namespace {

struct ErrorHookState {
    ErrorCallback callback = nullptr;
    void* userData = nullptr;
    std::error_code lastError{};
    uint32_t count = 0;
    bool inCallback = false; /**< Prevents infinite recursion if user callback triggers another error. */

    static ErrorHookState& instance() noexcept {
        static ErrorHookState state{};
        return state;
    }
};

} // namespace

void setGlobalErrorCallback(ErrorCallback cb, void* userData) noexcept {
    ErrorHookState& s = ErrorHookState::instance();
    s.callback = cb;
    s.userData = userData;
}

void reportError(const std::error_code& ec,
                 ModuleId module,
                 const char* context,
                 const char* key,
                 const char* baseDir,
                 ErrorCallback handleCallback,
                 void* handleUserData) noexcept {
    if (!ec) {
        return;
    }
    ErrorHookState& s = ErrorHookState::instance();
    s.lastError = ec;
    ++s.count;

    if (s.inCallback) {
        return;
    }

    const ErrorCallback targetCb = (handleCallback != nullptr) ? handleCallback : s.callback;
    void* targetData = (handleCallback != nullptr) ? handleUserData : s.userData;
    if (targetCb == nullptr) {
        return;
    }

    ErrorEvent event{};
    event.code = ec;
    event.module = module;
    event.context = (context != nullptr) ? context : "";
    event.key = key;
    event.baseDir = baseDir;

    s.inCallback = true;
    targetCb(event, targetData);
    s.inCallback = false;
}

std::error_code lastReportedError() noexcept {
    return ErrorHookState::instance().lastError;
}

uint32_t reportedErrorCount() noexcept {
    return ErrorHookState::instance().count;
}

void clearReportedErrors() noexcept {
    ErrorHookState& s = ErrorHookState::instance();
    s.lastError = std::error_code{};
    s.count = 0;
}

} // namespace smartkv
