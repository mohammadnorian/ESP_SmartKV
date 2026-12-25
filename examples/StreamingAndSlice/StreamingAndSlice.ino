/**
 * @file StreamingAndSlice.ino
 * @brief Complete hardware verification & benchmark example for SmartKV v1.2.0
 *        streaming APIs: openStream() (ValueStream / Arduino ::Stream),
 *        streamValue() (CRC32-verified callback), and readSlice() (direct seek).
 *
 * Tests all 4 storage layouts on real ESP8266 / ESP32 LittleFS hardware:
 *   1) Inline  | Uncompressed (binary pattern)
 *   2) Inline  | RLE-compressed (raw JSON text via putBytes)
 *   3) ExtBlob | Uncompressed (binary pattern >= externalBlobThreshold)
 *   4) ExtBlob | RLE-compressed (repetitive raw JSON text >= externalBlobThreshold)
 *
 * Also verifies:
 *   - ::Stream compatibility (available, peek, read, readBytes, readStringUntil)
 *   - Forward & backward seek() on both uncompressed and RLE-compressed values
 *   - Zero-heap streaming decompression (0 B heap growth during reads)
 *   - Early stop in streamValue() and past-EOF handling in readSlice()
 *   - Missing-key error reporting and RAII handle cleanup (0 B leak after end())
 *   - Latency comparison: full getBytes() vs readSlice(16 B) vs streamValue() vs openStream()
 */

#include <Arduino.h>
#include <LittleFS.h>
#include <SmartKV.h>
#include <cstring>

namespace {

smartkv::LittleFSAdapter fsAdapter(LittleFS);
smartkv::SmartKV kv;

constexpr uint32_t kExtThreshold = 300u;
constexpr size_t   kInlineRawLen = 180u;
constexpr size_t   kBlobRawLen   = 512u;

// Static buffers keep ESP8266 4 KB stack completely safe.
uint8_t gInlineRaw[kInlineRawLen];
uint8_t gBlobRaw[kBlobRawLen];
uint8_t gVerifyBuf[kBlobRawLen];
char    gInlineJson[220];
char    gBlobJson[620];

uint32_t gPassCount = 0;
uint32_t gFailCount = 0;

inline void feedWdt() noexcept {
#if defined(ESP8266)
    ESP.wdtFeed();
#else
    yield();
#endif
}

inline uint32_t getFreeHeap() noexcept {
    return ESP.getFreeHeap();
}

inline uint32_t getMaxBlock() noexcept {
#if defined(ESP8266)
    return ESP.getMaxFreeBlockSize();
#elif defined(ESP32)
    return ESP.getMaxAllocHeap();
#else
    return 0;
#endif
}

void reportCheck(const __FlashStringHelper* label, bool ok) {
    if (ok) {
        ++gPassCount;
        Serial.print(F("  [PASS] "));
    } else {
        ++gFailCount;
        Serial.print(F("  [FAIL] "));
    }
    Serial.println(label);
}

void buildTestPayloads() {
    // 1. Incompressible-ish binary patterns (raw bytes)
    for (size_t i = 0; i < kInlineRawLen; ++i) {
        gInlineRaw[i] = static_cast<uint8_t>((i * 37u + 11u) & 0xFFu);
    }
    for (size_t i = 0; i < kBlobRawLen; ++i) {
        gBlobRaw[i] = static_cast<uint8_t>((i * 73u + 5u) & 0xFFu);
    }

    // 2. Repetitive raw JSON payloads (stored via putBytes so NO 4-byte length prefix is added;
    //    ideal for direct ValueStream -> ArduinoJson / WebServer streaming).
    std::strcpy(gInlineJson, "{\"dev\":\"esp\",\"pad\":\"");
    size_t pos = std::strlen(gInlineJson);
    std::memset(gInlineJson + pos, 'A', 120u);
    pos += 120u;
    std::strcpy(gInlineJson + pos, "\",\"end\":1}\n");

    std::strcpy(gBlobJson, "{\"node\":\"smartkv-v1.2\",\"blob\":\"");
    pos = std::strlen(gBlobJson);
    std::memset(gBlobJson + pos, 'Z', 420u);
    pos += 420u;
    std::strcpy(gBlobJson + pos, "\",\"ok\":true}\n");
}

struct StreamVerifyCtx {
    const uint8_t* expected;
    size_t expectedLen;
    size_t matchedOffset;
    size_t chunks;
    size_t stopAfter;
    bool ok;
};

bool verifyChunkVisitor(const uint8_t* chunk, size_t len, size_t offset, size_t total, void* ud) {
    auto* c = static_cast<StreamVerifyCtx*>(ud);
    if (total != c->expectedLen || offset != c->matchedOffset || offset + len > c->expectedLen) {
        c->ok = false;
        return false;
    }
    if (std::memcmp(chunk, c->expected + offset, len) != 0) {
        c->ok = false;
        return false;
    }
    c->matchedOffset += len;
    ++c->chunks;
    if (c->stopAfter > 0u && c->chunks >= c->stopAfter) {
        return false;
    }
    return true;
}

void verifyKeyAllApis(const __FlashStringHelper* title,
                      const char* key,
                      const uint8_t* expected,
                      size_t expectedLen,
                      bool expectCompressed) {
    Serial.println();
    Serial.print(F("--- TEST: "));
    Serial.print(title);
    Serial.print(F(" (key="));
    Serial.print(key);
    Serial.print(F(", len="));
    Serial.print(static_cast<unsigned long>(expectedLen));
    Serial.println(F(" B) ---"));

    // A) Baseline full getBytes() timing
    size_t got = 0;
    uint32_t t0 = micros();
    const auto getEc = kv.getBytes(key, gVerifyBuf, expectedLen, got);
    const uint32_t getUs = micros() - t0;
    reportCheck(F("getBytes exact match"), !getEc && got == expectedLen &&
                std::memcmp(gVerifyBuf, expected, expectedLen) == 0);

    // B) readSlice() middle + EOF clamp + past-EOF
    uint8_t slice[16]{};
    const size_t midOff = expectedLen / 2u;
    size_t sliceGot = 0;
    t0 = micros();
    const auto slEc = kv.readSlice(key, midOff, slice, sizeof(slice), sliceGot);
    const uint32_t sliceUs = micros() - t0;
    reportCheck(F("readSlice(16 B) mid match"),
                !slEc && sliceGot == 16u && std::memcmp(slice, expected + midOff, 16u) == 0);

    const size_t tailOff = expectedLen - 5u;
    reportCheck(F("readSlice EOF clamp (5 B)"),
                !kv.readSlice(key, tailOff, slice, sizeof(slice), sliceGot) &&
                sliceGot == 5u && std::memcmp(slice, expected + tailOff, 5u) == 0);

    reportCheck(F("readSlice past-EOF returns 0"),
                !kv.readSlice(key, expectedLen + 10u, slice, sizeof(slice), sliceGot) && sliceGot == 0u);

    // C) streamValue() full CRC-verified stream + early stop
    StreamVerifyCtx sctx{expected, expectedLen, 0u, 0u, 0u, true};
    t0 = micros();
    const auto svEc = kv.streamValue(key, verifyChunkVisitor, &sctx, 64u);
    const uint32_t streamCbUs = micros() - t0;
    reportCheck(F("streamValue full CRC-verified"),
                !svEc && sctx.ok && sctx.matchedOffset == expectedLen);

    StreamVerifyCtx earlyCtx{expected, expectedLen, 0u, 0u, 2u, true};
    const auto earlyEc = kv.streamValue(key, verifyChunkVisitor, &earlyCtx, 32u);
    reportCheck(F("streamValue early stop (2 chunks)"),
                !earlyEc && earlyCtx.ok && earlyCtx.chunks == 2u && earlyCtx.matchedOffset == 64u);

    // D) ValueStream via openStream() (Arduino ::Stream): read(), peek(), available(), seek(), readInto()
    // Note: LittleFS allocates one temporary file-handle struct while ANY file is open, and frees it
    //       on close(). Measure heapAfterOpen -> heapAfterRead to verify ValueStream itself uses 0 B
    //       heap while streaming / RLE-decompressing, and heapAfterClose == heapBeforeStream for 0 B leak.
    const uint32_t heapBeforeStream = getFreeHeap();
    const uint32_t poolBeforeStream = kv.stats().memory.currentBytes;
    bool hdrOk = false, peekOk = false, seqOk = false, backOk = false, fwdOk = false, rbOk = false;
    bool fullBuf = false, usedPool = false;
    uint32_t heapAfterOpen = 0, heapAfterRead = 0, poolDuring = 0, bufCap = 0;

    t0 = micros();
    {
        smartkv::ValueStream vs = kv.openStream(key);
        heapAfterOpen = getFreeHeap();
        poolDuring = kv.stats().memory.currentBytes;
        fullBuf = vs.isBufferedFull();
        usedPool = vs.isUsingPoolBuffer();
        bufCap = vs.bufferCapacity();

        hdrOk = static_cast<bool>(vs) &&
                vs.size() == expectedLen &&
                vs.available() == static_cast<int>(expectedLen) &&
                vs.isCompressed() == expectCompressed;

        const int p0 = vs.peek();
        const int r0 = vs.read();
        peekOk = (p0 == expected[0] && r0 == expected[0] && vs.position() == 1u);

        // Read remaining bytes sequentially via Stream::read()
        seqOk = true;
        for (size_t i = 1u; i < expectedLen; ++i) {
            const int ch = vs.read();
            if (ch != static_cast<int>(expected[i])) {
                seqOk = false;
                break;
            }
            if ((i & 0x3Fu) == 0u) feedWdt();
        }
        seqOk = seqOk && vs.eof() && vs.read() == -1;

        // Backward seek() -> verify readInto()
        uint8_t bulk[24]{};
        backOk = vs.seek(midOff) && vs.position() == midOff &&
                 vs.readInto(bulk, sizeof(bulk)) == 24u &&
                 std::memcmp(bulk, expected + midOff, 24u) == 0;

        // Forward seek() -> tail read
        fwdOk = vs.seek(tailOff) && vs.readInto(bulk, sizeof(bulk)) == 5u &&
                std::memcmp(bulk, expected + tailOff, 5u) == 0 && vs.eof();

        // Also exercise Stream::readBytes() inherited from Arduino ::Stream
        uint8_t rb[12]{};
        rbOk = vs.seek(4u) &&
               vs.readBytes(reinterpret_cast<char*>(rb), sizeof(rb)) == sizeof(rb) &&
               std::memcmp(rb, expected + 4u, sizeof(rb)) == 0;

        heapAfterRead = getFreeHeap();
    }
    const uint32_t openStreamUs = micros() - t0;
    const uint32_t heapAfterClose = getFreeHeap();
    const uint32_t poolAfterClose = kv.stats().memory.currentBytes;

    reportCheck(F("openStream header & compression flag"), hdrOk);
    reportCheck(F("ValueStream peek() == read()"), peekOk);
    reportCheck(F("ValueStream byte-by-byte read() & eof()"), seqOk);
    reportCheck(F("ValueStream backward seek() + readInto()"), backOk);
    reportCheck(F("ValueStream forward seek() + tail"), fwdOk);
    reportCheck(F("Arduino ::Stream readBytes()"), rbOk);
    reportCheck(F("Zero heap growth during read/decompress"), heapAfterRead == heapAfterOpen);
    reportCheck(F("Pool bytes 100% returned on close()"), poolAfterClose == poolBeforeStream);
    reportCheck(F("Zero leak after ValueStream close()"), heapAfterClose == heapBeforeStream);

    Serial.printf_P(PSTR("  [TIME] getBytes=%lu us | readSlice(16B)=%lu us | streamValue=%lu us | openStream(full+3xseek)=%lu us\n"),
                    static_cast<unsigned long>(getUs),
                    static_cast<unsigned long>(sliceUs),
                    static_cast<unsigned long>(streamCbUs),
                    static_cast<unsigned long>(openStreamUs));
    Serial.printf_P(PSTR("  [STRM] mode=%s | pool=%u | cap=%lu B | poolUsed=%lu->%lu->%lu B | heapDelta=%ld B\n"),
                    fullBuf ? "FULL_RAM" : "STREAM",
                    usedPool ? 1u : 0u,
                    static_cast<unsigned long>(bufCap),
                    static_cast<unsigned long>(poolBeforeStream),
                    static_cast<unsigned long>(poolDuring),
                    static_cast<unsigned long>(poolAfterClose),
                    static_cast<long>(heapBeforeStream) - static_cast<long>(heapAfterOpen));
    feedWdt();
}

void runArduinoStreamLineTest(const char* key, const char* expectedJson) {
    smartkv::ValueStream vs = kv.openStream(key);
    if (!vs) {
        reportCheck(F("Arduino readStringUntil('\\n') open"), false);
        return;
    }
    // Note: readStringUntil strips '\n'
    String line = vs.readStringUntil('\n');
    const size_t expectedNoNl = std::strlen(expectedJson) - 1u;
    const bool match = (line.length() == expectedNoNl) &&
                       (std::memcmp(line.c_str(), expectedJson, expectedNoNl) == 0);
    reportCheck(F("Arduino ::Stream readStringUntil('\\n') JSON"), match);
}

} // namespace

void setup() {
    Serial.begin(115200);
    delay(300);
    Serial.println();
    Serial.print(F("=== SmartKV v"));
    Serial.print(F(SMARTKV_VERSION));
    Serial.println(F(" Streaming / Slice / ValueStream Hardware Test ==="));

    if (!LittleFS.begin()) {
        Serial.println(F("LittleFS mount failed!"));
        return;
    }

    buildTestPayloads();

    const uint32_t heapAtBoot = getFreeHeap();
    Serial.printf_P(PSTR("[HEAP] before begin: free=%lu B | maxBlock=%lu B\n"),
                    static_cast<unsigned long>(heapAtBoot),
                    static_cast<unsigned long>(getMaxBlock()));

    smartkv::Config cfg = smartkv::Config::platformDefault();
    cfg.storage.enableCompression = true;
    cfg.storage.compressMinSize = 32u;
    cfg.storage.externalBlobThreshold = kExtThreshold; // Enable ext blobs for full matrix coverage.
    cfg.storage.maxValueSize = 2048u;
    cfg.storage.checkpointInterval = 0;
    cfg.storage.autoCompaction = false;
    cfg.cache.enabled = false; // Always measure real storage/stream behavior.
    cfg.logging.consoleLevel = smartkv::LogLevel::Warn;
#if defined(ESP8266)
    cfg.logging.serialPort = &Serial;
#endif

    const auto beginEc = kv.begin(fsAdapter, "/stream_demo", /*readOnly=*/false, cfg);
    if (beginEc) {
        Serial.print(F("begin failed: "));
        Serial.println(smartkv::staticErrorMessage(beginEc));
        return;
    }
    kv.clear();

    const size_t inlineJsonLen = std::strlen(gInlineJson);
    const size_t blobJsonLen   = std::strlen(gBlobJson);

    // Store all 4 layout combinations
    reportCheck(F("putBytes inline raw"),
                !kv.putBytes("inl_raw", gInlineRaw, kInlineRawLen));
    reportCheck(F("putBytes inline JSON (RLE)"),
                !kv.putBytes("inl_json", reinterpret_cast<const uint8_t*>(gInlineJson), inlineJsonLen));
    reportCheck(F("putBytes extBlob raw"),
                !kv.putBytes("blb_raw", gBlobRaw, kBlobRawLen));
    reportCheck(F("putBytes extBlob JSON (RLE)"),
                !kv.putBytes("blb_json", reinterpret_cast<const uint8_t*>(gBlobJson), blobJsonLen));

    const auto st = kv.stats();
    Serial.printf_P(PSTR("[STAT] extBlobs=%lu | cmpWrites=%lu | saved=%lu B\n"),
                    static_cast<unsigned long>(st.storage.externalBlobsWritten),
                    static_cast<unsigned long>(st.storage.compressedWrites),
                    static_cast<unsigned long>(st.storage.compressionBytesSaved));

    // Missing key & move semantics checks
    {
        smartkv::ValueStream missing = kv.openStream("no_such_key");
        reportCheck(F("openStream missing -> KeyNotFound"),
                    !missing && smartkv::isError(missing.error(), smartkv::ErrorCode::KeyNotFound));

        smartkv::ValueStream moved;
        moved = kv.openStream("inl_raw");
        reportCheck(F("ValueStream move-assignment"), static_cast<bool>(moved) && moved.size() == kInlineRawLen);
        moved.close();
        reportCheck(F("ValueStream close() idempotent"), !moved && moved.read() == -1);
    }

    // Run full verification across all 4 layouts
    verifyKeyAllApis(F("1) Inline Uncompressed"),  "inl_raw",  gInlineRaw, kInlineRawLen, false);
    verifyKeyAllApis(F("2) Inline RLE JSON"),      "inl_json", reinterpret_cast<const uint8_t*>(gInlineJson), inlineJsonLen, true);
    verifyKeyAllApis(F("3) ExtBlob Uncompressed"), "blb_raw",  gBlobRaw, kBlobRawLen, false);
    verifyKeyAllApis(F("4) ExtBlob RLE JSON"),     "blb_json", reinterpret_cast<const uint8_t*>(gBlobJson), blobJsonLen, true);

    // Arduino ::Stream high-level helper check
    Serial.println();
    Serial.println(F("--- TEST: Arduino ::Stream String Helpers ---"));
    runArduinoStreamLineTest("inl_json", gInlineJson);
    runArduinoStreamLineTest("blb_json", gBlobJson);

    kv.clear();
    kv.end();

    const uint32_t heapAtEnd = getFreeHeap();
    Serial.println();
    Serial.printf_P(PSTR("[LEAK ] before=%lu B | after=%lu B | delta=%ld B | maxBlock=%lu B\n"),
                    static_cast<unsigned long>(heapAtBoot),
                    static_cast<unsigned long>(heapAtEnd),
                    static_cast<long>(heapAtBoot) - static_cast<long>(heapAtEnd),
                    static_cast<unsigned long>(getMaxBlock()));
    Serial.printf_P(PSTR("=== RESULT: %lu PASSED, %lu FAILED ===\n"),
                    static_cast<unsigned long>(gPassCount),
                    static_cast<unsigned long>(gFailCount));
}

void loop() {
    delay(1000);
}
