# SmartKV API Reference (`v1.2.0`)

Include the single umbrella header:

```cpp
#include <SmartKV.h>
```

All fallible APIs return `std::error_code` (empty/falsy on success, truthy on error) — **zero C++ exceptions and zero RTTI**. Use `smartkv::staticErrorMessage(ec)` for allocation-free PROGMEM error strings.

---

## 1. Lifecycle & Mount Info

| Method | Description |
|---|---|
| `std::error_code begin(IFilesystem& fs, const Config& cfg = Config::platformDefault())` | Opens or attaches to `cfg.storage.baseDir`. |
| `std::error_code begin(IFilesystem& fs, const char* baseDir, bool readOnly = false, const Config& cfg = Config::platformDefault())` | Opens/attaches with explicit directory and read-only flag. |
| `void end()` | Releases held key locks and detaches from `SharedMount` (destroys mount when last handle closes). |
| `bool isReady() const` | True when handle is initialized. |
| `bool isReadOnly() const` | True when opened in read-only mode. |
| `const char* baseDir() const` | Normalized directory path. |
| `bool isUsingSharedPool() const` | True when attached to the global shared `MemoryPool`. |
| `bool isSharingMount() const` | True when another live handle shares this mount. |
| `uint8_t mountRefCount() const` | Live handle count on this mount. |
| `MemoryPool* memoryPool() const` | Active `MemoryPool*` (usable with `PoolAllocator<T>`). |
| `static uint8_t activeInstances()` | Total live `SmartKV` handles across all mounts. |
| `static uint8_t activeMounts()` | Total active unique directory mounts. |
| `static MemoryStats sharedPoolStats()` | Telemetry snapshot for the global shared `MemoryPool`. |

---

## 2. Typed & Raw Key-Value Operations

Keys accept `const char*`, `const std::string&`, and (on Arduino) `const String&`.

| Method | Description |
|---|---|
| `std::error_code put<T>(key, const T& value)` | Serializes and persists any supported type (serialize-once fast path for `<= 128 B`). |
| `std::error_code put(key, const char* value)` | Stores a raw C-string (`TypeIds::kString`). |
| `std::error_code get<T>(key, T& outValue)` | Reads & deserializes with strict `TypeId` and `FormatVersion` checks. |
| `Result<T> get<T>(key)` | Convenience wrapper returning `Result<T>`. |
| `std::error_code putBytes(key, const uint8_t* data, size_t len, TypeId typeId = kBlob, FormatVersion ver = 1)` | Stores raw bytes (ideal for raw JSON/text streamed via `openStream()`). |
| `std::error_code getBytes(key, uint8_t* out, size_t cap, size_t& outWritten, TypeId* outType = nullptr, FormatVersion* outVer = nullptr)` | Reads raw bytes into caller-owned buffer. |
| `std::error_code putBatch(const BatchWriteItem* items, size_t count, size_t* outCompleted = nullptr)` | Appends multiple items using **one `open()` and one `flush()`** (~6.3x faster per key on ESP8266 LittleFS). |
| `std::error_code remove(key)` | Appends a tombstone record and invalidates cache. |
| `bool exists(key)` | Returns true if key exists. |
| `std::error_code getSize(key, ValueLength& outSize)` | Returns logical (uncompressed) byte length without reading the payload. |
| `std::error_code clear()` | Removes all keys, checkpoints, external blobs, and cache entries. |

### Built-in Supported Types
- Primitives: `bool`, `char`, `int8_t`..`int64_t`, `uint8_t`..`uint64_t`, `float`, `double`
- Strings: `std::string`, Arduino `::String`, `const char*`
- Binary: `putBytes` / `getBytes` (`TypeIds::kBlob`)
- Containers (nestable arbitrarily): `std::array<T, N>`, `std::vector<T>`, `std::pair<A, B>`

---

## 3. Streaming & Random-Access Reads

| API | Best For | RAM Behavior | Integrity |
|---|---|---|---|
| `ValueStream openStream(key)` | `ArduinoJson`, `WebServer`, `::Stream`, `seek()` | `FULL_RAM` (via `MemoryPool`, 0 extra handles) when value fits; otherwise `STREAM` using largest pool block / `32 B` inline | Header/bounds checks; transparent on-the-fly RLE decode |
| `streamValue(key, visitor, userData, chunkSize = 64)` | Hashing, chunk uploads, early-stop scans | Fixed `<= 64 B` stack buffer (uncompressed) | Live IEEE 802.3 **CRC32** to EOF |
| `readSlice(key, offset, buf, len, outRead)` | One-shot partial reads | Caller buffer only (uncompressed) | Direct `seek` (skips full-record CRC for speed) |

### `ValueStream` Methods
- Inherits publicly from Arduino `::Stream` on ESP8266 / ESP32 (`available()`, `read()`, `peek()`, `readBytes()`, `readStringUntil()`, `find()`, `parseInt()`, no-op `write()`/`flush()`).
- Extra helpers: `isValid()` / `operator bool()`, `error()`, `size()`, `position()`, `eof()`, `typeId()`, `typeVersion()`, `isCompressed()`, `isUsingPoolBuffer()`, `isBufferedFull()`, `bufferCapacity()`, `bufferedAvailable()`, `seek(offset)`, `readInto(dst, len)`, `close()`.
- Move-only RAII: returns 100% of borrowed `MemoryPool` bytes and closes any file handle automatically on scope exit.

> **Raw text tip:** `put<String>` / `put<std::string>` writes a 4-byte length prefix. When streaming raw JSON/text straight into `ArduinoJson` or `WebServer`, store using `putBytes()` or `put(key, cstr)`.

---

## 4. Custom Types & Automatic `TypeId`

Specialize `smartkv::Serializer<T>` inside `namespace smartkv`. **Declaring `typeId` is optional!**

```cpp
// Style A: Automatic deterministic compile-time TypeId (0 B RAM, no manual numbering!)
namespace smartkv {
template <>
struct Serializer<RelayConfig> {
    static constexpr bool supported = true;
    static constexpr FormatVersion version = 1u;

    static size_t encodedSize(const RelayConfig&) noexcept { return 4u; }
    static std::error_code serialize(const RelayConfig& v, IWriter& w) noexcept { /* ... */ }
    static std::error_code deserialize(RelayConfig& out, IReader& r) noexcept { /* ... */ }
};
}

// Style B: Explicit manual TypeId (TypeIds::kCustomBase + N, 0x1000..0xFFFF)
static constexpr TypeId typeId = TypeIds::kCustomBase + 1u;

// Style C: Frozen name-based TypeId (safe across future C++ struct renames)
static constexpr TypeId typeId = SKV_AUTO_TYPE_ID(OriginalStructName);
```

Inspect any type's resolved ID at compile time or runtime via `smartkv::resolveTypeId<T>()`. See [`examples/CustomTypes/CustomTypes.ino`](../examples/CustomTypes/CustomTypes.ino).

---

## 5. Compression (Zero-RAM PackBits RLE)

Enabled by default (`enableCompression = true`, `compressMinSize = 64`).
- Automatically compresses payloads strictly smaller than raw input (sets `kFlagCompressed` in record header).
- Incompressible/random payloads are stored raw with zero size bloat.
- Reads (`get`, `getBytes`, `openStream`, `streamValue`, `readSlice`, `getSize`) are **100% transparent** regardless of whether a record was saved compressed or raw.
- Inspect compression via `kv.stats().storage.compressedWrites`, `kv.stats().storage.compressionBytesSaved`, and `stream.isCompressed()`.

---

## 6. Maintenance, Key Iteration & Diagnostics

| Method | Description |
|---|---|
| `sync()` | Flushes pending write handle buffers. |
| `checkpoint()` | Writes verified `SKC1` index checkpoint for fast startup. |
| `compact()` | Safe two-generation compaction (automatically uses `compactFallback()` in `fallbackMode`). |
| `maintenanceNeeded()` | Returns true if deferred checkpoint or auto-compaction is due. |
| `tick()` | Runs at most one pending maintenance task during idle `loop()`. |
| `forEachKey(prefix, visitor, userData)` | Zero-heap streaming iteration over indexed active keys (optional prefix filter). |
| `countKeys(prefix = nullptr)` | Counts indexed active keys matching optional prefix. |
| `verifyIntegrity(outValid, outCorrupt)` | Scans active log verifying headers, CRC32 checksums, and `COMT` markers. |
| `stats()` / `cacheStats()` | Returns `EngineStats` / `CacheStats` telemetry snapshots. |

---

## 7. Concurrency, Memory Budgets & `PoolAllocator<T>`

- **Per-key locking** (for read-modify-write across multiple handles on the same directory):
  ```cpp
  smartkv::SmartKV::ScopedKeyLock lock(kv, "counter");
  if (lock.locked()) {
      // Exclusive access to "counter"; other handles may still write other keys freely!
  }
  ```
- **Presets & runtime RAM budget**:
  - `Config::esp8266Default()`
  - `Config::esp32Default()`
  - `Config::platformDefault()`
  - `Config::withRamBudget(maxPoolBytes, enableCache)`
  - `Config::ultraLowRam(640)`
  - `kv.setMemoryBudget(bytes)` / `kv.rebalanceMemory()`
- **`std::allocator`-compatible pooled containers**:
  ```cpp
  smartkv::PoolAllocator<uint32_t> alloc(kv.memoryPool(), smartkv::MemoryTag::General);
  smartkv::PooledVector<uint32_t> vec(alloc);
  ```

---

## 8. Error Handling & Logging

- **Error callback hook** (reentrancy-safe, zero heap allocation):
  ```cpp
  kv.setErrorCallback([](const smartkv::ErrorEvent& ev, void*) {
      Serial.printf("[%s] %s (%s)\n", smartkv::moduleTag(ev.module),
                    ev.context, smartkv::staticErrorMessage(ev.code));
  });
  ```
- Global helpers: `SmartKV::setGlobalErrorHandler(...)`, `SmartKV::lastError()`, `SmartKV::errorCount()`, `SmartKV::clearErrorStats()`.
- **ESP32-style logging macros**: `SKV_LOGE`, `SKV_LOGW`, `SKV_LOGI`, `SKV_LOGD`, `SKV_LOGV` and PROGMEM-backed `SKV_MLOG*_P`.
- Compile-time flags: `-DSKV_LOG_LEVEL=N`, `-DSKV_LOG_BUFFER_SIZE=128`, `-DSKV_ENABLE_PERSISTENT_LOG=1`, `-DSKV_USE_STD_ALLOCATOR=1`, `-DSKV_MAX_MOUNTS=8`, `-DSKV_MAX_KEY_LOCKS=16`, `-DSKV_MAX_DIR_LEN=48`, `-DSKV_MAX_OPEN_HANDLES=4`.

### Safe Periodic Maintenance with Arduino `Ticker`
Never call LittleFS / `kv.tick()` directly inside a `Ticker` callback (risks WDT reset and `__yield()` panic on ESP8266). Set a 1-byte `volatile bool` flag in `Ticker` and run `kv.tick()` inside `loop()`.
