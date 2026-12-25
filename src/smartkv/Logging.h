/**
 * @file Logging.h
 * @brief Lightweight portable ESP32-style logging with optional compile-time persistent flash logs.
 *
 * By default (SKV_ENABLE_PERSISTENT_LOG == 0), only low-RAM console logging (ESP-IDF esp_log.h
 * on ESP32, Print* or Serial or custom callback on ESP8266, stderr on native) is compiled in.
 * Define -DSKV_ENABLE_PERSISTENT_LOG=1 in platformio.ini to enable the bounded rotating
 * persistent text log on flash.
 *
 * Exposes ESP-IDF compatible severity levels and macros:
 * - SKV_LOGE(tag, fmt, ...)
 * - SKV_LOGW(tag, fmt, ...)
 * - SKV_LOGI(tag, fmt, ...)
 * - SKV_LOGD(tag, fmt, ...)
 * - SKV_LOGV(tag, fmt, ...)
 */

#ifndef SMARTKV_LOGGING_H
#define SMARTKV_LOGGING_H

#include <cstdarg>
#include <cstddef>
#include <cstdint>

#include "smartkv/Error.h"
#include "smartkv/Types.h"

#if defined(SKV_TARGET_ESP32) && defined(__has_include)
#  if __has_include(<esp_log.h>)
#    include <esp_log.h>
#    define SKV_USE_ESP_IDF_LOG 1
#  endif
#endif

#if defined(SKV_HAS_ARDUINO)
class Print;
#endif

/**
 * @brief Flash-resident string helper for ESP8266 (stores log format strings in PROGMEM instead of DRAM).
 *        Expands to a zero-cost literal on ESP32 (where .rodata already resides in Flash) and native.
 */
#if defined(SKV_TARGET_ESP8266) && defined(SKV_HAS_ARDUINO)
#  include <pgmspace.h>
#  define SKV_PSTR(s) PSTR(s)
#  define SKV_USE_PGM_FMT 1
#else
#  define SKV_PSTR(s) (s)
#  define SKV_USE_PGM_FMT 0
#endif

/**
 * @brief Compile-time switch for persistent rotating text logs on flash.
 *
 * Defaults to 0 (console/Serial only) to minimize RAM and Flash usage on ESP8266.
 * Set -DSKV_ENABLE_PERSISTENT_LOG=1 in build_flags to include persistent flash logging.
 */
#ifndef SKV_ENABLE_PERSISTENT_LOG
#  define SKV_ENABLE_PERSISTENT_LOG 0
#endif

// ---------------------------------------------------------------------------
// Compile-time log verbosity ceiling (matches ESP-IDF ESP_LOG_* numbering)
// ---------------------------------------------------------------------------
#ifndef SKV_LOG_LEVEL
#  if defined(CORE_DEBUG_LEVEL)
#    define SKV_LOG_LEVEL CORE_DEBUG_LEVEL
#  elif defined(DEBUG_ESP_PORT)
#    define SKV_LOG_LEVEL 4
#  else
#    define SKV_LOG_LEVEL 3
#  endif
#endif

/** @brief Fixed stack formatting buffer size for a single log message (no heap allocation). */
#ifndef SKV_LOG_BUFFER_SIZE
#  define SKV_LOG_BUFFER_SIZE 128
#endif

namespace smartkv {

class IFilesystem;

/**
 * @brief Severity levels matching ESP-IDF esp_log_level_t values.
 */
enum class LogLevel : uint8_t {
    Off = 0,     /**< Disable all log output. */
    Error = 1,   /**< Critical/error conditions. */
    Warn = 2,    /**< Warning conditions and recoverable anomalies. */
    Info = 3,    /**< Normal lifecycle events. */
    Debug = 4,   /**< Detailed operational diagnostics. */
    Verbose = 5  /**< High-volume trace diagnostics. */
};

#if SKV_ENABLE_PERSISTENT_LOG
/**
 * @brief Persistent diagnostic log flush policy (available when SKV_ENABLE_PERSISTENT_LOG == 1).
 */
enum class LogFlushPolicy : uint8_t {
    Buffered = 0,      /**< Flush when buffer fills or on explicit flush(). */
    FlushOnError = 1,  /**< Batch normal entries; flush immediately on Error level. */
    FlushAlways = 2    /**< Flush after every persisted entry (highest flash wear). */
};
#endif

/**
 * @brief Custom console output callback supplied by the application.
 */
using LogCallback = void (*)(LogLevel level, const char* tag, const char* message, void* userData);

/**
 * @brief Optional wall-clock timestamp callback supplied by the application.
 */
using TimestampCallback = bool (*)(char* outBuffer, size_t outSize, void* userData);

/**
 * @brief Lightweight configuration for SmartKV logging.
 *
 * When SKV_ENABLE_PERSISTENT_LOG == 0, persistent file fields are omitted completely to save RAM
 * inside Logger, every SmartKV handle, and every SharedMount.
 */
struct LogConfig {
    LogCallback consoleCallback;              /**< Optional custom output sink. */
    void* consoleCallbackData;                /**< Opaque pointer passed to consoleCallback. */
    TimestampCallback timestampCallback;      /**< Optional wall-clock formatter. */
    void* timestampCallbackData;              /**< Opaque pointer passed to timestampCallback. */
#if defined(SKV_HAS_ARDUINO)
    Print* serialPort;                        /**< Optional Arduino Print* (e.g. &Serial on ESP8266). */
#endif
#if SKV_ENABLE_PERSISTENT_LOG
    const char* persistentPath;               /**< Dedicated diagnostic file path. */
    uint32_t maxLogFileSize;                  /**< Max byte size per persistent log file. */
    uint16_t flushEveryEntries;               /**< Batch threshold before auto-flushing file log. */
    uint8_t maxLogFiles;                      /**< Total rotated generations (active + backups). */
#endif
    bool enabled : 1;                         /**< Master enable switch. */
    bool useUptimeTimestamp : 1;              /**< Prefix entries with uptime milliseconds. */
    LogLevel consoleLevel : 3;                /**< Console severity (0..5 -> 3 bits). */
#if SKV_ENABLE_PERSISTENT_LOG
    LogLevel persistentLevel : 3;             /**< Persistent log severity (0..5 -> 3 bits). */
    bool persistentEnabled : 1;               /**< Enable bounded persistent text log on flash. */
    bool flushOnError : 1;                    /**< Force flush on Error entries in persistent log. */
    LogFlushPolicy flushPolicy : 2;           /**< Flush strategy (0..2 -> 2 bits). */
#endif

    LogConfig() noexcept
        : consoleCallback(nullptr),
          consoleCallbackData(nullptr),
          timestampCallback(nullptr),
          timestampCallbackData(nullptr),
#if defined(SKV_HAS_ARDUINO)
          serialPort(nullptr),
#endif
#if SKV_ENABLE_PERSISTENT_LOG
          persistentPath("/smartkv_diag.log"),
          maxLogFileSize(4096u),
          flushEveryEntries(8u),
          maxLogFiles(2u),
#endif
          enabled(true),
          useUptimeTimestamp(true),
          consoleLevel(LogLevel::Info)
#if SKV_ENABLE_PERSISTENT_LOG
          ,
          persistentLevel(LogLevel::Warn),
          persistentEnabled(false),
          flushOnError(true),
          flushPolicy(LogFlushPolicy::FlushOnError)
#endif
    {}
};

/**
 * @brief Returns the single-letter severity character matching ESP32 format ('E','W','I','D','V').
 */
char logLevelChar(LogLevel level) noexcept;

/**
 * @brief Portable multi-level logger.
 *
 * Default build (SKV_ENABLE_PERSISTENT_LOG == 0): console, Serial, or esp_log only — minimal RAM & Flash.
 * Opt-in build (SKV_ENABLE_PERSISTENT_LOG == 1): adds bounded rotating flash text logging with
 * reentrancy protection.
 */
class Logger {
public:
    Logger() noexcept;

    std::error_code configure(const LogConfig& config) noexcept;
    void setConsoleLevel(LogLevel level) noexcept;
    void setModuleLevel(ModuleId module, LogLevel level) noexcept;
    void clearModuleLevel(ModuleId module) noexcept;
    void setEnabled(bool enabled) noexcept;

    LogLevel consoleLevel() const noexcept { return config_.consoleLevel; }
    bool isEnabled() const noexcept { return config_.enabled; }

    bool shouldLog(LogLevel level, ModuleId module) const noexcept;
    void log(LogLevel level, ModuleId module, const char* tag, const char* fmt, ...) noexcept;
    void log_P(LogLevel level, ModuleId module, const char* tag, const char* fmt_p, ...) noexcept;
    void vlog(LogLevel level, ModuleId module, const char* tag, const char* fmt, va_list args) noexcept;
    void vlog_P(LogLevel level, ModuleId module, const char* tag, const char* fmt_p, va_list args) noexcept;
    void logError(LogLevel level, ModuleId module, const char* tag,
                  const std::error_code& ec, const char* context) noexcept;

#if SKV_ENABLE_PERSISTENT_LOG
    void attachFilesystem(IFilesystem* fs) noexcept;
    void setPersistentLevel(LogLevel level) noexcept;
    void setPersistentEnabled(bool enabled) noexcept;
    LogLevel persistentLevel() const noexcept { return config_.persistentLevel; }
    std::error_code flushPersistent() noexcept;
    std::error_code rotatePersistent() noexcept;
    DiagnosticsStats stats() const noexcept { return stats_; }
    void resetStats() noexcept { stats_ = DiagnosticsStats{}; }
#else
    // Zero-cost inline stubs when persistent flash logging is compiled out.
    void attachFilesystem(IFilesystem*) noexcept {}
    void setPersistentLevel(LogLevel) noexcept {}
    void setPersistentEnabled(bool) noexcept {}
    LogLevel persistentLevel() const noexcept { return LogLevel::Off; }
    std::error_code flushPersistent() noexcept { return ok(); }
    std::error_code rotatePersistent() noexcept { return make_error_code(ErrorCode::UnsupportedOperation); }
    DiagnosticsStats stats() const noexcept { return DiagnosticsStats{}; }
    void resetStats() noexcept {}
#endif

    static Logger& instance() noexcept;

private:
    bool allowsLevel(LogLevel msgLevel, LogLevel configuredLevel, ModuleId module) const noexcept;
    void writeConsole(LogLevel level, const char* tag, const char* message) noexcept;
    void formatTimestamp(char* out, size_t outSize) const noexcept;

#if SKV_ENABLE_PERSISTENT_LOG
    void writePersistent(LogLevel level, const char* tag, const char* message,
                         const std::error_code* ec) noexcept;
    std::error_code performRotationLocked() noexcept;
#endif

    LogConfig config_{};
    /** @brief Packed per-module state: bits [2:0] = LogLevel (0..5), bit 3 = override active. */
    uint8_t moduleState_[static_cast<size_t>(ModuleId::Count)]{};
#if SKV_ENABLE_PERSISTENT_LOG
    IFilesystem* fs_ = nullptr;
    DiagnosticsStats stats_{};
    uint32_t nextSeq_ = 1;
    uint16_t pendingEntries_ = 0;
    bool inPersistentLog_ : 1;
#endif
};

/**
 * @brief Platform uptime in milliseconds (millis() on Arduino, monotonic clock on native).
 */
uint32_t platformMillis() noexcept;

} // namespace smartkv

// ---------------------------------------------------------------------------
// ESP32-style logging macros (compile-time stripped above SKV_LOG_LEVEL)
// ---------------------------------------------------------------------------
#if SKV_LOG_LEVEL >= 1
#  define SKV_LOGE(tag, fmt, ...) \
     ::smartkv::Logger::instance().log(::smartkv::LogLevel::Error, ::smartkv::ModuleId::Core, tag, fmt, ##__VA_ARGS__)
#  define SKV_MLOGE(mod, tag, fmt, ...) \
     ::smartkv::Logger::instance().log(::smartkv::LogLevel::Error, mod, tag, fmt, ##__VA_ARGS__)
#  define SKV_MLOGE_P(mod, tag, fmt, ...) \
     ::smartkv::Logger::instance().log_P(::smartkv::LogLevel::Error, mod, tag, SKV_PSTR(fmt), ##__VA_ARGS__)
#  define SKV_LOG_EC(mod, tag, ec, ctx) \
     ::smartkv::Logger::instance().logError(::smartkv::LogLevel::Error, mod, tag, ec, ctx)
#else
#  define SKV_LOGE(tag, fmt, ...)         do {} while (0)
#  define SKV_MLOGE(mod, tag, fmt, ...)   do {} while (0)
#  define SKV_MLOGE_P(mod, tag, fmt, ...) do {} while (0)
#  define SKV_LOG_EC(mod, tag, ec, ctx)   do {} while (0)
#endif

#if SKV_LOG_LEVEL >= 2
#  define SKV_LOGW(tag, fmt, ...) \
     ::smartkv::Logger::instance().log(::smartkv::LogLevel::Warn, ::smartkv::ModuleId::Core, tag, fmt, ##__VA_ARGS__)
#  define SKV_MLOGW(mod, tag, fmt, ...) \
     ::smartkv::Logger::instance().log(::smartkv::LogLevel::Warn, mod, tag, fmt, ##__VA_ARGS__)
#  define SKV_MLOGW_P(mod, tag, fmt, ...) \
     ::smartkv::Logger::instance().log_P(::smartkv::LogLevel::Warn, mod, tag, SKV_PSTR(fmt), ##__VA_ARGS__)
#else
#  define SKV_LOGW(tag, fmt, ...)         do {} while (0)
#  define SKV_MLOGW(mod, tag, fmt, ...)   do {} while (0)
#  define SKV_MLOGW_P(mod, tag, fmt, ...) do {} while (0)
#endif

#if SKV_LOG_LEVEL >= 3
#  define SKV_LOGI(tag, fmt, ...) \
     ::smartkv::Logger::instance().log(::smartkv::LogLevel::Info, ::smartkv::ModuleId::Core, tag, fmt, ##__VA_ARGS__)
#  define SKV_MLOGI(mod, tag, fmt, ...) \
     ::smartkv::Logger::instance().log(::smartkv::LogLevel::Info, mod, tag, fmt, ##__VA_ARGS__)
#  define SKV_MLOGI_P(mod, tag, fmt, ...) \
     ::smartkv::Logger::instance().log_P(::smartkv::LogLevel::Info, mod, tag, SKV_PSTR(fmt), ##__VA_ARGS__)
#else
#  define SKV_LOGI(tag, fmt, ...)         do {} while (0)
#  define SKV_MLOGI(mod, tag, fmt, ...)   do {} while (0)
#  define SKV_MLOGI_P(mod, tag, fmt, ...) do {} while (0)
#endif

#if SKV_LOG_LEVEL >= 4
#  define SKV_LOGD(tag, fmt, ...) \
     ::smartkv::Logger::instance().log(::smartkv::LogLevel::Debug, ::smartkv::ModuleId::Core, tag, fmt, ##__VA_ARGS__)
#  define SKV_MLOGD(mod, tag, fmt, ...) \
     ::smartkv::Logger::instance().log(::smartkv::LogLevel::Debug, mod, tag, fmt, ##__VA_ARGS__)
#  define SKV_MLOGD_P(mod, tag, fmt, ...) \
     ::smartkv::Logger::instance().log_P(::smartkv::LogLevel::Debug, mod, tag, SKV_PSTR(fmt), ##__VA_ARGS__)
#else
#  define SKV_LOGD(tag, fmt, ...)         do {} while (0)
#  define SKV_MLOGD(mod, tag, fmt, ...)   do {} while (0)
#  define SKV_MLOGD_P(mod, tag, fmt, ...) do {} while (0)
#endif

#if SKV_LOG_LEVEL >= 5
#  define SKV_LOGV(tag, fmt, ...) \
     ::smartkv::Logger::instance().log(::smartkv::LogLevel::Verbose, ::smartkv::ModuleId::Core, tag, fmt, ##__VA_ARGS__)
#  define SKV_MLOGV(mod, tag, fmt, ...) \
     ::smartkv::Logger::instance().log(::smartkv::LogLevel::Verbose, mod, tag, fmt, ##__VA_ARGS__)
#  define SKV_MLOGV_P(mod, tag, fmt, ...) \
     ::smartkv::Logger::instance().log_P(::smartkv::LogLevel::Verbose, mod, tag, SKV_PSTR(fmt), ##__VA_ARGS__)
#else
#  define SKV_LOGV(tag, fmt, ...)         do {} while (0)
#  define SKV_MLOGV(mod, tag, fmt, ...)   do {} while (0)
#  define SKV_MLOGV_P(mod, tag, fmt, ...) do {} while (0)
#endif

#endif // SMARTKV_LOGGING_H
