/**
 * @file test_main.cpp
 * @brief Comprehensive standalone / PlatformIO native test suite for SmartKV.
 */

#include <array>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "MockFilesystem.h"
#include "SmartKV.h"

namespace {

int gPassed = 0;
int gFailed = 0;

#define CHECK(cond)                                                               \
    do {                                                                          \
        if (!(cond)) {                                                            \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            ++gFailed;                                                            \
            return;                                                               \
        }                                                                         \
    } while (0)

struct CustomPacket {
    uint16_t id = 0;
    float value = 0.0f;
    bool active = false;
};

struct AutoIdPacket {
    uint16_t code = 0;
    int16_t delta = 0;
};

} // namespace

namespace smartkv {
template <>
struct Serializer<CustomPacket> {
    static constexpr bool supported = true;
    static constexpr TypeId typeId = TypeIds::kCustomBase + 7u;
    static constexpr FormatVersion version = 1u;

    static size_t encodedSize(const CustomPacket&) noexcept { return 7u; }

    static std::error_code serialize(const CustomPacket& v, IWriter& w) noexcept {
        auto ec = Serializer<uint16_t>::serialize(v.id, w);
        if (!ec) ec = Serializer<float>::serialize(v.value, w);
        if (!ec) ec = Serializer<bool>::serialize(v.active, w);
        return ec;
    }

    static std::error_code deserialize(CustomPacket& out, IReader& r) noexcept {
        auto ec = Serializer<uint16_t>::deserialize(out.id, r);
        if (!ec) ec = Serializer<float>::deserialize(out.value, r);
        if (!ec) ec = Serializer<bool>::deserialize(out.active, r);
        return ec;
    }
};

// Notice: NO manual typeId declared here — SmartKV assigns one automatically at compile time!
template <>
struct Serializer<AutoIdPacket> {
    static constexpr bool supported = true;
    static constexpr FormatVersion version = 1u;

    static size_t encodedSize(const AutoIdPacket&) noexcept { return 4u; }

    static std::error_code serialize(const AutoIdPacket& v, IWriter& w) noexcept {
        auto ec = Serializer<uint16_t>::serialize(v.code, w);
        if (!ec) ec = Serializer<int16_t>::serialize(v.delta, w);
        return ec;
    }

    static std::error_code deserialize(AutoIdPacket& out, IReader& r) noexcept {
        auto ec = Serializer<uint16_t>::deserialize(out.code, r);
        if (!ec) ec = Serializer<int16_t>::deserialize(out.delta, r);
        return ec;
    }
};
} // namespace smartkv

static void testHashAndCrc() {
    const char* vector = "123456789";
    const smartkv::Checksum c = smartkv::crc32(vector, 9);
    CHECK(c == 0xCBF43926u);

    const smartkv::KeyHash h1 = smartkv::xxhash32("alpha", 5);
    const smartkv::KeyHash h2 = smartkv::xxhash32("beta", 4);
    CHECK(h1 != h2);
    CHECK(smartkv::xxhash32("alpha", 5) == h1);
    ++gPassed;
}

static void testErrorCodes() {
    std::error_code ec = smartkv::ErrorCode::KeyNotFound;
    CHECK(ec);
    CHECK(smartkv::isError(ec, smartkv::ErrorCode::KeyNotFound));
    CHECK(std::strcmp(ec.category().name(), "smartkv") == 0);
    CHECK(std::strcmp(smartkv::staticErrorMessage(ec), "Key not found") == 0);
    CHECK(!smartkv::ok());
    ++gPassed;
}

static void testMemoryPool() {
    smartkv::MemoryConfig mc{};
    mc.maxTotalBytes = 512;
    mc.maxIndexBytes = 256;
    mc.maxCacheBytes = 256;
    mc.maxTotalPages = 4;
    mc.releaseEmptyPages = true;
    mc.adaptiveBalancing = false; // This test verifies strict per-tag limits without borrowing.

    smartkv::MemoryPool pool;
    pool.configure(mc);
    CHECK(pool.stats().allocatedPages == 0);

    void* a = pool.allocate(16, smartkv::MemoryTag::Index);
    void* b = pool.allocate(64, smartkv::MemoryTag::Cache);
    CHECK(a != nullptr && b != nullptr);
    CHECK(pool.stats().currentBytes == 80);
    CHECK(pool.stats().indexBytes == 16);
    CHECK(pool.stats().cacheBytes == 64);

    // Exhaust index budget (256 B max).
    void* c = pool.allocate(256, smartkv::MemoryTag::Index);
    CHECK(c == nullptr);
    CHECK(pool.stats().allocationFailures == 1);

    pool.deallocate(a, 16, smartkv::MemoryTag::Index);
    pool.deallocate(b, 64, smartkv::MemoryTag::Cache);
    CHECK(pool.stats().currentBytes == 0);
    CHECK(pool.stats().allocatedPages == 0);
    ++gPassed;
}

static void testTinyLfuCache() {
    smartkv::MemoryConfig mc{};
    mc.maxTotalBytes = 4096;
    mc.maxCacheBytes = 4096;
    mc.maxTotalPages = 32;

    smartkv::MemoryPool pool;
    pool.configure(mc);

    smartkv::CacheConfig cc{};
    cc.enabled = true;
    cc.policy = smartkv::CachePolicy::TinyLFU;
    cc.maxEntries = 3;
    cc.maxBytes = 256;
    cc.maxCachedValueSize = 64;
    cc.frequencySketchWidth = 32;
    cc.agingInterval = 32;

    smartkv::CacheEngine cache;
    CHECK(!cache.init(&pool, cc));

    const uint8_t v[4] = {1, 2, 3, 4};
    auto putKey = [&](const char* k) {
        const auto h = smartkv::xxhash32(k, std::strlen(k));
        cache.recordAccess(h);
        return cache.put(h, reinterpret_cast<const uint8_t*>(k),
                         static_cast<smartkv::KeyLength>(std::strlen(k)),
                         v, 4, smartkv::TypeIds::kUint32, 1);
    };

    CHECK(putKey("k1"));
    CHECK(putKey("k2"));
    CHECK(putKey("k3"));

    // Heat up k1, k2, k3 heavily so cold "cold" key gets rejected by TinyLFU.
    uint8_t out[16];
    smartkv::ValueLength len = 0;
    smartkv::TypeId t = 0;
    smartkv::FormatVersion fv = 0;
    for (int i = 0; i < 6; ++i) {
        cache.get(smartkv::xxhash32("k1", 2), reinterpret_cast<const uint8_t*>("k1"), 2, out, sizeof(out), len, t, fv);
        cache.get(smartkv::xxhash32("k2", 2), reinterpret_cast<const uint8_t*>("k2"), 2, out, sizeof(out), len, t, fv);
        cache.get(smartkv::xxhash32("k3", 2), reinterpret_cast<const uint8_t*>("k3"), 2, out, sizeof(out), len, t, fv);
    }

    CHECK(!putKey("cold"));
    CHECK(cache.stats().admissionRejections >= 1);

    cache.age();
    CHECK(cache.stats().agingEvents >= 1);
    cache.shutdown();
    CHECK(pool.stats().currentBytes == 0);
    ++gPassed;
}

static void testEndToEndStorageAndTypes() {
    smartkv_test::MockFilesystem fs;
    smartkv::SmartKV kv;
    smartkv::Config cfg = smartkv::Config::esp8266Default();
    cfg.storage.checkpointInterval = 0; // Manual checkpoint testing.
    cfg.storage.autoCompaction = false;
    cfg.logging.consoleLevel = smartkv::LogLevel::Off;

    CHECK(!kv.begin(fs, cfg));

    CHECK(!kv.put<int32_t>("counter", -12345));
    CHECK(!kv.put<float>("pi", 3.14159f));
    CHECK(!kv.put("greeting", "hello world"));

    CustomPacket pkt{99, 2.5f, true};
    CHECK(!kv.put("pkt", pkt));

    // Automatic compile-time TypeId (no manual typeId declared in Serializer<AutoIdPacket>).
    static_assert(smartkv::resolveTypeId<AutoIdPacket>() >= smartkv::TypeIds::kCustomBase,
                  "Auto TypeId must be in custom range");
    static_assert(smartkv::resolveTypeId<AutoIdPacket>() == smartkv::autoTypeIdFor<AutoIdPacket>(),
                  "Auto TypeId must be deterministic");
    static_assert(smartkv::resolveTypeId<CustomPacket>() == smartkv::TypeIds::kCustomBase + 7u,
                  "Explicit TypeId must still take precedence");
    AutoIdPacket ap{42u, -7};
    CHECK(!kv.put("auto_pkt", ap));
    AutoIdPacket apOut{};
    CHECK(!kv.get("auto_pkt", apOut) && apOut.code == 42u && apOut.delta == -7);
    CHECK(smartkv::isError(kv.get<CustomPacket>("auto_pkt", pkt), smartkv::ErrorCode::TypeMismatch));

    std::vector<std::pair<std::string, int32_t>> pairs = {{"a", 1}, {"bb", 22}};
    CHECK(!kv.put("pairs", pairs));

    std::array<uint16_t, 3> arr = {10, 20, 30};
    CHECK(!kv.put("arr", arr));

    // Verify reads & type mismatch check.
    int32_t c = 0;
    CHECK(!kv.get<int32_t>("counter", c) && c == -12345);
    float f = 0;
    CHECK(!kv.get<float>("pi", f) && std::fabs(f - 3.14159f) < 1e-5f);
    std::string s;
    CHECK(!kv.get<std::string>("greeting", s) && s == "hello world");
    CHECK(smartkv::isError(kv.get<int32_t>("greeting", c), smartkv::ErrorCode::TypeMismatch));

    CustomPacket pktOut{};
    CHECK(!kv.get("pkt", pktOut) && pktOut.id == 99 && pktOut.active && std::fabs(pktOut.value - 2.5f) < 1e-5f);

    std::vector<std::pair<std::string, int32_t>> pairsOut;
    CHECK(!kv.get("pairs", pairsOut) && pairsOut.size() == 2 && pairsOut[1].first == "bb" && pairsOut[1].second == 22);

    std::array<uint16_t, 3> arrOut{};
    CHECK(!kv.get("arr", arrOut) && arrOut[0] == 10 && arrOut[2] == 30);

    // Update, remove, exists.
    CHECK(!kv.put<int32_t>("counter", 777));
    CHECK(!kv.remove("greeting"));
    CHECK(!kv.exists("greeting"));
    CHECK(kv.exists("counter"));

    // Checkpoint & compaction.
    CHECK(!kv.checkpoint());
    CHECK(!kv.compact());

    uint32_t valid = 0, corrupt = 0;
    CHECK(!kv.verifyIntegrity(valid, corrupt) && corrupt == 0 && valid >= 5);

    // Simulate power loss by appending garbage tail bytes and restarting.
    auto* dataFile = fs.rawFile("/smartkv/data_1.log");
    CHECK(dataFile != nullptr);
    dataFile->push_back(0xDE);
    dataFile->push_back(0xAD);
    dataFile->push_back(0xBE);
    kv.end();

    smartkv::SmartKV kv2;
    CHECK(!kv2.begin(fs, cfg));
    int32_t c2 = 0;
    CHECK(!kv2.get<int32_t>("counter", c2) && c2 == 777);
    CHECK(!kv2.exists("greeting"));
    CHECK(kv2.stats().storage.skippedCorruptRecords >= 1);
    kv2.end();
    ++gPassed;
}

static void testPersistentLoggingAndRotation() {
#if SKV_ENABLE_PERSISTENT_LOG
    smartkv_test::MockFilesystem fs;
    smartkv::LogConfig lc{};
    lc.enabled = true;
    lc.consoleLevel = smartkv::LogLevel::Off;
    lc.persistentEnabled = true;
    lc.persistentLevel = smartkv::LogLevel::Info;
    lc.persistentPath = "/diag.log";
    lc.maxLogFileSize = 256;
    lc.maxLogFiles = 2;
    lc.flushEveryEntries = 1;

    smartkv::Logger logger;
    CHECK(!logger.configure(lc));
    logger.attachFilesystem(&fs);

    for (int i = 0; i < 12; ++i) {
        logger.log(smartkv::LogLevel::Info, smartkv::ModuleId::Core, "TST",
                   "Diagnostic event number %d for rotation check", i);
    }
    CHECK(logger.stats().writtenEntries >= 10);
    CHECK(logger.stats().rotations >= 1);
    CHECK(fs.exists("/diag.log"));
    CHECK(fs.exists("/diag.log.1"));
    logger.attachFilesystem(nullptr);
#endif
    ++gPassed;
}

static void testMultiInstanceSharedPoolAndReadOnly() {
    smartkv_test::MockFilesystem fs;
    smartkv::Config cfg = smartkv::Config::esp8266Default();
    cfg.storage.checkpointInterval = 0;
    cfg.storage.autoCompaction = false;
    cfg.memory.sharePool = true;
    cfg.logging.consoleLevel = smartkv::LogLevel::Off;

    smartkv::SmartKV kvA;
    smartkv::SmartKV kvB;
    smartkv::SmartKV kvA2;

    CHECK(!kvA.begin(fs, "/ns_a/", /*readOnly=*/false, cfg));
    CHECK(std::strcmp(kvA.baseDir(), "/ns_a") == 0);
    CHECK(kvA.isUsingSharedPool());
    CHECK(smartkv::SmartKV::activeMounts() == 1);
    CHECK(smartkv::SmartKV::activeInstances() == 1);

    CHECK(!kvB.begin(fs, "/ns_b", /*readOnly=*/false, cfg));
    CHECK(kvB.isUsingSharedPool());
    CHECK(smartkv::SmartKV::activeMounts() == 2);
    CHECK(smartkv::SmartKV::activeInstances() == 2);

    // Second writable handle on SAME normalized path attaches safely to the SAME SharedMount!
    CHECK(!kvA2.begin(fs, "/ns_a", /*readOnly=*/false, cfg));
    CHECK(kvA2.isSharingMount());
    CHECK(kvA.mountRefCount() == 2);
    CHECK(smartkv::SmartKV::activeMounts() == 2);
    CHECK(smartkv::SmartKV::activeInstances() == 3);

    // Different keys written concurrently across kvA & kvA2 both succeed and see each other immediately.
    CHECK(!kvA.put<int32_t>("k1", 111));
    CHECK(!kvA2.put<int32_t>("k2", 222));
    CHECK(!kvB.put<int32_t>("k1", 999)); // Isolated directory!

    int32_t v = 0;
    CHECK(!kvA2.get<int32_t>("k1", v) && v == 111);
    CHECK(!kvA.get<int32_t>("k2", v) && v == 222);
    CHECK(!kvB.get<int32_t>("k1", v) && v == 999);

    // Per-key lock: locking "k1" via kvA blocks kvA2 from touching "k1" (Busy),
    // while allowing kvA2 to write "k2" without issue!
    {
        smartkv::SmartKV::ScopedKeyLock lock(kvA, "k1");
        CHECK(lock.locked());
        CHECK(smartkv::isError(kvA2.put<int32_t>("k1", 333), smartkv::ErrorCode::Busy));
        CHECK(smartkv::isError(kvA2.remove("k1"), smartkv::ErrorCode::Busy));
        CHECK(!kvA2.put<int32_t>("k2", 444));
        CHECK(!kvA.put<int32_t>("k1", 555)); // Lock owner may update its own locked key.
    }
    CHECK(!kvA2.put<int32_t>("k1", 666)); // Now succeeds after unlock!

    // PoolAllocator<T> / PooledVector<T> std::allocator integration test.
    const uint32_t memBefore = smartkv::SmartKV::sharedPoolStats().currentBytes;
    {
        smartkv::PoolAllocator<uint32_t> alloc(kvA.memoryPool(), smartkv::MemoryTag::General);
        smartkv::PooledVector<uint32_t> vec(alloc);
        vec.reserve(8); // 32 bytes exact slab class.
        vec.push_back(42u);
        vec.push_back(99u);
        CHECK(smartkv::SmartKV::sharedPoolStats().currentBytes >= memBefore + 32u);
    }
    CHECK(smartkv::SmartKV::sharedPoolStats().currentBytes == memBefore);

    // Read-only handle sharing the same mount still blocks mutations on itself.
    kvA.end();
    kvA2.end();
    smartkv::SmartKV kvRo1;
    smartkv::SmartKV kvRo2;
    CHECK(!kvRo1.begin(fs, "/ns_a", /*readOnly=*/true, cfg));
    CHECK(!kvRo2.begin(fs, "/ns_a", /*readOnly=*/true, cfg));
    CHECK(kvRo1.isReadOnly());
    CHECK(!kvRo1.get<int32_t>("k1", v) && v == 666);
    CHECK(smartkv::isError(kvRo1.put<int32_t>("k1", 999), smartkv::ErrorCode::ReadOnly));
    CHECK(smartkv::isError(kvRo1.remove("k1"), smartkv::ErrorCode::ReadOnly));
    CHECK(smartkv::isError(kvRo1.compact(), smartkv::ErrorCode::ReadOnly));
    CHECK(smartkv::isError(kvRo1.checkpoint(), smartkv::ErrorCode::ReadOnly));
    CHECK(smartkv::isError(kvRo1.clear(), smartkv::ErrorCode::ReadOnly));

    kvRo1.end();
    kvRo2.end();
    kvB.end();
    CHECK(smartkv::SmartKV::activeInstances() == 0);
    CHECK(smartkv::SmartKV::activeMounts() == 0);
    CHECK(smartkv::SmartKV::sharedPoolStats().currentBytes == 0);
    ++gPassed;
}

static void testRamBudget1024AndAdaptiveBalancer() {
    // 1. Verify Config::withRamBudget(1024) fits strictly inside 1024 B dynamic pool budget.
    smartkv_test::MockFilesystem fs;
    smartkv::Config micro = smartkv::Config::withRamBudget(1024u, true);
    micro.logging.consoleLevel = smartkv::LogLevel::Off;
    CHECK(!smartkv::validateConfig(micro));
    CHECK(micro.memory.maxTotalBytes == 1024u);
    CHECK(micro.memory.compactPages);
    CHECK(micro.memory.adaptiveBalancing);

    smartkv::SmartKV kv;
    CHECK(!kv.begin(fs, "/micro", false, micro));
    CHECK(kv.stats().memory.currentBytes <= 1024u);

    for (uint8_t i = 0; i < 8; ++i) {
        std::string k = "k" + std::to_string(i);
        CHECK(!kv.put<uint32_t>(k, 100u + i));
    }
    CHECK(kv.stats().memory.currentBytes <= 1024u);
    CHECK(kv.stats().memory.pageAllocatedBytes <= 1024u);

    // 2. Verify ultraLowRam(640) hard-caps REAL page bytes (incl. headers) and falls back cleanly.
    kv.end();
    smartkv::Config ultra = smartkv::Config::ultraLowRam(640u);
    ultra.logging.consoleLevel = smartkv::LogLevel::Off;
    CHECK(!smartkv::validateConfig(ultra));
    CHECK(!ultra.cache.enabled);
    CHECK(ultra.memory.enforceHardPageLimit);
    CHECK(!kv.begin(fs, "/ultra", false, ultra));
    for (uint8_t i = 0; i < 20; ++i) {
        std::string k = "u" + std::to_string(i);
        CHECK(!kv.put<uint16_t>(k, i)); // Data stays persisted even if index hits 640 B cap!
    }
    CHECK(kv.stats().memory.pageAllocatedBytes <= 640u);
    uint16_t uv = 0;
    CHECK(!kv.get<uint16_t>("u19", uv) && uv == 19u);
    kv.end();

    // 3. Direct adaptive borrowing test: Cache borrows idle Index slack, then Index reclaims it.
    smartkv::MemoryConfig mc{};
    mc.maxTotalBytes = 1024u;
    mc.maxIndexBytes = 512u;
    mc.maxCacheBytes = 256u;
    mc.minIndexReserveBytes = 256u;
    mc.compactPages = true;
    mc.adaptiveBalancing = true;

    struct ReclaimCtx {
        void* cachePtrs[8]{};
        size_t cacheSizes[8]{};
        uint8_t count = 0;
        smartkv::MemoryPool* pool = nullptr;
    } rctx;

    smartkv::MemoryPool pool;
    rctx.pool = &pool;
    pool.configure(mc);
    pool.setPressureCallback([](size_t, void* ud) -> bool {
        auto* c = static_cast<ReclaimCtx*>(ud);
        if (c->count == 0) return false;
        --c->count;
        c->pool->deallocate(c->cachePtrs[c->count], c->cacheSizes[c->count], smartkv::MemoryTag::Cache);
        return true;
    }, &rctx);

    // Cache uses 256 B (normal limit) + borrows 256 B from idle Index slack!
    for (int i = 0; i < 4; ++i) {
        void* p = pool.allocate(128u, smartkv::MemoryTag::Cache);
        CHECK(p != nullptr);
        rctx.cachePtrs[rctx.count] = p;
        rctx.cacheSizes[rctx.count] = 128u;
        ++rctx.count;
    }
    CHECK(pool.stats().cacheBytes == 512u);
    CHECK(pool.stats().borrowedToCacheBytes == 256u);
    CHECK(pool.stats().rebalanceEvents >= 1u);

    // Now Index demands 512 B + 128 B = 640 B -> pool reclaims borrowed Cache memory automatically!
    void* idxBlock = pool.allocate(256u, smartkv::MemoryTag::Index);
    CHECK(idxBlock != nullptr);
    void* idxBlock2 = pool.allocate(256u, smartkv::MemoryTag::Index);
    CHECK(idxBlock2 != nullptr);
    CHECK(pool.stats().currentBytes <= 1024u);
    CHECK(pool.stats().indexBytes == 512u);

    pool.deallocate(idxBlock, 256u, smartkv::MemoryTag::Index);
    pool.deallocate(idxBlock2, 256u, smartkv::MemoryTag::Index);
    while (rctx.count > 0) {
        --rctx.count;
        pool.deallocate(rctx.cachePtrs[rctx.count], rctx.cacheSizes[rctx.count], smartkv::MemoryTag::Cache);
    }
    CHECK(pool.stats().currentBytes == 0u);
    ++gPassed;
}

static void testErrorCallbackAndRecursionGuard() {
    smartkv::SmartKV::clearErrorStats();
    smartkv_test::MockFilesystem fs;
    smartkv::Config cfg = smartkv::Config::ultraLowRam(640u);
    cfg.logging.consoleLevel = smartkv::LogLevel::Off;

    struct CbCtx {
        uint32_t calls = 0;
        smartkv::ErrorCode lastCode = smartkv::ErrorCode::Success;
        smartkv::SmartKV* kv = nullptr;
    } ctx;

    smartkv::SmartKV kv;
    ctx.kv = &kv;
    kv.setErrorCallback([](const smartkv::ErrorEvent& ev, void* ud) {
        auto* c = static_cast<CbCtx*>(ud);
        ++c->calls;
        c->lastCode = static_cast<smartkv::ErrorCode>(ev.code.value());
        // Intentionally trigger another error inside callback to confirm recursion guard works!
        (void)c->kv->put<int32_t>("", 1);
    }, &ctx);

    CHECK(!kv.begin(fs, "/err_test", /*readOnly=*/true, cfg));
    CHECK(smartkv::isError(kv.put<int32_t>("x", 1), smartkv::ErrorCode::ReadOnly));
    CHECK(ctx.calls == 1u); // Recursion blocked!
    CHECK(ctx.lastCode == smartkv::ErrorCode::ReadOnly);
    CHECK(smartkv::isError(smartkv::SmartKV::lastError(), smartkv::ErrorCode::InvalidKey) ||
          smartkv::isError(smartkv::SmartKV::lastError(), smartkv::ErrorCode::ReadOnly));
    CHECK(smartkv::SmartKV::errorCount() >= 1u);

    kv.end();
    smartkv::SmartKV::clearErrorStats();
    ++gPassed;
}

static void testSkipUnchangedAndBatchWrite() {
    smartkv_test::MockFilesystem fs;
    smartkv::Config cfg = smartkv::Config::esp8266Default();
    cfg.storage.checkpointInterval = 0;
    cfg.storage.autoCompaction = false;
    cfg.storage.skipUnchangedWrites = true;
    cfg.logging.consoleLevel = smartkv::LogLevel::Off;

    smartkv::SmartKV kv;
    CHECK(!kv.begin(fs, "/batch_ns", false, cfg));

    // Writing same value twice must skip the 2nd flash append!
    CHECK(!kv.put<uint32_t>("freq", 1000u));
    const uint32_t logSize1 = kv.stats().storage.activeLogSize;
    CHECK(!kv.put<uint32_t>("freq", 1000u));
    CHECK(kv.stats().storage.activeLogSize == logSize1);
    CHECK(kv.stats().storage.skippedDuplicateWrites == 1u);

    // Changing the value appends normally.
    CHECK(!kv.put<uint32_t>("freq", 2000u));
    CHECK(kv.stats().storage.activeLogSize > logSize1);

    // Single-handle batch write with ONE flush().
    const uint8_t b1[2] = {0xAA, 0xBB};
    const uint8_t b2[3] = {1, 2, 3};
    smartkv::BatchWriteItem items[2] = {
        {"bin1", smartkv::ByteSpan(b1, 2), smartkv::TypeIds::kBlob, 1},
        {"bin2", smartkv::ByteSpan(b2, 3), smartkv::TypeIds::kBlob, 1}
    };
    size_t completed = 0;
    CHECK(!kv.putBatch(items, 2, &completed));
    CHECK(completed == 2u);

    uint8_t out[8]{};
    size_t got = 0;
    CHECK(!kv.getBytes("bin2", out, sizeof(out), got) && got == 3u && out[2] == 3u);

    kv.end();
    ++gPassed;
}

static void testKeepOpenFallbackCompactTickAndForEachKey() {
    smartkv_test::MockFilesystem fs;

    // 1. keepLogHandleOpen + deferredMaintenance + tick() + forEachKey()/countKeys()
    smartkv::Config cfg = smartkv::Config::esp8266Default();
    cfg.storage.keepLogHandleOpen = true;
    cfg.storage.deferredMaintenance = true;
    cfg.storage.checkpointInterval = 3;
    cfg.storage.autoCompaction = false;
    cfg.logging.consoleLevel = smartkv::LogLevel::Off;

    smartkv::SmartKV kv;
    CHECK(!kv.begin(fs, "/adv", false, cfg));
    CHECK(!kv.put<uint32_t>("wifi_ssid", 1));
    CHECK(!kv.put<uint32_t>("wifi_pass", 2));
    CHECK(!kv.put<uint32_t>("mqtt_host", 3));
    CHECK(kv.maintenanceNeeded());
    CHECK(!kv.tick()); // Runs deferred checkpoint!
    CHECK(kv.stats().storage.checkpoints >= 1u);

    // Prefix filtering.
    CHECK(kv.countKeys() == 3u);
    CHECK(kv.countKeys("wifi_") == 2u);
    CHECK(kv.countKeys("mqtt_") == 1u);
    uint32_t visited = 0;
    auto vis = [](const char*, smartkv::ValueLength, smartkv::TypeId, void* ud) -> bool {
        ++(*static_cast<uint32_t*>(ud));
        return true;
    };
    CHECK(!kv.forEachKey("wifi_", vis, &visited) && visited == 2u);

    // Verify retained read handle stays safe across updates.
    uint32_t out = 0;
    CHECK(!kv.get<uint32_t>("wifi_ssid", out) && out == 1u);
    CHECK(!kv.put<uint32_t>("wifi_ssid", 99u));
    CHECK(!kv.get<uint32_t>("wifi_ssid", out) && out == 99u);
    kv.end();

    // 2. Fallback mode streaming compaction test.
    smartkv::Config fb = smartkv::Config::ultraLowRam(512u);
    fb.storage.maxActiveKeys = 4u; // Force fallback mode quickly.
    fb.storage.checkpointInterval = 0;
    fb.storage.autoCompaction = false;
    fb.logging.consoleLevel = smartkv::LogLevel::Off;

    smartkv::SmartKV kvFb;
    CHECK(!kvFb.begin(fs, "/fb", false, fb));
    for (uint8_t i = 0; i < 8; ++i) {
        std::string k = "f" + std::to_string(i);
        CHECK(!kvFb.put<uint16_t>(k, i));
    }
    CHECK(kvFb.stats().index.fallbackMode);
    CHECK(!kvFb.put<uint16_t>("f7", 777u));
    CHECK(!kvFb.remove("f0"));
    CHECK(!kvFb.compact()); // Must succeed using streaming compactFallback()!
    uint16_t fv = 0;
    CHECK(!kvFb.get<uint16_t>("f7", fv) && fv == 777u);
    CHECK(!kvFb.exists("f0"));
    kvFb.end();
    ++gPassed;
}

static void testCompressionAndExternalBlobs() {
    smartkv_test::MockFilesystem fs;
    smartkv::Config cfg = smartkv::Config::esp8266Default();
    cfg.storage.enableCompression = true;
    cfg.storage.compressMinSize = 32u;
    cfg.storage.externalBlobThreshold = 256u;
    cfg.storage.maxValueSize = 4096u;
    cfg.storage.checkpointInterval = 0;
    cfg.storage.autoCompaction = false;
    cfg.logging.consoleLevel = smartkv::LogLevel::Off;

    smartkv::SmartKV kv;
    CHECK(!kv.begin(fs, "/v11", false, cfg));

    // 1. Inline RLE-compressed value (128 B repetitive JSON-like data < 256 B threshold).
    std::string inlineRep(128u, 'A');
    inlineRep += "END";
    CHECK(!kv.put<std::string>("rep_inline", inlineRep));
    CHECK(kv.stats().storage.compressedWrites >= 1u);
    CHECK(kv.stats().storage.compressionBytesSaved > 50u);

    std::string gotInline;
    CHECK(!kv.get<std::string>("rep_inline", gotInline));
    CHECK(gotInline == inlineRep);

    // 2. External blob offload (1024 B >= 256 B threshold) with RLE compression.
    std::vector<uint8_t> bigBlob(1024u, 0x00u);
    for (size_t i = 0; i < 16u; ++i) {
        bigBlob[i] = static_cast<uint8_t>(i + 1u);
    }
    bigBlob[1023u] = 0xEEu;
    CHECK(!kv.putBytes("big", bigBlob.data(), bigBlob.size()));
    CHECK(kv.stats().storage.externalBlobsWritten == 1u);

    // getSize reports logical rawSize (1024 B), NOT 16-byte descriptor size.
    smartkv::ValueLength sz = 0;
    CHECK(!kv.getSize("big", sz) && sz == 1024u);

    // Transparent read returns exact original 1024 B.
    std::vector<uint8_t> outBlob(1024u, 0xFFu);
    size_t gotLen = 0;
    CHECK(!kv.getBytes("big", outBlob.data(), outBlob.size(), gotLen));
    CHECK(gotLen == 1024u && outBlob == bigBlob);

    // Removing external blob key cleans up blob file safely.
    CHECK(!kv.remove("big"));
    CHECK(!kv.exists("big"));
    kv.end();
    ++gPassed;
}

static void testStreamSliceAndValueStream() {
    smartkv_test::MockFilesystem fs;

    // 1. Callback streaming & direct slicing on inline and external uncompressed values.
    {
        smartkv::Config cfg = smartkv::Config::esp8266Default();
        cfg.storage.enableCompression = false;
        cfg.storage.externalBlobThreshold = 300u;
        cfg.storage.maxValueSize = 1024u;
        cfg.storage.checkpointInterval = 0;
        cfg.storage.autoCompaction = false;
        cfg.logging.consoleLevel = smartkv::LogLevel::Off;

        smartkv::SmartKV kv;
        CHECK(!kv.begin(fs, "/stream_ns", false, cfg));

        std::vector<uint8_t> inlineData(160u);
        for (size_t i = 0; i < inlineData.size(); ++i) inlineData[i] = static_cast<uint8_t>(i);
        CHECK(!kv.putBytes("inl", inlineData.data(), inlineData.size()));

        std::vector<uint8_t> blobData(400u);
        for (size_t i = 0; i < blobData.size(); ++i) blobData[i] = static_cast<uint8_t>((i * 3u) & 0xFFu);
        CHECK(!kv.putBytes("blb", blobData.data(), blobData.size()));

        // Full stream check (inline).
        struct StreamCtx {
            std::vector<uint8_t> collected;
            size_t chunks = 0;
            size_t stopAfter = 0;
        } sctx;
        auto visitor = [](const uint8_t* chunk, size_t len, size_t off, size_t total, void* ud) -> bool {
            auto* c = static_cast<StreamCtx*>(ud);
            if (off != c->collected.size() || off + len > total) return false;
            c->collected.insert(c->collected.end(), chunk, chunk + len);
            ++c->chunks;
            return (c->stopAfter == 0u || c->chunks < c->stopAfter);
        };
        CHECK(!kv.streamValue("inl", visitor, &sctx, 32u));
        CHECK(sctx.collected == inlineData && sctx.chunks == 5u);

        // Early stop check (external blob).
        sctx.collected.clear();
        sctx.chunks = 0;
        sctx.stopAfter = 2u;
        CHECK(!kv.streamValue("blb", visitor, &sctx, 50u));
        CHECK(sctx.chunks == 2u && sctx.collected.size() == 100u);

        // readSlice checks (middle, EOF clamp, past-EOF).
        uint8_t slice[20]{};
        size_t got = 0;
        CHECK(!kv.readSlice("inl", 10u, slice, 16u, got) && got == 16u && slice[0] == 10u && slice[15] == 25u);
        CHECK(!kv.readSlice("inl", 155u, slice, 20u, got) && got == 5u && slice[4] == 159u);
        CHECK(!kv.readSlice("inl", 200u, slice, 8u, got) && got == 0u);
        CHECK(!kv.readSlice("blb", 123u, slice, 10u, got) && got == 10u &&
              slice[0] == static_cast<uint8_t>((123u * 3u) & 0xFFu));

        // ValueStream checks (uncompressed inline & external, peek, read, seek, readInto).
        {
            smartkv::ValueStream missing = kv.openStream("does_not_exist");
            CHECK(!missing && smartkv::isError(missing.error(), smartkv::ErrorCode::KeyNotFound));

            smartkv::ValueStream vs = kv.openStream("inl");
            CHECK(vs && vs.size() == 160u && vs.available() == 160 && !vs.isCompressed());
            CHECK(vs.peek() == 0 && vs.position() == 0u);
            CHECK(vs.read() == 0 && vs.read() == 1 && vs.position() == 2u);
            CHECK(vs.seek(100u) && vs.position() == 100u && vs.peek() == 100);
            uint8_t chunk[20]{};
            CHECK(vs.readInto(chunk, 20u) == 20u && chunk[0] == 100u && chunk[19] == 119u);
            CHECK(vs.seek(10u) && vs.read() == 10);

            smartkv::ValueStream bs = kv.openStream("blb");
            CHECK(bs && bs.size() == 400u && !bs.isCompressed());
            CHECK(bs.seek(350u));
            std::vector<uint8_t> tail(60u, 0u);
            CHECK(bs.readInto(tail.data(), tail.size()) == 50u);
            CHECK(tail[0] == static_cast<uint8_t>((350u * 3u) & 0xFFu) && bs.eof());
        }

        kv.end();
    }

    // 2. ValueStream zero-heap streaming decompression on RLE-compressed inline & external blobs.
    {
        smartkv::Config cfg = smartkv::Config::esp8266Default();
        cfg.storage.enableCompression = true;
        cfg.storage.compressMinSize = 32u;
        cfg.storage.externalBlobThreshold = 300u;
        cfg.storage.maxValueSize = 2048u;
        cfg.storage.checkpointInterval = 0;
        cfg.storage.autoCompaction = false;
        cfg.logging.consoleLevel = smartkv::LogLevel::Off;

        smartkv::SmartKV kv;
        CHECK(!kv.begin(fs, "/rle_stream", false, cfg));

        std::string repInline = "HEAD_";
        repInline.append(120u, 'Z');
        repInline += "_TAIL";
        CHECK(!kv.put<std::string>("rle_in", repInline));

        std::string repBlob = "BLOB_START_";
        repBlob.append(400u, 'Q');
        repBlob += "_BLOB_END";
        CHECK(!kv.put<std::string>("rle_blb", repBlob));

        // Inline RLE stream byte-by-byte + seek backward/forward.
        {
            smartkv::ValueStream vs = kv.openStream("rle_in");
            CHECK(vs && vs.isCompressed() && vs.size() == repInline.size());
            std::string out;
            int ch = 0;
            while ((ch = vs.read()) >= 0) {
                out.push_back(static_cast<char>(ch));
            }
            CHECK(out == repInline && vs.eof());
            CHECK(vs.seek(5u) && vs.peek() == 'Z');
            CHECK(vs.seek(repInline.size() - 5u));
            char tail[6]{};
            CHECK(vs.readInto(reinterpret_cast<uint8_t*>(tail), 5u) == 5u);
            CHECK(std::strcmp(tail, "_TAIL") == 0);
        }

        // External blob RLE stream: single default openStream() automatically uses MemoryPool,
        // preloads in one burst (no open file handle held), and returns 100% of bytes on close.
        {
            const uint32_t poolBefore = kv.stats().memory.currentBytes;
            {
                smartkv::ValueStream bs;
                bs = kv.openStream("rle_blb");
                CHECK(bs && bs.isCompressed() && bs.size() == repBlob.size());
                CHECK(bs.isUsingPoolBuffer() && bs.isBufferedFull() && bs.bufferCapacity() == repBlob.size());
                CHECK(kv.stats().memory.currentBytes == poolBefore + repBlob.size());
                std::string out(repBlob.size(), '\0');
                CHECK(bs.readInto(reinterpret_cast<uint8_t*>(&out[0]), out.size()) == repBlob.size());
                CHECK(out == repBlob && bs.eof());
                // O(1) pure-RAM seek backward/forward works seamlessly even on RLE!
                CHECK(bs.seek(11u) && bs.peek() == 'Q');
                CHECK(bs.seek(repBlob.size() - 9u));
                char tail[10]{};
                CHECK(bs.readInto(reinterpret_cast<uint8_t*>(tail), 9u) == 9u);
                CHECK(std::strcmp(tail, "_BLOB_END") == 0 && bs.eof());
            }
            CHECK(kv.stats().memory.currentBytes == poolBefore);
        }

        // Verify streaming fallback path when value exceeds available MemoryPool budget.
        {
            smartkv::Config tight = smartkv::Config::ultraLowRam(512u);
            tight.storage.enableCompression = false;
            tight.storage.maxValueSize = 1024u;
            tight.storage.checkpointInterval = 0;
            tight.storage.autoCompaction = false;
            tight.logging.consoleLevel = smartkv::LogLevel::Off;

            smartkv::SmartKV kvTight;
            CHECK(!kvTight.begin(fs, "/tight_stream", false, tight));
            std::vector<uint8_t> big(700u);
            for (size_t i = 0; i < big.size(); ++i) big[i] = static_cast<uint8_t>(i & 0xFFu);
            CHECK(!kvTight.putBytes("big", big.data(), big.size()));

            const uint32_t poolBefore = kvTight.stats().memory.currentBytes;
            {
                smartkv::ValueStream ts = kvTight.openStream("big");
                CHECK(ts && !ts.isBufferedFull() && ts.size() == big.size());
                std::vector<uint8_t> out(big.size(), 0u);
                CHECK(ts.readInto(out.data(), out.size()) == big.size() && out == big && ts.eof());
                CHECK(ts.seek(123u) && ts.peek() == static_cast<int>(123u));
            }
            CHECK(kvTight.stats().memory.currentBytes == poolBefore);
            kvTight.end();
        }

        kv.end();
    }
    ++gPassed;
}

int main() {
    testHashAndCrc();
    testErrorCodes();
    testMemoryPool();
    testTinyLfuCache();
    testEndToEndStorageAndTypes();
    testPersistentLoggingAndRotation();
    testMultiInstanceSharedPoolAndReadOnly();
    testRamBudget1024AndAdaptiveBalancer();
    testErrorCallbackAndRecursionGuard();
    testSkipUnchangedAndBatchWrite();
    testKeepOpenFallbackCompactTickAndForEachKey();
    testCompressionAndExternalBlobs();
    testStreamSliceAndValueStream();

    std::printf("SmartKV tests finished: %d passed, %d failed\n", gPassed, gFailed);
    return (gFailed == 0) ? 0 : 1;
}
