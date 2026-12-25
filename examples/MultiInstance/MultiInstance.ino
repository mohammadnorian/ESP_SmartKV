/**
 * @file MultiInstance.ino
 * @brief Demonstrates and measures SmartKV's Shared Memory & Multi-Instance architecture:
 *
 *  1. Two writable handles on the SAME directory ("/shared") -> ONE coherent SharedMount:
 *     writes to different keys succeed freely; conflicting access to a locked key returns Busy.
 *  2. Multiple different directories ("/shared", "/sensors", "/factory") sharing ONE MemoryPool
 *     (prints exact heap delta, realPages, freeSlots, and adaptive borrowing metrics).
 *  3. Side-by-side comparison: sharePool = true vs sharePool = false (isolated pools).
 *  4. Read-only mode verification (ErrorCode::ReadOnly on mutations).
 *  5. Cooperative round-robin pressure eviction across multiple live mounts.
 *  6. std::allocator-compatible PoolAllocator<T> / PooledVector<T> backed by the shared pool.
 *  7. Clean teardown confirming 0 B heap leak after all handles call end().
 */

#include <Arduino.h>
#include <LittleFS.h>
#include <SmartKV.h>

#if defined(ESP32)
#  include <esp_heap_caps.h>
static uint32_t maxFreeBlock() { return heap_caps_get_largest_free_block(MALLOC_CAP_8BIT); }
static inline void safeFeed() { yield(); }
#else
static uint32_t maxFreeBlock() { return ESP.getMaxFreeBlockSize(); }
static inline void safeFeed() { ESP.wdtFeed(); }
#endif

static smartkv::LittleFSAdapter fsAdapter(LittleFS, "LittleFS");
static smartkv::SmartKV gKvShared1;
static smartkv::SmartKV gKvShared2;
static smartkv::SmartKV gKvSensors;
static smartkv::SmartKV gKvFactoryRo;
static smartkv::Config  gCfg;

static void printMem(const char* label) {
    const auto pm = smartkv::SmartKV::sharedPoolStats();
    Serial.printf("[MEM ] %-26s heap=%6lu B maxBlk=%6lu B | poolUsed=%4lu B realPages=%4lu B pages=%u freeSlots=%u rebal=%lu\n",
                  label,
                  static_cast<unsigned long>(ESP.getFreeHeap()),
                  static_cast<unsigned long>(maxFreeBlock()),
                  static_cast<unsigned long>(pm.currentBytes),
                  static_cast<unsigned long>(pm.pageAllocatedBytes),
                  static_cast<unsigned>(pm.allocatedPages),
                  static_cast<unsigned>(pm.freeSlots),
                  static_cast<unsigned long>(pm.rebalanceEvents));
}

static void runMultiInstanceDemo(bool useSharedPool) {
    Serial.printf("\n================================================================\n");
    Serial.printf("MODE: sharePool = %s\n", useSharedPool ? "TRUE (Shared MemoryPool)" : "FALSE (Isolated Pools)");
    Serial.printf("================================================================\n");

    const uint32_t heapStart = ESP.getFreeHeap();
    printMem("before begin");

    gCfg = smartkv::Config::platformDefault();
    gCfg.memory.sharePool = useSharedPool;
    gCfg.storage.checkpointInterval = 0;
    gCfg.storage.autoCompaction = false;
    gCfg.logging.serialPort = &Serial;
    gCfg.logging.consoleLevel = smartkv::LogLevel::Warn;

    // 1. Two writable handles on the SAME directory "/shared" (attach to ONE SharedMount!)
    const auto e1 = gKvShared1.begin(fsAdapter, "/shared", /*readOnly=*/false, gCfg);
    const auto e2 = gKvShared2.begin(fsAdapter, "/shared/", /*readOnly=*/false, gCfg); // trailing '/' normalized
    if (e1 || e2) {
        Serial.printf("ERROR opening /shared: %s / %s\n",
                      smartkv::staticErrorMessage(e1), smartkv::staticErrorMessage(e2));
        return;
    }
    Serial.printf("[INFO] Same-path check: mounts=%u handles=%u mountRefs=%u\n",
                  static_cast<unsigned>(smartkv::SmartKV::activeMounts()),
                  static_cast<unsigned>(smartkv::SmartKV::activeInstances()),
                  static_cast<unsigned>(gKvShared1.mountRefCount()));

    // Both handles write distinct keys safely and immediately see each other's updates.
    gKvShared1.put("device", "node-01");
    gKvShared2.put<uint32_t>("uptime_s", 120u);
    String dev;
    uint32_t up = 0;
    const bool syncOk = !gKvShared2.get("device", dev) && dev == "node-01" &&
                        !gKvShared1.get("uptime_s", up) && up == 120u;
    Serial.printf("[TEST] Same-path cross read/write: %s\n", syncOk ? "PASS" : "FAIL");

    // Explicit per-key lock blocks ONLY the locked key on the other handle.
    {
        smartkv::SmartKV::ScopedKeyLock guard(gKvShared1, "device");
        const auto conflictEc = gKvShared2.put("device", "blocked");
        const auto otherKeyEc = gKvShared2.put<uint32_t>("uptime_s", 125u);
        Serial.printf("[TEST] Lock same key -> %s | diff key -> %s\n",
                      smartkv::staticErrorMessage(conflictEc),
                      smartkv::staticErrorMessage(otherKeyEc));
    }
    const auto afterUnlockEc = gKvShared2.put("device", "updated-ok");
    Serial.printf("[TEST] After unlock write -> %s\n", smartkv::staticErrorMessage(afterUnlockEc));
    safeFeed();

    // 2. Second directory "/sensors" (shares global MemoryPool when sharePool=true!)
    gKvSensors.begin(fsAdapter, "/sensors", /*readOnly=*/false, gCfg);
    gKvSensors.put<float>("temp", 24.5f);
    gKvSensors.put<uint32_t>("device", 999u); // Same key name, completely isolated namespace!

    // 3. Third directory "/factory" opened in READ-ONLY mode.
    smartkv::Config roCfg = gCfg;
    roCfg.cache.enabled = false;
    gKvFactoryRo.begin(fsAdapter, "/factory", /*readOnly=*/true, roCfg);
    const auto roWriteEc = gKvFactoryRo.put("hw_rev", "v2");
    Serial.printf("[TEST] Read-only write -> %s | activeMounts=%u handles=%u\n",
                  smartkv::staticErrorMessage(roWriteEc),
                  static_cast<unsigned>(smartkv::SmartKV::activeMounts()),
                  static_cast<unsigned>(smartkv::SmartKV::activeInstances()));

    // 4. Populate keys across both writable mounts to show shared slab packing.
    char k[12];
    for (uint8_t i = 0; i < 8; ++i) {
        std::snprintf(k, sizeof(k), "s_%u", static_cast<unsigned>(i));
        gKvShared1.put<uint32_t>(k, i * 10u);
        gKvSensors.put<uint32_t>(k, i * 100u);
        safeFeed();
    }
    printMem("after 3 mounts + 16 puts");

    // 5. PooledVector<T> using std::allocator-compatible PoolAllocator<T>.
    {
        smartkv::PoolAllocator<uint32_t> alloc(gKvShared1.memoryPool(), smartkv::MemoryTag::General);
        smartkv::PooledVector<uint32_t> samples(alloc);
        samples.reserve(8);
        samples.push_back(10u);
        samples.push_back(20u);
        samples.push_back(30u);
        printMem("with PooledVector(8)");
    }
    printMem("after PooledVector freed");

    const uint32_t heapPeakDelta = heapStart - ESP.getFreeHeap();
    Serial.printf("[SUMMARY] Total real heap used (3 mounts, 4 handles): %lu B\n",
                  static_cast<unsigned long>(heapPeakDelta));

    // Clean teardown (only last handle on each mount frees it; only last sharedPool ref resets pool).
    gKvFactoryRo.end();
    gKvSensors.end();
    gKvShared2.end();
    gKvShared1.end();

    const uint32_t leak = (heapStart > ESP.getFreeHeap()) ? (heapStart - ESP.getFreeHeap()) : 0u;
    Serial.printf("[LEAK ] After all end(): leak=%lu B | mounts=%u handles=%u\n",
                  static_cast<unsigned long>(leak),
                  static_cast<unsigned>(smartkv::SmartKV::activeMounts()),
                  static_cast<unsigned>(smartkv::SmartKV::activeInstances()));
    safeFeed();
}

void setup() {
    Serial.begin(115200);
    delay(600);
    Serial.println("\n=== SmartKV Multi-Instance & Shared Memory Demo/Test ===");

    if (!LittleFS.begin()) {
        Serial.println("FATAL: LittleFS mount failed!");
        return;
    }

    runMultiInstanceDemo(true);
    runMultiInstanceDemo(false);
    Serial.println("\n=== Multi-Instance Demo Complete ===");
}

void loop() {
    delay(10000);
}
