/**
 * @file Logging.cpp
 * @brief Lightweight ESP32-style console logger + opt-in persistent rotating flash logger.
 */

#include "smartkv/Logging.h"

#include <cstdio>
#include <cstring>

#if SKV_ENABLE_PERSISTENT_LOG
#  include "smartkv/Filesystem.h"
#endif

#if defined(SKV_HAS_ARDUINO)
#  include <Arduino.h>
#else
#  include <chrono>
#endif

namespace smartkv {

namespace {

#if defined(SKV_USE_ESP_IDF_LOG)
esp_log_level_t toEspLogLevel(LogLevel level) noexcept {
    switch (level) {
        case LogLevel::Error:   return ESP_LOG_ERROR;
        case LogLevel::Warn:    return ESP_LOG_WARN;
        case LogLevel::Info:    return ESP_LOG_INFO;
        case LogLevel::Debug:   return ESP_LOG_DEBUG;
        case LogLevel::Verbose: return ESP_LOG_VERBOSE;
        case LogLevel::Off:
        default:                return ESP_LOG_NONE;
    }
}
#endif

#if SKV_ENABLE_PERSISTENT_LOG
void buildRotatedPath(const char* basePath, uint8_t index, char* out, size_t outSize) noexcept {
    if (index == 0) {
        std::snprintf(out, outSize, "%s", basePath);
    } else {
        std::snprintf(out, outSize, "%s.%u", basePath, static_cast<unsigned>(index));
    }
}
#endif

} // namespace

uint32_t platformMillis() noexcept {
#if defined(SKV_HAS_ARDUINO)
    return static_cast<uint32_t>(millis());
#else
    using clock = std::chrono::steady_clock;
    static const auto start = clock::now();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - start);
    return static_cast<uint32_t>(elapsed.count());
#endif
}

char logLevelChar(LogLevel level) noexcept {
    switch (level) {
        case LogLevel::Error:   return 'E';
        case LogLevel::Warn:    return 'W';
        case LogLevel::Info:    return 'I';
        case LogLevel::Debug:   return 'D';
        case LogLevel::Verbose: return 'V';
        case LogLevel::Off:
        default:                return '-';
    }
}

constexpr uint8_t kModuleLevelMask = 0x07u;
constexpr uint8_t kModuleOverrideBit = 0x08u;

Logger::Logger() noexcept
#if SKV_ENABLE_PERSISTENT_LOG
    : inPersistentLog_(false)
#endif
{
    const uint8_t defaultState = static_cast<uint8_t>(LogLevel::Info) & kModuleLevelMask;
    for (size_t i = 0; i < static_cast<size_t>(ModuleId::Count); ++i) {
        moduleState_[i] = defaultState;
    }
}

Logger& Logger::instance() noexcept {
    static Logger singleton{};
    return singleton;
}

std::error_code Logger::configure(const LogConfig& config) noexcept {
#if SKV_ENABLE_PERSISTENT_LOG
    if (config.persistentEnabled) {
        if (config.persistentPath == nullptr || config.persistentPath[0] == '\0') {
            return make_error_code(ErrorCode::InvalidConfiguration);
        }
        if (config.maxLogFileSize < 256 || config.maxLogFiles == 0) {
            return make_error_code(ErrorCode::InvalidConfiguration);
        }
    }
#endif
    config_ = config;
#if defined(SKV_USE_ESP_IDF_LOG)
    if (config_.consoleCallback == nullptr) {
        esp_log_level_set("SKV*", toEspLogLevel(config_.consoleLevel));
    }
#endif
    return ok();
}

void Logger::setConsoleLevel(LogLevel level) noexcept {
    config_.consoleLevel = level;
}

void Logger::setModuleLevel(ModuleId module, LogLevel level) noexcept {
    const size_t idx = static_cast<size_t>(module);
    if (idx < static_cast<size_t>(ModuleId::Count)) {
        moduleState_[idx] = static_cast<uint8_t>(
            (static_cast<uint8_t>(level) & kModuleLevelMask) | kModuleOverrideBit);
    }
}

void Logger::clearModuleLevel(ModuleId module) noexcept {
    const size_t idx = static_cast<size_t>(module);
    if (idx < static_cast<size_t>(ModuleId::Count)) {
        moduleState_[idx] &= static_cast<uint8_t>(~kModuleOverrideBit);
    }
}

void Logger::setEnabled(bool enabled) noexcept {
    config_.enabled = enabled;
}

bool Logger::allowsLevel(LogLevel msgLevel, LogLevel configuredLevel, ModuleId module) const noexcept {
    if (msgLevel == LogLevel::Off || static_cast<uint8_t>(msgLevel) > SKV_LOG_LEVEL) {
        return false;
    }
    LogLevel effective = configuredLevel;
    const size_t idx = static_cast<size_t>(module);
    if (idx < static_cast<size_t>(ModuleId::Count) && (moduleState_[idx] & kModuleOverrideBit) != 0u) {
        effective = static_cast<LogLevel>(moduleState_[idx] & kModuleLevelMask);
    }
    return effective != LogLevel::Off &&
           static_cast<uint8_t>(msgLevel) <= static_cast<uint8_t>(effective);
}

bool Logger::shouldLog(LogLevel level, ModuleId module) const noexcept {
    if (!config_.enabled) {
        return false;
    }
    if (allowsLevel(level, config_.consoleLevel, module)) {
        return true;
    }
#if SKV_ENABLE_PERSISTENT_LOG
    return config_.persistentEnabled && fs_ != nullptr && !inPersistentLog_ &&
           allowsLevel(level, config_.persistentLevel, module);
#else
    return false;
#endif
}

void Logger::formatTimestamp(char* out, size_t outSize) const noexcept {
    if (outSize == 0) {
        return;
    }
    if (config_.timestampCallback != nullptr &&
        config_.timestampCallback(out, outSize, config_.timestampCallbackData)) {
        return;
    }
    if (config_.useUptimeTimestamp) {
        std::snprintf(out, outSize, "%lu", static_cast<unsigned long>(platformMillis()));
    } else {
        out[0] = '\0';
    }
}

void Logger::log(LogLevel level, ModuleId module, const char* tag, const char* fmt, ...) noexcept {
    if (!shouldLog(level, module)) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    vlog(level, module, tag, fmt, args);
    va_end(args);
}

void Logger::log_P(LogLevel level, ModuleId module, const char* tag, const char* fmt_p, ...) noexcept {
    if (!shouldLog(level, module)) {
        return;
    }
    va_list args;
    va_start(args, fmt_p);
    vlog_P(level, module, tag, fmt_p, args);
    va_end(args);
}

void Logger::vlog_P(LogLevel level, ModuleId module, const char* tag, const char* fmt_p, va_list args) noexcept {
    if (!config_.enabled || fmt_p == nullptr) {
        return;
    }
    const bool doConsole = allowsLevel(level, config_.consoleLevel, module);
#if SKV_ENABLE_PERSISTENT_LOG
    const bool doPersist = config_.persistentEnabled && fs_ != nullptr && !inPersistentLog_ &&
                           allowsLevel(level, config_.persistentLevel, module);
    if (!doConsole && !doPersist) {
        return;
    }
#else
    if (!doConsole) {
        return;
    }
#endif

    char message[SKV_LOG_BUFFER_SIZE];
#if SKV_USE_PGM_FMT
    vsnprintf_P(message, sizeof(message), fmt_p, args);
#else
    std::vsnprintf(message, sizeof(message), fmt_p, args);
#endif
    message[sizeof(message) - 1] = '\0';

    const char* safeTag = (tag != nullptr) ? tag : moduleTag(module);
    if (doConsole) {
        writeConsole(level, safeTag, message);
    }
#if SKV_ENABLE_PERSISTENT_LOG
    if (doPersist) {
        writePersistent(level, safeTag, message, nullptr);
    }
#endif
}

void Logger::vlog(LogLevel level, ModuleId module, const char* tag, const char* fmt, va_list args) noexcept {
    if (!config_.enabled || fmt == nullptr) {
        return;
    }
    const bool doConsole = allowsLevel(level, config_.consoleLevel, module);
#if SKV_ENABLE_PERSISTENT_LOG
    const bool doPersist = config_.persistentEnabled && fs_ != nullptr && !inPersistentLog_ &&
                           allowsLevel(level, config_.persistentLevel, module);
    if (!doConsole && !doPersist) {
        return;
    }
#else
    if (!doConsole) {
        return;
    }
#endif

    char message[SKV_LOG_BUFFER_SIZE];
    std::vsnprintf(message, sizeof(message), fmt, args);
    message[sizeof(message) - 1] = '\0';

    const char* safeTag = (tag != nullptr) ? tag : moduleTag(module);
    if (doConsole) {
        writeConsole(level, safeTag, message);
    }
#if SKV_ENABLE_PERSISTENT_LOG
    if (doPersist) {
        writePersistent(level, safeTag, message, nullptr);
    }
#endif
}

void Logger::logError(LogLevel level, ModuleId module, const char* tag,
                      const std::error_code& ec, const char* context) noexcept {
    if (!shouldLog(level, module)) {
        return;
    }
    const char* safeTag = (tag != nullptr) ? tag : moduleTag(module);
    const char* ctx = (context != nullptr) ? context : "";
    char message[SKV_LOG_BUFFER_SIZE];
#if SKV_USE_PGM_FMT
    snprintf_P(message, sizeof(message), PSTR("%s [%s:%d %s]"),
               ctx,
               ec.category().name(),
               ec.value(),
               staticErrorMessage(ec));
#else
    std::snprintf(message, sizeof(message), "%s [%s:%d %s]",
                  ctx,
                  ec.category().name(),
                  ec.value(),
                  staticErrorMessage(ec));
#endif
    message[sizeof(message) - 1] = '\0';

    if (allowsLevel(level, config_.consoleLevel, module)) {
        writeConsole(level, safeTag, message);
    }
#if SKV_ENABLE_PERSISTENT_LOG
    if (config_.persistentEnabled && fs_ != nullptr && !inPersistentLog_ &&
        allowsLevel(level, config_.persistentLevel, module)) {
        writePersistent(level, safeTag, message, &ec);
    }
#endif
}

void Logger::writeConsole(LogLevel level, const char* tag, const char* message) noexcept {
    if (config_.consoleCallback != nullptr) {
        config_.consoleCallback(level, tag, message, config_.consoleCallbackData);
        return;
    }

#if defined(SKV_USE_ESP_IDF_LOG)
    const esp_log_level_t espLevel = toEspLogLevel(level);
    char ts[24];
    formatTimestamp(ts, sizeof(ts));
    if (ts[0] != '\0') {
        esp_log_write(espLevel, tag, "%c (%s) %s: %s\n",
                      logLevelChar(level), ts, tag, message);
    } else {
        esp_log_write(espLevel, tag, "%c %s: %s\n",
                      logLevelChar(level), tag, message);
    }
#elif defined(SKV_HAS_ARDUINO)
    Print* port = config_.serialPort;
#  if defined(DEBUG_ESP_PORT)
    if (port == nullptr) {
        port = &DEBUG_ESP_PORT;
    }
#  endif
    if (port == nullptr) {
        return;
    }
    // Stream prefix + message + CRLF directly (PROGMEM format + F("\r\n") on ESP8266).
    char ts[16];
    formatTimestamp(ts, sizeof(ts));
    char prefix[40];
#if SKV_USE_PGM_FMT
    if (ts[0] != '\0') {
        snprintf_P(prefix, sizeof(prefix), PSTR("%c (%s) %s: "),
                   logLevelChar(level), ts, tag);
    } else {
        snprintf_P(prefix, sizeof(prefix), PSTR("%c %s: "),
                   logLevelChar(level), tag);
    }
    port->print(prefix);
    port->print(message);
    port->print(F("\r\n"));
#else
    if (ts[0] != '\0') {
        std::snprintf(prefix, sizeof(prefix), "%c (%s) %s: ",
                      logLevelChar(level), ts, tag);
    } else {
        std::snprintf(prefix, sizeof(prefix), "%c %s: ",
                      logLevelChar(level), tag);
    }
    port->print(prefix);
    port->print(message);
    port->print("\r\n");
#endif
#else
    char ts[24];
    formatTimestamp(ts, sizeof(ts));
    if (ts[0] != '\0') {
        std::fprintf(stderr, "%c (%s) %s: %s\n",
                     logLevelChar(level), ts, tag, message);
    } else {
        std::fprintf(stderr, "%c %s: %s\n",
                     logLevelChar(level), tag, message);
    }
#endif
}

// ---------------------------------------------------------------------------
// Opt-in persistent rotating flash log (compiled ONLY when SKV_ENABLE_PERSISTENT_LOG == 1)
// ---------------------------------------------------------------------------
#if SKV_ENABLE_PERSISTENT_LOG

void Logger::attachFilesystem(IFilesystem* fs) noexcept {
    fs_ = fs;
}

void Logger::setPersistentLevel(LogLevel level) noexcept {
    config_.persistentLevel = level;
}

void Logger::setPersistentEnabled(bool enabled) noexcept {
    config_.persistentEnabled = enabled;
}

void Logger::writePersistent(LogLevel level, const char* tag, const char* message,
                             const std::error_code* ec) noexcept {
    if (inPersistentLog_ || fs_ == nullptr || config_.persistentPath == nullptr) {
        ++stats_.droppedEntries;
        return;
    }
    inPersistentLog_ = true;

    char ts[24];
    formatTimestamp(ts, sizeof(ts));
    char line[SKV_LOG_BUFFER_SIZE + 72];
    int len = 0;
    if (ec != nullptr) {
        len = std::snprintf(line, sizeof(line), "#%lu [%s] %c %s err=%s:%d %s\n",
                            static_cast<unsigned long>(nextSeq_++),
                            ts[0] ? ts : "-",
                            logLevelChar(level),
                            tag,
                            ec->category().name(),
                            ec->value(),
                            message);
    } else {
        len = std::snprintf(line, sizeof(line), "#%lu [%s] %c %s %s\n",
                            static_cast<unsigned long>(nextSeq_++),
                            ts[0] ? ts : "-",
                            logLevelChar(level),
                            tag,
                            message);
    }

    if (len <= 0) {
        ++stats_.droppedEntries;
        inPersistentLog_ = false;
        return;
    }
    if (static_cast<size_t>(len) >= sizeof(line)) {
        len = static_cast<int>(sizeof(line) - 1);
        line[len - 1] = '\n';
    }

    if (stats_.currentFileSize + static_cast<uint32_t>(len) > config_.maxLogFileSize) {
        if (performRotationLocked()) {
            ++stats_.writeFailures;
            writeConsole(LogLevel::Warn, "SKV.LOG", "Diagnostic rotation failed");
            inPersistentLog_ = false;
            return;
        }
    }

    IFile* file = fs_->open(config_.persistentPath, FileMode::Append);
    if (file == nullptr) {
        ++stats_.writeFailures;
        writeConsole(LogLevel::Warn, "SKV.LOG", "Diagnostic log open failed");
        inPersistentLog_ = false;
        return;
    }

    const size_t written = file->write(reinterpret_cast<const uint8_t*>(line), static_cast<size_t>(len));
    if (written != static_cast<size_t>(len)) {
        ++stats_.writeFailures;
        writeConsole(LogLevel::Warn, "SKV.LOG", "Diagnostic log write failed");
    } else {
        ++stats_.writtenEntries;
        ++pendingEntries_;
        const uint32_t filePos = file->size();
        stats_.currentFileSize = (filePos > 0) ? filePos : (stats_.currentFileSize + static_cast<uint32_t>(written));
        const bool mustFlush =
            config_.flushPolicy == LogFlushPolicy::FlushAlways ||
            (config_.flushPolicy == LogFlushPolicy::FlushOnError && config_.flushOnError && level == LogLevel::Error) ||
            (config_.flushEveryEntries > 0 && pendingEntries_ >= config_.flushEveryEntries);
        if (mustFlush) {
            file->flush();
            pendingEntries_ = 0;
        }
    }

    fs_->close(file);
    inPersistentLog_ = false;
}

std::error_code Logger::flushPersistent() noexcept {
    if (!config_.persistentEnabled || fs_ == nullptr || config_.persistentPath == nullptr) {
        return ok();
    }
    if (inPersistentLog_) {
        return make_error_code(ErrorCode::Busy);
    }
    inPersistentLog_ = true;
    IFile* file = fs_->open(config_.persistentPath, FileMode::Append);
    if (file == nullptr) {
        inPersistentLog_ = false;
        return make_error_code(ErrorCode::FileOpenFailed);
    }
    const bool flushed = file->flush();
    fs_->close(file);
    pendingEntries_ = 0;
    inPersistentLog_ = false;
    return flushed ? ok() : make_error_code(ErrorCode::FileFlushFailed);
}

std::error_code Logger::performRotationLocked() noexcept {
    if (fs_ == nullptr || config_.persistentPath == nullptr || config_.maxLogFiles == 0) {
        return make_error_code(ErrorCode::LoggingUnavailable);
    }
    if (std::strlen(config_.persistentPath) + 8 > 96) {
        return make_error_code(ErrorCode::LogRotationFailed);
    }

    char srcPath[96];
    char dstPath[96];

    if (config_.maxLogFiles == 1) {
        if (fs_->exists(config_.persistentPath) && !fs_->remove(config_.persistentPath)) {
            return make_error_code(ErrorCode::LogRotationFailed);
        }
        stats_.currentFileSize = 0;
        ++stats_.rotations;
        return ok();
    }

    buildRotatedPath(config_.persistentPath, static_cast<uint8_t>(config_.maxLogFiles - 1), dstPath, sizeof(dstPath));
    if (fs_->exists(dstPath)) {
        fs_->remove(dstPath);
    }
    for (int i = static_cast<int>(config_.maxLogFiles) - 2; i >= 0; --i) {
        buildRotatedPath(config_.persistentPath, static_cast<uint8_t>(i), srcPath, sizeof(srcPath));
        buildRotatedPath(config_.persistentPath, static_cast<uint8_t>(i + 1), dstPath, sizeof(dstPath));
        if (fs_->exists(srcPath)) {
            if (fs_->exists(dstPath)) {
                fs_->remove(dstPath);
            }
            if (!fs_->rename(srcPath, dstPath)) {
                return make_error_code(ErrorCode::LogRotationFailed);
            }
        }
    }

    stats_.currentFileSize = 0;
    pendingEntries_ = 0;
    ++stats_.rotations;
    return ok();
}

std::error_code Logger::rotatePersistent() noexcept {
    if (!config_.persistentEnabled || fs_ == nullptr) {
        return make_error_code(ErrorCode::LoggingUnavailable);
    }
    if (inPersistentLog_) {
        return make_error_code(ErrorCode::Busy);
    }
    inPersistentLog_ = true;
    const std::error_code ec = performRotationLocked();
    inPersistentLog_ = false;
    return ec;
}

#endif // SKV_ENABLE_PERSISTENT_LOG

} // namespace smartkv
