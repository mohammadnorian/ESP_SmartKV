/**
 * @file Benchmark.ino
 * @brief ESP8266/ESP32-stack-safe real-hardware benchmark suite for SmartKV.
 *
 * Keeps large buffers and SmartKV instances static (off the 4 KB ESP8266 stack) and yields
 * cleanly between flash-heavy loops to prevent WDT resets.
 */

#include <Arduino.h>
#include <LittleFS.h>
#include <SmartKV.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

#if defined(ESP32)
#  include <esp_heap_caps.h>
static uint32_t maxFreeBlock() { return heap_caps_get_largest_free_block(MALLOC_CAP_8BIT); }
static const char* kTargetName = "ESP32";
static inline void benchYield() { yield(); }
#else
static uint32_t maxFreeBlock() { return ESP.getMaxFreeBlockSize(); }
static const char* kTargetName = "ESP8266";
static inline void benchYield() { ESP.wdtFeed(); }
#endif

static constexpr size_t kMaxSamples = 32;
static uint32_t gSamples[kMaxSamples];
static uint8_t  gValueBuf[1024];
static smartkv::BatchWriteItem gBatch[8];
static uint32_t gBatchVals[8];
static char     gBatchKeys[8][12];
static smartkv::Config gCfg;
static smartkv::SmartKV gKv;
static smartkv::LittleFSAdapter fsAdapter(LittleFS, "LittleFS");

static void printHeap(const char* label) {
    const uint32_t freeH = ESP.getFreeHeap();
    const uint32_t maxB = maxFreeBlock();
    const uint32_t fragPct = (freeH > 0 && maxB <= freeH)
        ? static_cast<uint32_t>(((freeH - maxB) * 100ull) / freeH)
        : 0u;
    Serial.printf("  [HEAP] %-22s free=%6lu B | maxBlock=%6lu B | frag=%2lu%%\n",
                  label,
                  static_cast<unsigned long>(freeH),
                  static_cast<unsigned long>(maxB),
                  static_cast<unsigned long>(fragPct));
}

static void printLatency(const char* label, uint32_t* samples, size_t n) {
    if (n == 0) return;
    uint64_t sum = 0;
    for (size_t i = 0; i < n; ++i) sum += samples[i];
    std::sort(samples, samples + n);
    const size_t p95Idx = (n * 95u) / 100u;
    Serial.printf("  [TIME] %-24s avg=%6lu us | p95=%6lu us | max=%6lu us\n",
                  label,
                  static_cast<unsigned long>(sum / n),
                  static_cast<unsigned long>(samples[p95Idx < n ? p95Idx : (n - 1)]),
                  static_cast<unsigned long>(samples[n - 1]));
}

static void makeKey(char* out, size_t keyLen, size_t index) {
    std::memset(out, 'k', keyLen);
    out[keyLen] = '\0';
    char suffix[8];
    const int n = std::snprintf(suffix, sizeof(suffix), "_%02u", static_cast<unsigned>(index));
    if (n > 0 && static_cast<size_t>(n) < keyLen) {
        std::memcpy(out + keyLen - static_cast<size_t>(n), suffix, static_cast<size_t>(n));
    }
}

static void runProfile(const char* title, const smartkv::Config& baseCfg, size_t keyCount) {
    Serial.printf("\n================================================================\n");
    Serial.printf("PROFILE: %s (keys=%u)\n", title, static_cast<unsigned>(keyCount));
    Serial.printf("================================================================\n");

    gCfg = baseCfg;
    gCfg.logging.consoleLevel = smartkv::LogLevel::Warn;
    gCfg.logging.serialPort = &Serial;

    printHeap("before begin");
    const uint32_t tBoot0 = micros();
    const std::error_code ec = gKv.begin(fsAdapter, "/bench", false, gCfg);
    const uint32_t bootUs = micros() - tBoot0;
    if (ec) {
        Serial.printf("  ERROR begin failed: %s\n", smartkv::staticErrorMessage(ec));
        return;
    }
    Serial.printf("  [TIME] begin (fresh/recover)    %lu us\n", static_cast<unsigned long>(bootUs));
    gKv.clear();
    printHeap("after begin+clear");

    char key[40];
    // 1. New writes
    for (size_t i = 0; i < keyCount; ++i) {
        makeKey(key, 12, i);
        const uint32_t t0 = micros();
        gKv.put<uint32_t>(key, static_cast<uint32_t>(i * 10u + 1u));
        gSamples[i] = micros() - t0;
        benchYield();
    }
    printLatency("put (new 4B)", gSamples, keyCount);
    printHeap("after new puts");

    // 2. Real hot-key cache hit test (repeats most recently written key!)
    uint32_t val = 0;
    makeKey(key, 12, keyCount - 1u);
    for (size_t i = 0; i < keyCount; ++i) {
        const uint32_t t0 = micros();
        gKv.get<uint32_t>(key, val);
        gSamples[i] = micros() - t0;
    }
    printLatency(gCfg.cache.enabled ? "get (HOT cache hit)" : "get (HOT direct flash)", gSamples, keyCount);

    // 3. Unchanged duplicate skip
    for (size_t i = 0; i < keyCount; ++i) {
        makeKey(key, 12, i);
        const uint32_t t0 = micros();
        gKv.put<uint32_t>(key, static_cast<uint32_t>(i * 10u + 1u));
        gSamples[i] = micros() - t0;
        benchYield();
    }
    printLatency("put (dup skip)", gSamples, keyCount);

    // 4. Cold reads after clearCache()
    gKv.clearCache();
    for (size_t i = 0; i < keyCount; ++i) {
        makeKey(key, 12, i);
        const uint32_t t0 = micros();
        gKv.get<uint32_t>(key, val);
        gSamples[i] = micros() - t0;
        benchYield();
    }
    printLatency(gCfg.cache.enabled ? "get (cold miss)" : "get (direct flash)", gSamples, keyCount);

    // 5. Real value updates (50% of keys)
    const size_t updN = keyCount / 2;
    for (size_t i = 0; i < updN; ++i) {
        makeKey(key, 12, i);
        const uint32_t t0 = micros();
        gKv.put<uint32_t>(key, static_cast<uint32_t>(i + 50000u));
        gSamples[i] = micros() - t0;
        benchYield();
    }
    printLatency("put (update 4B)", gSamples, updN);

    // 6. Single-handle putBatch (8 items)
    for (size_t i = 0; i < 8; ++i) {
        gBatchVals[i] = 77700u + static_cast<uint32_t>(i);
        std::snprintf(gBatchKeys[i], sizeof(gBatchKeys[i]), "bat_%u", static_cast<unsigned>(i));
        gBatch[i] = {gBatchKeys[i],
                     smartkv::ByteSpan(reinterpret_cast<const uint8_t*>(&gBatchVals[i]), 4),
                     smartkv::TypeIds::kUint32, 1};
    }
    size_t done = 0;
    const uint32_t tBat0 = micros();
    gKv.putBatch(gBatch, 8, &done);
    Serial.printf("  [TIME] putBatch (8 items)       %lu us (done=%u)\n",
                  static_cast<unsigned long>(micros() - tBat0),
                  static_cast<unsigned>(done));
    benchYield();

    // 7. Prefix count + Checkpoint + Compaction + Integrity
    Serial.printf("  [API ] countKeys('bat_')        %lu (total=%lu)\n",
                  static_cast<unsigned long>(gKv.countKeys("bat_")),
                  static_cast<unsigned long>(gKv.countKeys()));

    const uint32_t tCk0 = micros();
    gKv.checkpoint();
    Serial.printf("  [TIME] checkpoint               %lu us\n", static_cast<unsigned long>(micros() - tCk0));
    benchYield();

    for (size_t i = 0; i < updN; ++i) {
        makeKey(key, 12, i);
        gKv.remove(key);
        benchYield();
    }
    const uint32_t tCp0 = micros();
    gKv.compact();
    Serial.printf("  [TIME] compact                  %lu us\n", static_cast<unsigned long>(micros() - tCp0));
    benchYield();

    uint32_t validRecs = 0, corruptRecs = 0;
    gKv.verifyIntegrity(validRecs, corruptRecs);
    Serial.printf("  [INTG] valid=%lu corrupt=%lu\n",
                  static_cast<unsigned long>(validRecs),
                  static_cast<unsigned long>(corruptRecs));

    const smartkv::EngineStats s = gKv.stats();
    const uint32_t totalLookups = s.cache.hits + s.cache.misses;
    const uint32_t hitPct = (totalLookups > 0)
        ? static_cast<uint32_t>((static_cast<uint64_t>(s.cache.hits) * 100ull) / totalLookups)
        : 0u;
    Serial.printf("  [POOL] used=%lu B peak=%lu B realPages=%lu B pages=%u freeSlots=%u rebal=%lu\n",
                  static_cast<unsigned long>(s.memory.currentBytes),
                  static_cast<unsigned long>(s.memory.peakBytes),
                  static_cast<unsigned long>(s.memory.pageAllocatedBytes),
                  static_cast<unsigned>(s.memory.allocatedPages),
                  static_cast<unsigned>(s.memory.freeSlots),
                  static_cast<unsigned long>(s.memory.rebalanceEvents));
    Serial.printf("  [CCH ] hits=%lu misses=%lu hitRatio=%lu%% evict=%lu reject=%lu\n",
                  static_cast<unsigned long>(s.cache.hits),
                  static_cast<unsigned long>(s.cache.misses),
                  static_cast<unsigned long>(hitPct),
                  static_cast<unsigned long>(s.cache.evictions),
                  static_cast<unsigned long>(s.cache.admissionRejections));
    Serial.printf("  [IDX ] keys=%lu buckets=%u splits=%lu coll=%lu fallback=%u fbLookups=%lu\n",
                  static_cast<unsigned long>(s.index.activeKeys),
                  static_cast<unsigned>(s.index.bucketCount),
                  static_cast<unsigned long>(s.index.splits),
                  static_cast<unsigned long>(s.index.collisions),
                  s.index.fallbackMode ? 1u : 0u,
                  static_cast<unsigned long>(s.index.fallbackLookups));
    Serial.printf("  [STG ] logSize=%lu B skippedDup=%lu compactions=%lu\n",
                  static_cast<unsigned long>(s.storage.activeLogSize),
                  static_cast<unsigned long>(s.storage.skippedDuplicateWrites),
                  static_cast<unsigned long>(s.storage.compactions));

    printHeap("before end");
    gKv.end();
    printHeap("after end");
    benchYield();
}

static void runSizeMatrix() {
    Serial.printf("\n================================================================\n");
    Serial.printf("MATRIX: Key Lengths (8/16/32 B) x Value Sizes (4/32/256/1024 B)\n");
    Serial.printf("================================================================\n");

    gCfg = smartkv::Config::platformDefault();
    gCfg.storage.checkpointInterval = 0;
    gCfg.storage.autoCompaction = false;
    gCfg.storage.skipUnchangedWrites = false;
    gCfg.storage.deferredMaintenance = true;
    gCfg.logging.consoleLevel = smartkv::LogLevel::Error;
    gCfg.logging.serialPort = &Serial;

    if (gKv.begin(fsAdapter, "/matrix", false, gCfg)) {
        Serial.println("  ERROR matrix begin failed");
        return;
    }

    const size_t keyLens[3] = {8, 16, 32};
    const size_t valSizes[4] = {4, 32, 256, 1024};
    std::memset(gValueBuf, 0x5A, sizeof(gValueBuf));

    char key[40];
    for (size_t kl = 0; kl < 3; ++kl) {
        for (size_t vs = 0; vs < 4; ++vs) {
            gKv.clear();
            makeKey(key, keyLens[kl], kl * 10 + vs);

            const uint32_t tw0 = micros();
            const auto wec = gKv.putBytes(key, gValueBuf, valSizes[vs]);
            const uint32_t tw = micros() - tw0;

            size_t got = 0;
            const uint32_t tr0 = micros();
            const auto rec = gKv.getBytes(key, gValueBuf, sizeof(gValueBuf), got);
            const uint32_t tr = micros() - tr0;

            Serial.printf("  key=%2u B | val=%4u B | put=%6lu us (%s) | get=%6lu us (%s, %u B)\n",
                          static_cast<unsigned>(keyLens[kl]),
                          static_cast<unsigned>(valSizes[vs]),
                          static_cast<unsigned long>(tw),
                          wec ? smartkv::staticErrorMessage(wec) : "ok",
                          static_cast<unsigned long>(tr),
                          rec ? smartkv::staticErrorMessage(rec) : "ok",
                          static_cast<unsigned>(got));
            benchYield();
        }
    }

    if (gKv.maintenanceNeeded()) {
        gKv.tick();
    }
    gKv.end();
}

static void runRecoveryAndLeakTest() {
    Serial.printf("\n================================================================\n");
    Serial.printf("RELIABILITY: Checkpoint Reload + Repeated Init/End Heap Leak Check\n");
    Serial.printf("================================================================\n");

    gCfg = smartkv::Config::platformDefault();
    gCfg.storage.checkpointInterval = 8;
    gCfg.logging.consoleLevel = smartkv::LogLevel::Error;
    gCfg.logging.serialPort = &Serial;

    printHeap("start");
    for (uint8_t round = 0; round < 3; ++round) {
        const uint32_t t0 = micros();
        gKv.begin(fsAdapter, "/rel", false, gCfg);
        const uint32_t bootUs = micros() - t0;
        gKv.put<uint32_t>("round", round);
        gKv.checkpoint();
        gKv.end();
        Serial.printf("  Round %u: reload=%lu us | free=%lu B | maxBlock=%lu B\n",
                      static_cast<unsigned>(round),
                      static_cast<unsigned long>(bootUs),
                      static_cast<unsigned long>(ESP.getFreeHeap()),
                      static_cast<unsigned long>(maxFreeBlock()));
        benchYield();
    }
}

void setup() {
    Serial.begin(115200);
    delay(600);
    Serial.printf("\nSmartKV Professional Benchmark Suite [%s]\n", kTargetName);

    if (!LittleFS.begin()) {
        Serial.println("FATAL: LittleFS mount failed!");
        return;
    }

    smartkv::Config p = smartkv::Config::platformDefault();
    p.storage.checkpointInterval = 0;
    p.storage.autoCompaction = false;
    p.storage.keepLogHandleOpen = false;
    runProfile("1) Cache ON | keepOpen=false", p, 32);

    p.storage.keepLogHandleOpen = true;
    runProfile("2) Cache ON | keepOpen=true", p, 32);

    p.cache.enabled = false;
    runProfile("3) Cache OFF | Direct Flash", p, 32);

    p = smartkv::Config::ultraLowRam(640u);
    p.storage.checkpointInterval = 0;
    p.storage.autoCompaction = false;
    runProfile("4) UltraLowRam (640B hard cap)", p, 32);

    runSizeMatrix();
    runRecoveryAndLeakTest();
    Serial.println("\nBenchmark suite finished.");
}

void loop() {
    delay(10000);
}
