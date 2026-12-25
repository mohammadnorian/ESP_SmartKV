# SmartKV `v1.2.0`

<p align="left">
  <img src="https://img.shields.io/badge/version-1.2.0-blue.svg" alt="Version 1.2.0" />
  <img src="https://img.shields.io/badge/C%2B%2B-17%20(no%20exceptions%2Frtti)-00599C.svg" alt="C++17" />
  <img src="https://img.shields.io/badge/platform-ESP8266%20%7C%20ESP32-brightgreen.svg" alt="ESP8266 & ESP32" />
  <img src="https://img.shields.io/badge/storage-LittleFS-orange.svg" alt="LittleFS" />
  <img src="https://img.shields.io/badge/license-MIT-green.svg" alt="MIT License" />
  <img src="https://img.shields.io/badge/ESP8266-hardware%20verified-success.svg" alt="Hardware Verified" />
</p>

**High-performance, low-RAM embedded Key-Value storage engine** for **ESP8266** and **ESP32** built with strict **C++17 (`-fno-exceptions -fno-rtti`)**, **LittleFS**, zero background threads, and predictable bounded memory.

Hardware-verified on **WeMos D1 Mini (ESP8266 @ 80 MHz, Arduino Core 3.1.2, LittleFS)**: **`65/65` streaming tests passed**, **`0` crashes**, **`0` corrupt records**, **`0 B` heap leak**, and **`0%` fragmentation**.

---

## Architecture at a Glance

```mermaid
flowchart TB
    APP["Application / ArduinoJson / WebServer"] --> SKV["SmartKV Facade (put / get / openStream / tick)"]
    SKV --> SM["SharedMount (per directory + Lazy Per-Key Locks)"]
    SM --> IDX["IndexEngine (Linear Hashing: 12 B entry / 64 B bucket)"]
    SM --> CCH["CacheEngine (4-bit TinyLFU + Intrusive LRU)"]
    SM --> STG["StorageEngine (Append-Only SKV1 + Checkpoint + Safe Compaction)"]
    SKV --> VS["ValueStream (RAII ::Stream + On-the-Fly RLE)"]
    IDX --> MP["MemoryPool (16..256 B Slabs + Adaptive Balancer)"]
    CCH --> MP
    VS --> MP
    STG --> CMP["Zero-RAM PackBits RLE Compression"]
    STG --> FS["IFilesystem / LittleFSAdapter (Zero-Heap Handle Pool)"]
    VS --> FS
```

> Deep dive with sequence diagrams, slab pool internals, and binary wire format: **[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)**

---

## Highlights

- **Ultra-Fast Reads & Writes**: `29 us` hot cache hit (`22 us` p95), `250 us` cold miss (`keepLogHandleOpen = true`), `138 ms` for `putBatch(8)` (`17.2 ms/key` — **6.3x faster** than single `put()`).
- **Modern `ValueStream` (`::Stream`)**: `kv.openStream(key)` plugs straight into `ArduinoJson`, `WebServer`, `readBytes()`, and `readStringUntil()`. Automatically borrows free space strictly from `MemoryPool` (`FULL_RAM` `~572 us` with zero extra LittleFS handles, or `STREAM` block fallback), decompresses RLE on the fly, supports O(1) RAM `seek()`, and returns 100% of bytes on close.
- **Zero-RAM PackBits RLE Compression**: Enabled by default (`enableCompression = true`, `compressMinSize = 64`), cutting 2048 B JSON write latency **2.45x** and saving **~45% flash space** with zero bloat on incompressible data.
- **Deterministic Auto `TypeId`**: Custom `Serializer<T>` structs no longer require manual `typeId` numbering — SmartKV generates stable compile-time IDs in `[0x1000 .. 0xFFFF]` (with optional explicit or name-frozen `SKV_AUTO_TYPE_ID(...)` overrides).
- **Predictable Slab `MemoryPool`**: Incremental `16/32/64/128/256 B` slabs, `compactPages`, hard cap (`UltraLowRam(640)` fits inside **`592 B`** real pages with **`0` free slots**!), `PoolAllocator<T>` / `PooledVector<T>`, and cooperative sharing across multiple mounts (**20.1% heap saved** across 3 mounts + 4 handles).
- **Power-Loss Safe**: Append-only `SKV1` records with IEEE 802.3 CRC32 (64 B flash nibble table), `COMT` commit markers, `SKM1` manifest + `.bak`, `SKC1` checkpoints, two-generation compaction, streaming `compactFallback()`, and startup `*.tmp` cleanup.
- **Minimal RAM Footprint**: Structs use C++17 bitfields and natural alignment (no risky `__attribute__((packed))`), enforced by compile-time `static_assert`s. ESP8266 internal logs, path formats, and all 52 error strings live in `PROGMEM`.
- **Portable & Safe**: `std::error_code` + zero-alloc `ErrorCallback`, ESP32 `esp_log.h` + FreeRTOS recursive mutex, read-only mode, and opt-in rotating flash diagnostic logs (`-DSKV_ENABLE_PERSISTENT_LOG=1`).

---

## Real ESP8266 Benchmark Summary

Measured on **WeMos D1 Mini (ESP8266 @ 80 MHz, 4 MB Flash, LittleFS)** with 32 keys:

| Profile | Hot `get` (avg/p95) | Cold `get` | `putBatch(8)` | `realPages / freeSlots` | Heap Delta | Leak |
|---|---:|---:|---:|---:|---:|---:|
| **Cache ON, `keepOpen=true`** *(default)* | **`29 / 22 us`** | **`250 us`** | **`138 ms`** | **`1,360 B / 5`** | **`2,304 B`** | **`0 B`** |
| Cache OFF, `keepOpen=true` | `462 / 94 us` | **`207 us`** | `139 ms` | **`656 B / 1`** | **`1,560 B`** | **`0 B`** |
| `UltraLowRam(640)` | fallback | `12.6 ms` | `178 ms` | **`592 B / 0`** | **`1,200 B`** | **`0 B`** |

> Full tables, `v1.0 -> v1.2` gains, streaming benchmarks, and charts: **[docs/BENCHMARKS.md](docs/BENCHMARKS.md)**

---

## Quick Start

### PlatformIO (`platformio.ini`)

```ini
[env:esp8266_d1_mini]
platform = espressif8266
board = d1_mini
framework = arduino
monitor_speed = 115200
board_build.filesystem = littlefs
build_unflags = -std=gnu++11
build_flags =
    -std=gnu++17
    -fno-exceptions
    -fno-rtti
    -DSKV_LOG_LEVEL=3
```

### Basic Usage + `ValueStream`

```cpp
#include <Arduino.h>
#include <LittleFS.h>
#include <SmartKV.h>

smartkv::LittleFSAdapter fsAdapter(LittleFS);
smartkv::SmartKV kv;

void setup() {
    Serial.begin(115200);
    LittleFS.begin();

    auto cfg = smartkv::Config::platformDefault();
    cfg.logging.serialPort = &Serial; // ESP32 uses esp_log.h automatically

    if (auto ec = kv.begin(fsAdapter, "/cfg", /*readOnly=*/false, cfg)) {
        Serial.println(smartkv::staticErrorMessage(ec));
        return;
    }

    kv.put<uint32_t>("boot", 42);
    kv.put("cfg_json", "{\"mode\":\"auto\",\"temp\":24}\n"); // Raw text (no length prefix)

    if (auto stream = kv.openStream("cfg_json")) {
        // Plug straight into ArduinoJson, WebServer, or readStringUntil():
        String line = stream.readStringUntil('\n');
        Serial.println(line);
    }
}

void loop() {
    if (kv.maintenanceNeeded()) {
        kv.tick();
    }
}
```

### Custom Type with Automatic `TypeId`

```cpp
struct RelayConfig {
    uint8_t pin = 0;
    bool activeLow = false;
    uint16_t pulseMs = 500;
};

namespace smartkv {
template <>
struct Serializer<RelayConfig> {
    static constexpr bool supported = true;
    // typeId is optional — SmartKV generates a deterministic ID in [0x1000..0xFFFF]!
    static constexpr FormatVersion version = 1u;

    static size_t encodedSize(const RelayConfig&) noexcept { return 4u; }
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
}
```

---

## Documentation

| Document | Contents |
|---|---|
| **[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)** | System block diagrams, sequence flows, `MemoryPool` slabs, `SharedMount`, wire format & struct packing |
| **[docs/API.md](docs/API.md)** | Complete API reference, `ValueStream`, `Auto TypeId`, compression, concurrency & compile-time flags |
| **[docs/BENCHMARKS.md](docs/BENCHMARKS.md)** | Real ESP8266 hardware benchmarks, visual charts & `v1.0 -> v1.2` comparisons |
| **[CHANGELOG.md](CHANGELOG.md)** | Detailed release history |

### Examples
- [`examples/BasicUsage`](examples/BasicUsage/BasicUsage.ino) — Getting started
- [`examples/CustomTypes`](examples/CustomTypes/CustomTypes.ino) — Manual, automatic & name-frozen `TypeId` + nested containers
- [`examples/MultiInstance`](examples/MultiInstance/MultiInstance.ino) — `SharedMount`, per-key locking, read-only & shared `MemoryPool`
- [`examples/StreamingAndSlice`](examples/StreamingAndSlice/StreamingAndSlice.ino) — `openStream()`, `streamValue()`, `readSlice()` & hardware verification
- [`examples/DiagnosticsAndConfig`](examples/DiagnosticsAndConfig/DiagnosticsAndConfig.ino) — Config presets, logging & error hooks
- [`examples/Benchmark`](examples/Benchmark/Benchmark.ino) — Full multi-profile hardware benchmark suite

---

## Build & Test Commands

```bash
pio run -e esp8266_d1_mini   # Build ESP8266
pio run -e esp32dev          # Build ESP32
pio test -e native           # Run host unit tests
```

## License

Released under the [MIT License](LICENSE).
