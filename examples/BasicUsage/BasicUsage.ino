/**
 * @file BasicUsage.ino
 * @brief Getting started with SmartKV and LittleFS on ESP8266 and ESP32.
 */

#include <Arduino.h>
#include <LittleFS.h>
#include <SmartKV.h>

static smartkv::LittleFSAdapter fsAdapter(LittleFS, "LittleFS");
static smartkv::SmartKV kv;

void setup() {
    Serial.begin(115200);
    delay(200);

    if (!LittleFS.begin()) {
        Serial.println("Failed to mount LittleFS");
        return;
    }

    smartkv::Config cfg = smartkv::Config::platformDefault();
    cfg.logging.consoleLevel = smartkv::LogLevel::Debug;
    cfg.logging.serialPort = &Serial; // Used on ESP8266; ESP32 uses esp_log.h automatically.

    std::error_code ec = kv.begin(fsAdapter, cfg);
    if (ec) {
        Serial.printf("SmartKV init failed: %s\n", smartkv::staticErrorMessage(ec));
        return;
    }

    // Store primitive types and strings.
    uint32_t bootCount = 0;
    (void)kv.get<uint32_t>("boot_count", bootCount);
    ++bootCount;
    kv.put<uint32_t>("boot_count", bootCount);
    kv.put("device_name", "sensor-node-01");
    kv.put<float>("temp_offset", -0.35f);

    std::string name;
    float offset = 0.0f;
    kv.get<std::string>("device_name", name);
    kv.get<float>("temp_offset", offset);

    SKV_LOGI("APP", "Boot #%lu | name=%s | offset=%.2f",
             static_cast<unsigned long>(bootCount), name.c_str(), offset);

    const smartkv::EngineStats s = kv.stats();
    SKV_LOGI("APP", "RAM pool=%lu B (peak=%lu B), cache hits=%lu misses=%lu, keys=%lu",
             static_cast<unsigned long>(s.memory.currentBytes),
             static_cast<unsigned long>(s.memory.peakBytes),
             static_cast<unsigned long>(s.cache.hits),
             static_cast<unsigned long>(s.cache.misses),
             static_cast<unsigned long>(s.index.activeKeys));
}

void loop() {
    delay(5000);
}
