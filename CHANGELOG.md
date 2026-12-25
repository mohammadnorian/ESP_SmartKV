# Changelog

All notable changes to **SmartKV** will be documented in this file.

## [1.2.0] - 2026-12-25

### Added
- **`ValueStream`** (`src/smartkv/ValueStream.h`, `src/smartkv/ValueStream.cpp`) returned by `SmartKV::openStream(key)` (with `const char*`, `std::string`, and Arduino `String` overloads):
  - Inherits publicly from Arduino `::Stream` on ESP8266/ESP32 (plug-and-play with `ArduinoJson`, `WebServer`, `readBytes()`, `readStringUntil()`, `find()`, `parseInt()`) and exposes the same portable API on native targets.
  - Move-only RAII file ownership with a dedicated read handle (safe alongside `keepLogHandleOpen = true`).
  - **0 B heap allocation** with a fixed `32 B` internal prefetch buffer to accelerate byte-by-byte `Stream::read()` on LittleFS.
  - **Transparent on-the-fly PackBits RLE decompression** for both inline and external blob records (~4 B decoder state, 0 B heap).
  - `seek(offset)` (O(1) on uncompressed records, zero-heap rewind/skip on RLE-compressed records), `readInto(dst, len)`, `peek()`, `available()`, `position()`, `size()`, `eof()`, `isCompressed()`, `typeId()`, `typeVersion()`, `error()`, and `close()`.
- **`streamValue(key, visitor, userData, chunkSize = 64)`** (`ValueChunkVisitor` callback): bounded-stack (`<= 64 B`) streaming with live IEEE CRC32 verification to EOF and early-stop support (`return false`).
- **`readSlice(key, offset, outBuffer, length, outRead)`**: direct `seek()` + partial read for fast random-access reads of inline records and external blobs without loading the full value into RAM.
- New hardware verification example: **`examples/StreamingAndSlice/StreamingAndSlice.ino`** covering all 4 layouts (inline/extBlob × uncompressed/RLE), Arduino `::Stream` helpers, `seek()`, latency comparison, and heap leak checks.
- Automatic deterministic compile-time `TypeId` generation (`autoTypeIdFor<T>()`, `resolveTypeId<T>()`, `autoTypeId("name")`, `SKV_AUTO_TYPE_ID(...)`) in `src/smartkv/Serialization.h` — `typeId` is now optional in custom `Serializer<T>`.
- Updated `examples/CustomTypes/CustomTypes.ino` demonstrating manual, automatic, and name-frozen `TypeId` styles side-by-side.
- Struct/bitfield RAM optimizations across `Config.h`, `Logging.{h,cpp}`, `Filesystem.h`, `MemoryPool.h`, `StorageEngine.h`, `ValueStream.h`, `SmartKV.{h,cpp}` with compile-time 32-bit `static_assert` guards (`Config`: `116 B -> 100 B`, `Logger::moduleState_`: `22 B -> 11 B`, `ArduinoFSAdapter::inUseMask_`: `4 B -> 1 B`).
- Single-mode high-speed `ValueStream` (`openStream(key)`) automatically borrowing strictly from `MemoryPool` (`FULL_RAM` fast path with zero extra LittleFS handles, or `STREAM` block fallback).
- Complete documentation suite with Mermaid architecture diagrams (`docs/ARCHITECTURE.md`, `docs/API.md`, `docs/BENCHMARKS.md`) and GitHub Actions CI workflow (`.github/workflows/ci.yml`).
- Updated `keywords.txt`, `library.json`, `library.properties`, and `README.md` for `v1.2.0`.

### Verified on Hardware (`WeMos D1 Mini`, ESP8266 @ 80 MHz, Arduino Core 3.1.2, LittleFS)
- Streaming/Slice/`ValueStream` suite: **`65 PASSED, 0 FAILED`**, `0 B` heap leak, `maxBlock = 46,904 B`.
- Benchmark suite (32 keys, default `Cache ON + keepOpen=true`): boot free heap `45,976 B` (`+2,664 B` vs v1.0), heap delta `2,304 B` (`−544 B`), `realPages = 1,360 B` (`−576 B`), `freeSlots = 5` (`−72%`), hot `get = 29/22 us`, cold `get = 250 us`, `putBatch(8) = 138 ms`, `compact = 485 ms`, `0 B` leak, `frag = 0%`.
- `UltraLowRam(640)`: `realPages = 592 B`, `freeSlots = 0`, `1,200 B` total heap delta, `0` corrupt records.

### Notes
- Keep raw text/JSON payloads free of a 4-byte length prefix when streaming into `ArduinoJson` / `WebServer` by storing with `putBytes()` or `put(key, cstr)`.
- Do not call mutating operations (`put`, `remove`, `compact`, `clear`, `end`) on a mount while a `ValueStream` is open against it.

## [1.1.0] - 2026-12-25

### Added
- Zero-RAM PackBits byte-run RLE compression (`src/smartkv/Compression.h`, `kFlagCompressed`) enabled by default when strictly smaller (`enableCompression = true`, `compressMinSize = 64`).
- Optional automatic external blob offloading (`blob_<id>.bin`, `kFlagExternalBlob`) with descriptor validation and orphan cleanup (`externalBlobThreshold = 0` by default after ESP8266 A/B benchmarks showed Inline+RLE is 5x-7x faster on reads and 2.5x faster on updates).
- Native Arduino `String` codec (`Serializer<::String>`, interoperable with `std::string` and `const char*`) and `const String&` key overloads.
- `SharedMount` multi-handle support on the same directory with lazy per-key locking (`ScopedKeyLock`, `lockKey`, `unlockKey`, `unlockAllKeys`) and optional ESP32 FreeRTOS recursive mutex.
- Read-only mode (`begin(fs, baseDir, readOnly, config)` and `ErrorCode::ReadOnly`).
- `std::allocator`-compatible `PoolAllocator<T>` and `PooledVector<T>` (with optional `SKV_USE_STD_ALLOCATOR`).
- Dynamic RAM budget presets: `Config::withRamBudget(bytes, enableCache)` and `Config::ultraLowRam(640)`, plus `setMemoryBudget()`, `rebalanceMemory()`, `compactPages`, `enforceHardPageLimit`, and lazy cooldown-gated adaptive balancing (`Index <-> Cache <-> General`).
- Dedicated zero-allocation, reentrancy-safe `ErrorCallback` (`setErrorCallback`, `setGlobalErrorHandler`, `lastError`, `errorCount`).
- Deferred idle maintenance (`deferredMaintenance`, `maintenanceNeeded()`, `tick()`).
- Streaming key iteration API (`forEachKey(prefix, visitor, userData)`, `countKeys(prefix)`).
- Streaming fallback-mode compaction (`compactFallback()`), duplicate-write skipping (`skipUnchangedWrites` + cache-first `matchesExact()`), single-handle `putBatch()`, and orphan `*.tmp` cleanup on startup.
- Configurable compile-time limits: `SKV_MAX_MOUNTS`, `SKV_MAX_KEY_LOCKS`, `SKV_MAX_DIR_LEN`, `SKV_MAX_OPEN_HANDLES`, `SKV_ENABLE_PERSISTENT_LOG`.
- ESP8266 PROGMEM (`PSTR`, `vsnprintf_P`, `snprintf_P`, `F()`) migration for internal logs, path templates, and all 52 error messages (~2 KB+ DRAM saved).
- New examples: `MultiInstance.ino` and ESP8266-stack-safe `Benchmark.ino`.

### Changed
- Enabled `keepLogHandleOpen = true` by default on ESP8266 (benchmarked 57x-103x faster reads on LittleFS: `13.4 ms` -> `129-229 us`).
- Enabled `compactPages = true` by default on ESP8266 (benchmarked `freeSlots: 18 -> 1`, `realPages: 1936 B -> 832 B`).
- Made persistent flash logging opt-in (`SKV_ENABLE_PERSISTENT_LOG = 0` by default) to minimize RAM and Flash usage.
- Optimized read path to a single `open()` with streaming single-pass CRC32, single-pass `loadCheckpoint()`, and serialize-once `put<T>()` for values `<= 128 B`.
- Replaced raw `yield()` inside `StorageEngine` on ESP8266 with safe `ESP.wdtFeed()` and shrank stack buffers by ~1 KB to eliminate WDT resets and stack smashing.

### Verified on Hardware
- Tested on WeMos D1 Mini (ESP8266 @ 80 MHz, Arduino Core 3.1.2, LittleFS): `0` crashes, `0` corrupt records, `0 B` heap leak, `0%` fragmentation.

## [1.0.0] - 2026-12-25
- Initial release with append-only log storage (`SKV1`), Linear Hashing index, TinyLFU+LRU cache, slab `MemoryPool`, C++17 streaming serialization codecs, `std::error_code` taxonomy, and ESP32-style logging.
