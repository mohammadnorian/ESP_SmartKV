# SmartKV Architecture

SmartKV is engineered for **RAM-constrained 32-bit microcontrollers** (ESP8266 ~40 KB usable heap primary, ESP32 secondary) with strict `-std=gnu++17 -fno-exceptions -fno-rtti` discipline, **zero background threads**, and **predictable bounded memory**.

---

## 1. System Block Diagram

```mermaid
flowchart TB
    subgraph APP["Application Layer (Arduino / PlatformIO C++17)"]
        A1["Sketch / Tasks / Handlers"]
        A2["ArduinoJson / WebServer (::Stream)"]
        A3["Custom Types (Serializer<T> + Auto TypeId)"]
    end

    subgraph API["Public Facade"]
        SKV["SmartKV Handle (begin / put / get / openStream / remove / tick)"]
        ERR["Error Layer (std::error_code + PROGMEM + ErrorCallback)"]
        LOG["Logger (ESP32 esp_log / ESP8266 Serial + PROGMEM)"]
    end

    subgraph RT["SharedMount Runtime Coordinator"]
        SM["SharedMount (per normalized directory)"]
        KL["Lazy Per-Key Lock Table (ScopedKeyLock)"]
        MTX["PlatformMutex (FreeRTOS on ESP32 / no-op on ESP8266)"]
    end

    subgraph CORE["Core Storage Subsystems"]
        MP["MemoryPool (16/32/64/128/256 B Slabs + Adaptive Balancer)"]
        IDX["IndexEngine (Linear Hashing: 12 B entry / 64 B bucket)"]
        CCH["CacheEngine (4-bit TinyLFU CMS + Intrusive LRU)"]
        STG["StorageEngine (Append-Only Log + Checkpoint + Compaction)"]
        CMP["Compression (Zero-RAM PackBits Byte-Run RLE)"]
        SER["Serialization (Explicit LE Streaming Codecs)"]
        VS["ValueStream (RAII ::Stream, FULL_RAM / STREAM)"]
    end

    subgraph FS["Storage Abstraction"]
        IFS["IFilesystem / IFile (Zero-Heap Fixed Handle Pool)"]
        LFS["LittleFS Flash Storage"]
    end

    A1 --> SKV
    A3 --> SER
    SKV --> SM
    SM --> KL
    SM --> MTX
    SM --> IDX
    SM --> CCH
    SM --> STG
    SKV --> ERR
    SKV --> LOG
    SKV --> VS
    A2 <--> VS
    STG --> SER
    STG --> CMP
    STG --> IDX
    IDX --> MP
    CCH --> MP
    VS --> MP
    VS --> CMP
    STG --> IFS
    VS --> IFS
    IFS --> LFS
```

---

## 2. Read, Write & `openStream()` Data Flow

```mermaid
sequenceDiagram
    participant App as Application
    participant SKV as SmartKV Facade
    participant CCH as CacheEngine (TinyLFU+LRU)
    participant IDX as IndexEngine (RAM)
    participant STG as StorageEngine
    participant FS as LittleFS

    Note over App,FS: Fast Write Path (put <= 128 B)
    App->>SKV: put("cfg", value)
    SKV->>SKV: Serialize ONCE into stackBuf[128]
    SKV->>CCH: matchesExact(hash, key, bytes)
    alt Value unchanged (RAM hit)
        CCH-->>SKV: true (skip flash read & write!)
        SKV-->>App: ok()
    else New or changed
        SKV->>STG: putRaw(bytes) [optional RLE]
        STG->>FS: open(Append) -> write SKV1+COMT -> flush -> close
        STG->>IDX: upsert(12 B entry)
        SKV->>CCH: update entry (forceUpdate=true)
        SKV-->>App: ok()
    end

    Note over App,FS: Fast Read Path (get)
    App->>SKV: get("cfg", out)
    SKV->>CCH: get(hash, key)
    alt Hot Cache Hit (~29 us)
        CCH-->>SKV: bytes from RAM
        SKV-->>App: ok()
    else Cache Miss (keepLogHandleOpen=true, ~250 us)
        SKV->>IDX: find(hash, keyLen, tag) + verify key on disk
        STG->>FS: single-pass read + streaming CRC32
        STG-->>SKV: decoded value
        SKV->>CCH: TinyLFU admit (if hot enough)
        SKV-->>App: ok()
    end

    Note over App,FS: Modern ValueStream Path (openStream)
    App->>SKV: openStream("json")
    alt Fits in 32 B inline or free MemoryPool (FULL_RAM)
        STG->>FS: burst read + RLE decode via existing handle
        STG-->>App: ValueStream (0 open handles, O(1) RAM seek!)
    else Larger than free MemoryPool (STREAM)
        STG->>FS: open dedicated handle
        STG-->>App: ValueStream (pool block or 32 B inline fallback)
    end
    App->>App: read() / peek() / seek() / readBytes() / ArduinoJson
    App->>SKV: ~ValueStream() -> 100% pool bytes & handle returned
```

---

## 3. `MemoryPool` Slab Architecture & Lazy Adaptive Balancing

All internal buffers for `IndexEngine`, `CacheEngine`, `ValueStream`, and user `PooledVector<T>` containers flow through a single budget-enforced slab pool with **zero per-slot headers**:

```mermaid
flowchart LR
    subgraph POOL["MemoryPool (Hard Ceiling: maxTotalBytes)"]
        C0["Class 0: 16 B slots (compact: 4/page)"]
        C1["Class 1: 32 B slots (compact: 2/page)"]
        C2["Class 2: 64 B slots (compact: 2/page) <- IndexBucket"]
        C3["Class 3: 128 B slots (compact: 1/page)"]
        C4["Class 4: 256 B slots (compact: 1/page)"]
        OVR["Oversized (> 256 B): tracked against maxTotalBytes"]
    end

    IDX["IndexEngine (MemoryTag::Index)"] --> POOL
    CCH["CacheEngine (MemoryTag::Cache)"] --> POOL
    VS["ValueStream (MemoryTag::General)"] --> POOL
    USR["PoolAllocator<T> / PooledVector<T>"] --> POOL

    BAL["Lazy Adaptive Balancer (hasBorrow_ fast path + cooldown)"] -.-> IDX
    BAL -.-> CCH
```

### Key RAM Safeguards
- **Incremental growth**: Pages are allocated only when demanded, never eagerly at `begin()`.
- **`compactPages = true` (ESP8266 default)**: Cuts idle slab slot waste (`freeSlots: 18 -> 5`, `realPages: 1936 B -> 1360 B` measured on hardware).
- **`enforceHardPageLimit = true` (ultra-low budgets)**: Counts real heap page bytes including the 16 B `SlabPage` header so `realPages <= maxTotalBytes` holds strictly (e.g., `592 B <= 640 B` in `UltraLowRam(640)`).
- **Immediate reclamation**: Empty slab pages return to the system heap immediately when `releaseEmptyPages = true`.
- **Cooperative eviction**: When `sharePool = true`, memory pressure evicts cache entries round-robin across live mounts before failing an allocation.

---

## 4. Multi-Instance `SharedMount` & Safe Concurrency

```mermaid
flowchart TD
    H1["SmartKV Handle A1 (/cfg, rw)"] --> M1["SharedMount #1 (/cfg)"]
    H2["SmartKV Handle A2 (/cfg, rw)"] --> M1
    H3["SmartKV Handle A3 (/cfg, ro)"] --> M1
    H4["SmartKV Handle B1 (/logs, rw)"] --> M2["SharedMount #2 (/logs)"]

    M1 --> MP["Shared MemoryPool (sharePool = true)"]
    M2 --> MP

    M1 --> S1["1x StorageEngine + IndexEngine + CacheEngine + Lazy KeyLocks"]
    M2 --> S2["1x StorageEngine + IndexEngine + CacheEngine"]
```

- **Same directory**: Multiple handles attach to the **same `SharedMount`** (single authoritative log, index, and cache). Concurrent writes to distinct keys succeed without conflict; conflicting access to an explicitly locked key returns `ErrorCode::Busy`.
- **Different directories**: Completely isolated data logs, indexes, and caches, while sharing one cooperative `MemoryPool` by default (`1,128 B` / `20.1%` real RAM saved across 3 mounts + 4 handles on ESP8266).
- **ESP32 dual-core safety**: A FreeRTOS recursive mutex guards every mount transition automatically.

---

## 5. On-Disk Storage Format & Power-Loss Safety

```mermaid
flowchart LR
    subgraph FILES["Directory on LittleFS (e.g. /smartkv)"]
        MAN["manifest.bin + manifest.bak (SKM1 + CRC32)"]
        LOG["data_<gen>.log (Append-Only Records)"]
        CKP["ckpt_<gen>.bin (SKC1 Index Snapshot + CRC32)"]
        BLB["blob_<id>.bin (Optional External Blobs)"]
    end

    subgraph REC["Binary Record Layout (Little-Endian)"]
        HDR["RecordHeader (SKV1, version, flags, typeId, ver, keyLen, valLen, seq, hash)"]
        KEY["Key Bytes [keyLen]"]
        VAL["Payload [valLen] (raw or RLE or 16 B BlobDesc)"]
        TRL["Trailer (CRC32 + 'COMT' Commit Marker)"]
    end

    MAN --> LOG
    MAN --> CKP
    LOG --> REC
    HDR --> KEY --> VAL --> TRL
```

### Record Header Flags
| Bit | Constant | Meaning |
|---|---|---|
| `0x01` | `kFlagTombstone` | Logical key deletion marker |
| `0x02` | `kFlagCompressed` | PackBits byte-run RLE compressed payload |
| `0x04` | `kFlagEncrypted` | Reserved for future streaming encryption |
| `0x08` | `kFlagExternalBlob` | Payload holds a 16 B `ExternalBlobDesc` pointing to `blob_<id>.bin` |

### Crash & Power-Loss Guarantees
1. **Committed records only**: Startup recovery checks magic (`SKV1`), bounds, IEEE 802.3 CRC32, and trailing `COMT` marker. Trailing partial/corrupt bytes are skipped safely.
2. **Two-generation compaction**: Compaction writes active keys to `data_<gen+1>.log`, replays & validates it, atomically commits `manifest.tmp -> manifest.bin` (backing up `.bak`), and **only then** deletes `data_<gen>.log`.
3. **Orphan temp cleanup**: Startup automatically removes stale `manifest.tmp` and `ckpt_*.tmp` files left behind by mid-write power cuts.
4. **Streaming fallback compaction**: When `UltraLowRam` enters `fallbackMode`, `compactFallback()` still compacts the log safely with zero RAM index entries.

---

## 6. Struct Packing & Bitfield Layout (32-Bit Targets)

SmartKV avoids `__attribute__((packed))` (which triggers slow unaligned loads and `Exception 9` risks on Xtensa ESP8266). Instead, structs use **natural alignment ordering + C++17 bitfields**, enforced by compile-time `static_assert` guards:

| Structure | Size (32-bit) | Packing Highlights |
|---|---:|---|
| `IndexEntry` | `12 B` | `hash(4) + offset(4) + keyLen(2) + flags(1) + tag(1)` |
| `IndexBucket` | `64 B` | `5 x IndexEntry(60) + next(2) + count(1) + pad(1)` — exact 64 B slab fit |
| `CacheNode` | `20 B` | Zero dead padding bytes |
| `StorageConfig` | `32 B` *(was 44 B)* | 8 booleans in 1 byte + `compactionDeadPercent : 7` |
| `MemoryConfig` | `24 B` *(was 28 B)* | 5 booleans + `LowMemoryPolicy : 1` in 1 byte |
| `CacheConfig` | `16 B` | `enabled : 1`, `CachePolicy : 1`, `bypassLargeValues : 1` |
| `DiagnosticsConfig` | `1 B` *(was 2 B)* | Both flags in 1 byte |
| `Logger::moduleState_[11]` | `11 B` *(was 22 B)* | `level : 3` + `override : 1` per module |
| `ArduinoFSAdapter::inUseMask_` | `1 B` *(was 4 B)* | 1 bit per open handle slot |
