/**
 * @file Error.h
 * @brief Standardized std::error_code error taxonomy for SmartKV.
 *
 * Provides stable error enumerations across five logical categories (Storage, Filesystem,
 * Serialization, Configuration, Diagnostics) unified under SmartKV error categories with
 * allocation-free static descriptions for embedded hot paths.
 *
 * @note Avoid calling std::error_code::message() in RAM-sensitive hot paths because it
 *       returns std::string and may allocate on the heap. Use errorMessage(ErrorCode)
 *       or staticErrorMessage(const std::error_code&) instead.
 */

#ifndef SMARTKV_ERROR_H
#define SMARTKV_ERROR_H

#include <cstdint>
#include <string>
#include <system_error>
#include <type_traits>

#include "smartkv/Types.h"

namespace smartkv {

/**
 * @brief Stable, numeric error codes returned by all SmartKV public APIs.
 *
 * Numeric ranges are grouped logically to preserve stability across releases:
 * - 0: Success
 * - 1..9: General errors
 * - 10..19: Key errors
 * - 20..29: Value & serialization errors
 * - 30..39: Memory & index budget errors
 * - 40..49: Filesystem errors
 * - 50..64: Storage, integrity & recovery errors
 * - 65..69: Cache errors
 * - 70..79: Configuration errors
 * - 80..89: Diagnostic & logging errors
 */
enum class ErrorCode : uint8_t {
    // Success
    Success = 0,

    // General (1..9)
    InvalidArgument = 1,
    NotInitialized = 2,
    AlreadyInitialized = 3,
    Busy = 4,
    UnsupportedOperation = 5,
    ReadOnly = 6,

    // Key (10..19)
    KeyNotFound = 10,
    KeyAlreadyExists = 11,
    InvalidKey = 12,
    KeyTooLong = 13,

    // Value & Serialization (20..29)
    ValueTooLarge = 20,
    TypeMismatch = 21,
    SerializationFailed = 22,
    DeserializationFailed = 23,
    BufferTooSmall = 24,
    UnsupportedType = 25,

    // Memory & Index (30..39)
    OutOfMemory = 30,
    IndexMemoryLimitReached = 31,
    CacheMemoryLimitReached = 32,
    AllocationFailed = 33,
    IndexCapacityReached = 34,

    // Filesystem (40..49)
    FilesystemUnavailable = 40,
    FileOpenFailed = 41,
    FileReadFailed = 42,
    FileWriteFailed = 43,
    FileSeekFailed = 44,
    FileFlushFailed = 45,
    FileRenameFailed = 46,
    FileRemoveFailed = 47,

    // Storage & Recovery (50..64)
    InvalidRecord = 50,
    CorruptedStorage = 51,
    ChecksumMismatch = 52,
    IncompleteRecord = 53,
    UnsupportedFormatVersion = 54,
    SequenceConflict = 55,
    CompactionFailed = 56,
    CheckpointInvalid = 57,
    RecoveryFailed = 58,
    LogFull = 59,

    // Cache (65..69)
    CacheUnavailable = 65,
    CacheCapacityReached = 66,
    CacheAllocationFailed = 67,

    // Configuration (70..79)
    InvalidConfiguration = 70,
    InvalidMemoryBudget = 71,
    InvalidCacheConfiguration = 72,
    InvalidIndexConfiguration = 73,

    // Diagnostics & Logging (80..89)
    LoggingUnavailable = 80,
    DiagnosticWriteFailed = 81,
    LogRotationFailed = 82
};

/**
 * @brief Logical error domain category identifier.
 */
enum class ErrorDomain : uint8_t {
    General = 0,
    Filesystem = 1,
    Storage = 2,
    Serialization = 3,
    Configuration = 4,
    Diagnostics = 5
};

/**
 * @brief Custom std::error_category implementation for SmartKV errors.
 */
class SmartKVErrorCategory final : public std::error_category {
public:
    const char* name() const noexcept override;
    std::string message(int condition) const override;
};

/**
 * @brief Returns the singleton SmartKV std::error_category instance.
 */
const std::error_category& smartkvCategory() noexcept;

/**
 * @brief Converts a smartkv::ErrorCode into a std::error_code.
 */
inline std::error_code make_error_code(ErrorCode code) noexcept {
    return std::error_code(static_cast<int>(code), smartkvCategory());
}

/**
 * @brief Allocation-free static ASCII description of @p code.
 * @return Null-terminated string stored in ROM/flash (never null).
 */
const char* errorMessage(ErrorCode code) noexcept;

/**
 * @brief Allocation-free static ASCII description for any std::error_code.
 * @return Static message for SmartKV errors; fallback string for external categories.
 */
const char* staticErrorMessage(const std::error_code& ec) noexcept;

/**
 * @brief Returns the logical domain grouping for @p code.
 */
ErrorDomain errorDomain(ErrorCode code) noexcept;

/**
 * @brief Returns true if @p ec belongs to SmartKV and equals @p code.
 */
inline bool isError(const std::error_code& ec, ErrorCode code) noexcept {
    return ec.category() == smartkvCategory() && ec.value() == static_cast<int>(code);
}

/**
 * @brief Returns a cleared (success) std::error_code.
 */
inline std::error_code ok() noexcept {
    return std::error_code{};
}

// ---------------------------------------------------------------------------
// Dedicated zero-allocation error notification hook (reentrancy-safe)
// ---------------------------------------------------------------------------

/**
 * @brief Compact snapshot describing an error event dispatched to ErrorCallback.
 * @note Never contains sensitive user values or payloads.
 */
struct ErrorEvent {
    std::error_code code{};           /**< Standardized error code. */
    ModuleId module = ModuleId::Core; /**< Subsystem where the error occurred. */
    const char* context = nullptr;    /**< Static ASCII operation label (never null when dispatched). */
    const char* key = nullptr;        /**< Optional key name involved (may be nullptr). */
    const char* baseDir = nullptr;    /**< Optional mount directory involved (may be nullptr). */
};

/**
 * @brief User-supplied callback invoked whenever SmartKV encounters an error.
 */
using ErrorCallback = void (*)(const ErrorEvent& event, void* userData);

/**
 * @brief Registers a global fallback error callback (invoked when a handle has no custom one).
 */
void setGlobalErrorCallback(ErrorCallback cb, void* userData = nullptr) noexcept;

/**
 * @brief Dispatches an error event safely (with explicit reentrancy guard).
 */
void reportError(const std::error_code& ec,
                 ModuleId module,
                 const char* context,
                 const char* key = nullptr,
                 const char* baseDir = nullptr,
                 ErrorCallback handleCallback = nullptr,
                 void* handleUserData = nullptr) noexcept;

/** @brief Returns the last error code reported globally through reportError(). */
std::error_code lastReportedError() noexcept;

/** @brief Returns the total count of errors reported globally since boot/reset. */
uint32_t reportedErrorCount() noexcept;

/** @brief Resets the global last error and error counter. */
void clearReportedErrors() noexcept;

} // namespace smartkv

namespace std {
/**
 * @brief Enables implicit conversion from smartkv::ErrorCode to std::error_code.
 */
template <>
struct is_error_code_enum<smartkv::ErrorCode> : true_type {};
} // namespace std

#endif // SMARTKV_ERROR_H
