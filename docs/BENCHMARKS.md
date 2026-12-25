# SmartKV Hardware Benchmarks

All numbers below were measured on **real hardware**:
- **Board**: WeMos D1 Mini (ESP8266 @ 80 MHz, 80 KB RAM, 4 MB Flash)
- **Toolchain**: PlatformIO `espressif8266` 4.2.1, Arduino Core 3.1.2, GCC 10.3 (`-std=gnu++17 -fno-exceptions -fno-rtti`)
- **Filesystem**: LittleFS

---

## 1. Visual Overview

```mermaid
xychart-beta
    title "ESP8266 Read Latency (microseconds, lower is better)"
    x-axis ["Cache HIT", "Direct Flash p95", "Cold Miss (keepOpen)", "readSlice 16B", "openStream FULL_RAM", "Cold (no keepOpen)"]
    y-axis "Latency (us)" 0 --> 12000
    bar [29, 94, 250, 334, 572, 11031]
```

```mermaid
xychart-beta
    title "ESP8266 Real Heap Used for 32 Keys (bytes, lower is better)"
    x-axis ["UltraLowRam 640", "Cache OFF (v1.2)", "Cache ON (v1.2)", "Cache ON (v1.0)"]
    y-axis "Bytes" 0 --> 3200
    bar [1200, 1560, 2304, 2848]
```

---

## 2. Full Profile Comparison (`v1.2.0`, 32 Keys)

| Metric | 1) Cache ON, `keepOpen=false` | **2) Cache ON, `keepOpen=true`** *(default)* | 3) Cache OFF, `keepOpen=true` | 4) `UltraLowRam(640)` |
|---|---:|---:|---:|---:|
| `freeHeap` at boot | `45,976 B` | **`45,976 B`** | `45,976 B` | `45,976 B` |
| `begin()` (fresh/recover) | `126.3 ms` | **`105.1 ms`** | `108.0 ms` | `111.1 ms` |
| `put` new (`4 B`) avg | `117.8 ms` | **`109.3 ms`** | `110.0 ms` | `120.9 ms` |
| `get` HOT avg / p95 | `29 / 22 us` | **`29 / 22 us`** | `462 / 94 us` | `11.7 ms` (fallback) |
| `get` cold miss avg / p95 | `11,031 / 11,206 us` | **`250 / 337 us`** | `207 / 283 us` | `12.6 ms` |
| `put` dup skip avg / p95 | `11,213 / 11,378 us` | **`624 / 325 us`** | **`188 / 243 us`** | `15.8 ms` |
| `putBatch` (8 keys) | `149.3 ms` | **`138.0 ms`** (`17.2 ms/key`) | `139.4 ms` | `178.2 ms` |
| `checkpoint()` | `293.5 ms` | **`298.5 ms`** | `302.6 ms` | `0.14 ms` *(skipped in fallback)* |
| `compact()` | `476.2 ms` | **`485.0 ms`** | `494.2 ms` | **`361.3 ms`** (`compactFallback`) |
| `verifyIntegrity` | `valid=24 corrupt=0` | `valid=24 corrupt=0` | `valid=24 corrupt=0` | `valid=24 corrupt=0` |
| `realPages` / `freeSlots` | `1,360 B / 5` | **`1,360 B / 5`** | **`656 B / 1`** | **`592 B / 0`** *(100% packed)* |
| Real heap delta | `2,008 B` | **`2,304 B`** | **`1,560 B`** | **`1,200 B`** |
| Leak after `end()` | **`0 B` (`frag=0%`)** | **`0 B` (`frag=0%`)** | **`0 B` (`frag=0%`)** | **`0 B` (`frag=0%`)** |

### Progress: `v1.0` -> `v1.2.0` (Profile 2 Default)
- **Free heap at boot**: `43,312 B` -> **`45,976 B`** (**`+2,664 B`**)
- **Heap used (32 keys)**: `2,848 B` -> **`2,304 B`** (**`−544 B` / −19%**)
- **`realPages`**: `1,936 B` -> **`1,360 B`** (**`−576 B` / −30%**)
- **`freeSlots`**: `18` -> **`5`** (**`−72%` waste**)
- **`begin()`**: `131.8 ms` -> **`105.1 ms`** (**−20%**)
- **`compact()`**: `560.2 ms` -> **`485.0 ms`** (**−13%**)
- **`putBatch(8)`**: `149.7 ms` -> **`138.0 ms`** (**6.3x faster per key than standalone `put()`**)

---

## 3. Streaming, Slicing & `ValueStream` (`65 / 65 PASS`)

Measured via [`examples/StreamingAndSlice/StreamingAndSlice.ino`](../examples/StreamingAndSlice/StreamingAndSlice.ino) (`cache.enabled = false` to measure raw storage/stream performance):

| Layout | `getBytes` | `readSlice(16 B)` | `streamValue` (CRC32) | `openStream` (full + 3x seek) | Leak |
|---|---:|---:|---:|---:|---:|
| Inline Uncompressed (`180 B`) | `534 us` | **`334 us`** | `474 us` | **`588 us`** | `0 B` |
| Inline RLE JSON (`151 B`) | `462 us` | `516 us` | `519 us` | **`572 us`** | `0 B` |
| ExtBlob Uncompressed (`512 B`) | `8,294 us` | `7,656 us` | `8,388 us` | `8,267 us` | `0 B` |
| ExtBlob RLE JSON (`464 B`) | `7,923 us` | `8,256 us` | `8,253 us` | `8,227 us` | `0 B` |

- Boot free heap improved **`46,520 B` -> `46,904 B`** and `begin()` struct footprint dropped **`1,296 B` -> `1,264 B` (`−32 B` exact)** after the bitfield/padding audit.
- `FULL_RAM` `openStream()` saved **`~4–20 ms`** by eliminating the extra LittleFS `open()`/`close()`, and returned 100% of temporary `MemoryPool` bytes on close (`delta = 0 B`, `maxBlock = 46,904 B`).
- `Inline` beat `ExtBlob` by **`~14x–15x`** on LittleFS reads.

---

## 4. Large-Value A/B Verdict (256–2048 B, JSON vs Random)

| Mode | 2048 B JSON `put` | 2048 B JSON `upd3` | 2048 B JSON `get5` | `compact()` | Log After Churn |
|---|---:|---:|---:|---:|---|
| `INLINE \| RLE OFF` | `267 ms` | `172 ms` | `3.7 ms` | `572 ms` | `31,920 -> 7,980 B` |
| **`INLINE \| RLE ON`** *(default)* | **`109 ms`** | **`125 ms`** | **`2.67 ms`** | **`539 ms`** | **`17,552 -> 4,388 B` (`14.3 KB` saved)** |
| `EXT512 \| RLE OFF` | `258 ms` | `322 ms` | `17.6 ms` | `575 ms` | `3,632 -> 908 B` |
| `EXT512 \| RLE ON` | `241 ms` | `313 ms` | `18.6 ms` | `664 ms` | `2,812 -> 703 B` |

---

## 5. Multi-Instance & Shared MemoryPool (3 Mounts, 4 Handles, 16 Keys)

| Mode | Total Real Heap Used | `PooledVector(8)` Extra Heap | Leak After All `end()` |
|---|---:|---:|---:|
| **`sharePool = true`** *(default)* | **`4,488 B`** | **`0 B`** (reused idle slab slot) | **`0 B`** |
| `sharePool = false` | `5,616 B` | `0 B` | **`0 B`** |

Sharing one cooperative `MemoryPool` saved **`1,128 B` (`20.1%`)** real system heap across 3 mounts and 4 live handles.
