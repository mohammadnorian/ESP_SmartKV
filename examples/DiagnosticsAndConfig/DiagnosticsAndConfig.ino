/**
 * @file DiagnosticsAndConfig.ino
 * @brief Demonstrates memory budgets, ESP32-style logging, persistent rotating logs, and compaction.
 */

#include <Arduino.h>
#include <LittleFS.h>
#include <SmartKV.h>

static smartkv::LittleFSAdapter fsAdapter(LittleFS, "LittleFS");
static smartkv::SmartKV kv;

static void customLogSink(smartkv::LogLevel level, const char* tag, const char* msg, void*) {
    Serial.printf("[%c] %s: %s\r\n", smartkv::logLevelChar(level), tag, msg);
}

void setup() {
    Serial.begin(115200);
    if (!LittleFS.begin()) {
        return;
    }

    smartkv::Config cfg = smartkv::Config::platformDefault();
    cfg.memory.maxTotalBytes = 6144;
    cfg.memory.maxIndexBytes = 2048;
    cfg.memory.maxCacheBytes = 2048;
    cfg.cache.policy = smartkv::CachePolicy::TinyLFU;
    cfg.cache.maxEntries = 16;
    cfg.cache.maxBytes = 1536;
    cfg.cache.maxCachedValueSize = 96;

    // Enable ESP32-style multi-level logging (Serial/callback only by default).
    cfg.logging.enabled = true;
    cfg.logging.consoleLevel = smartkv::LogLevel::Debug;
    cfg.logging.consoleCallback = &customLogSink; // Optional custom callback.
#if SKV_ENABLE_PERSISTENT_LOG
    // Enabled only when compiled with -DSKV_ENABLE_PERSISTENT_LOG=1 in platformio.ini.
    cfg.logging.persistentEnabled = true;
    cfg.logging.persistentLevel = smartkv::LogLevel::Warn;
    cfg.logging.maxLogFileSize = 2048;
    cfg.logging.maxLogFiles = 2;
    cfg.logging.flushPolicy = smartkv::LogFlushPolicy::FlushOnError;
#endif

    const std::error_code ec = kv.begin(fsAdapter, cfg);
    if (ec) {
        SKV_LOGE("APP", "Init error: %s", smartkv::staticErrorMessage(ec));
        return;
    }

    // Per-module verbosity override.
    kv.setModuleLogLevel(smartkv::ModuleId::Cache, smartkv::LogLevel::Verbose);

    for (uint16_t i = 0; i < 10; ++i) {
        std::string k = "k" + std::to_string(i);
        kv.put<uint16_t>(k, i * 10u);
    }

    // Manual checkpoint, integrity check, and compaction.
    kv.checkpoint();
    uint32_t valid = 0, corrupt = 0;
    kv.verifyIntegrity(valid, corrupt);
    SKV_LOGI("APP", "Integrity check: valid=%lu corrupt=%lu",
             static_cast<unsigned long>(valid), static_cast<unsigned long>(corrupt));
    kv.compact();
    kv.flushLogs();
}

void loop() {
    delay(5000);
}
