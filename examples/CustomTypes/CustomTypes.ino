/**
 * @file CustomTypes.ino
 * @brief Demonstrates nested C++17 containers and custom Serializer<T> codecs in SmartKV.
 *
 * Shows all three TypeId styles supported by SmartKV:
 *   1) Explicit manual TypeId (TypeIds::kCustomBase + N) — full manual control.
 *   2) Automatic compile-time TypeId (omit `typeId`) — zero boilerplate, deterministic across
 *      reboots and file reordering, 0 B RAM.
 *   3) Frozen name-based TypeId (SKV_AUTO_TYPE_ID / autoTypeId("OldName")) — keeps stored wire ID
 *      stable even if you rename the C++ struct later.
 */

#include <Arduino.h>
#include <LittleFS.h>
#include <SmartKV.h>

#include <array>
#include <utility>
#include <vector>

// Model 1: Explicit manual TypeId (classic full-control style).
struct SensorCalibration {
    uint16_t sensorId = 0;
    float gain = 1.0f;
    int16_t offsetMv = 0;
};

// Model 2: Automatic compile-time TypeId (omit `typeId` completely!).
struct RelayConfig {
    uint8_t pin = 0;
    bool activeLow = false;
    uint16_t pulseMs = 500;
};

// Model 3: Frozen name-based TypeId (stable even if you later rename the C++ struct).
struct AlarmRuleV2 {
    int16_t threshold = 0;
    bool enabled = true;
};

namespace smartkv {

// 1) Explicit manual TypeId (guaranteed never to change or collide).
template <>
struct Serializer<SensorCalibration> {
    static constexpr bool supported = true;
    static constexpr TypeId typeId = TypeIds::kCustomBase + 1u; // 0x1001
    static constexpr FormatVersion version = 1u;

    static size_t encodedSize(const SensorCalibration&) noexcept {
        return 2u + 4u + 2u; // Exact explicit wire size (no struct padding!)
    }

    static std::error_code serialize(const SensorCalibration& v, IWriter& w) noexcept {
        auto ec = Serializer<uint16_t>::serialize(v.sensorId, w);
        if (!ec) ec = Serializer<float>::serialize(v.gain, w);
        if (!ec) ec = Serializer<int16_t>::serialize(v.offsetMv, w);
        return ec;
    }

    static std::error_code deserialize(SensorCalibration& out, IReader& r) noexcept {
        auto ec = Serializer<uint16_t>::deserialize(out.sensorId, r);
        if (!ec) ec = Serializer<float>::deserialize(out.gain, r);
        if (!ec) ec = Serializer<int16_t>::deserialize(out.offsetMv, r);
        return ec;
    }
};

// 2) Automatic compile-time TypeId (NO `typeId` line needed!).
template <>
struct Serializer<RelayConfig> {
    static constexpr bool supported = true;
    static constexpr FormatVersion version = 1u;

    static size_t encodedSize(const RelayConfig&) noexcept {
        return 1u + 1u + 2u; // Exact explicit wire size (no struct padding!)
    }

    static std::error_code serialize(const RelayConfig& v, IWriter& w) noexcept {
        auto ec = Serializer<uint8_t>::serialize(v.pin, w);
        if (!ec) ec = Serializer<bool>::serialize(v.activeLow, w);
        if (!ec) ec = Serializer<uint16_t>::serialize(v.pulseMs, w);
        return ec;
    }

    static std::error_code deserialize(RelayConfig& out, IReader& r) noexcept {
        auto ec = Serializer<uint8_t>::deserialize(out.pin, r);
        if (!ec) ec = Serializer<bool>::deserialize(out.activeLow, r);
        if (!ec) ec = Serializer<uint16_t>::deserialize(out.pulseMs, r);
        return ec;
    }
};

// 3) Name-frozen TypeId: keeps wire ID identical to original "AlarmRule" name.
template <>
struct Serializer<AlarmRuleV2> {
    static constexpr bool supported = true;
    static constexpr TypeId typeId = SKV_AUTO_TYPE_ID(AlarmRule);
    static constexpr FormatVersion version = 1u;

    static size_t encodedSize(const AlarmRuleV2&) noexcept {
        return 2u + 1u;
    }

    static std::error_code serialize(const AlarmRuleV2& v, IWriter& w) noexcept {
        auto ec = Serializer<int16_t>::serialize(v.threshold, w);
        if (!ec) ec = Serializer<bool>::serialize(v.enabled, w);
        return ec;
    }

    static std::error_code deserialize(AlarmRuleV2& out, IReader& r) noexcept {
        auto ec = Serializer<int16_t>::deserialize(out.threshold, r);
        if (!ec) ec = Serializer<bool>::deserialize(out.enabled, r);
        return ec;
    }
};

} // namespace smartkv

static smartkv::LittleFSAdapter fsAdapter(LittleFS, "LittleFS");
static smartkv::SmartKV kv;

void setup() {
    Serial.begin(115200);
    if (!LittleFS.begin()) {
        return;
    }

    smartkv::Config cfg = smartkv::Config::platformDefault();
    cfg.logging.serialPort = &Serial;
    if (kv.begin(fsAdapter, cfg)) {
        return;
    }

    SKV_LOGI("APP", "Resolved TypeIds: manual=0x%04X auto=0x%04X frozen=0x%04X",
             static_cast<unsigned>(smartkv::resolveTypeId<SensorCalibration>()),
             static_cast<unsigned>(smartkv::resolveTypeId<RelayConfig>()),
             static_cast<unsigned>(smartkv::resolveTypeId<AlarmRuleV2>()));

    // 1. Explicit manual TypeId struct.
    SensorCalibration cal{42u, 1.025f, -7};
    kv.put("cal_a", cal);

    SensorCalibration loadedCal{};
    if (!kv.get("cal_a", loadedCal)) {
        SKV_LOGI("APP", "Cal id=%u gain=%.3f offset=%d mV",
                 loadedCal.sensorId, loadedCal.gain, loadedCal.offsetMv);
    }

    // 2. Automatic compile-time TypeId struct (no manual typeId written!).
    RelayConfig relay{5u, true, 750u};
    kv.put("relay_1", relay);

    RelayConfig loadedRelay{};
    if (!kv.get("relay_1", loadedRelay)) {
        SKV_LOGI("APP", "Relay pin=%u activeLow=%u pulse=%u ms",
                 loadedRelay.pin, loadedRelay.activeLow ? 1u : 0u, loadedRelay.pulseMs);
    }

    // Verify TypeMismatch safety between manual and auto-ID structs.
    SensorCalibration wrongType{};
    const auto mismatchEc = kv.get("relay_1", wrongType);
    SKV_LOGI("APP", "TypeMismatch check: %s", smartkv::staticErrorMessage(mismatchEc));

    // 3. Frozen name-based TypeId struct (safe across future C++ renames).
    AlarmRuleV2 alarm{350, true};
    kv.put("alarm_1", alarm);

    AlarmRuleV2 loadedAlarm{};
    if (!kv.get("alarm_1", loadedAlarm)) {
        SKV_LOGI("APP", "Alarm threshold=%d enabled=%u",
                 loadedAlarm.threshold, loadedAlarm.enabled ? 1u : 0u);
    }

    // 4. Nested std::vector<std::pair<std::string, int32_t>>.
    std::vector<std::pair<std::string, int32_t>> schedule = {
        {"morning", 210},
        {"night", 180}
    };
    kv.put("schedule", schedule);

    std::vector<std::pair<std::string, int32_t>> loadedSchedule;
    if (!kv.get("schedule", loadedSchedule)) {
        SKV_LOGI("APP", "Schedule entries=%u", static_cast<unsigned>(loadedSchedule.size()));
    }

    // 5. Fixed std::array<uint8_t, 4>.
    std::array<uint8_t, 4> macSuffix = {0xDE, 0xAD, 0xBE, 0xEF};
    kv.put("mac4", macSuffix);
}

void loop() {
    delay(5000);
}
