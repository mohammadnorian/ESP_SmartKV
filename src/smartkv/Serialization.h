/**
 * @file Serialization.h
 * @brief C++17 streaming type-aware serialization engine with custom Serializer<T> support.
 *
 * Avoids raw struct memcpy so endianness, padding, alignment, pointers, and schema versions
 * are always handled explicitly. Supports primitives, strings, byte blobs, std::array,
 * std::vector, std::pair, arbitrary nested compositions, and user-defined Serializer<T>.
 */

#ifndef SMARTKV_SERIALIZATION_H
#define SMARTKV_SERIALIZATION_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include "smartkv/Error.h"
#include "smartkv/StorageFormat.h"
#include "smartkv/Types.h"

#if defined(SKV_HAS_ARDUINO)
#  include <WString.h>
#endif

namespace smartkv {

// ---------------------------------------------------------------------------
// Standard TypeId assignments (values >= 0x1000 are reserved for custom user types)
// ---------------------------------------------------------------------------
namespace TypeIds {
    inline constexpr TypeId kUnknown  = 0x0000u;
    inline constexpr TypeId kBool     = 0x0001u;
    inline constexpr TypeId kChar     = 0x0002u;
    inline constexpr TypeId kInt8     = 0x0003u;
    inline constexpr TypeId kUint8    = 0x0004u;
    inline constexpr TypeId kInt16    = 0x0005u;
    inline constexpr TypeId kUint16   = 0x0006u;
    inline constexpr TypeId kInt32    = 0x0007u;
    inline constexpr TypeId kUint32   = 0x0008u;
    inline constexpr TypeId kInt64    = 0x0009u;
    inline constexpr TypeId kUint64   = 0x000Au;
    inline constexpr TypeId kFloat    = 0x000Bu;
    inline constexpr TypeId kDouble   = 0x000Cu;
    inline constexpr TypeId kString   = 0x0010u;
    inline constexpr TypeId kBlob     = 0x0011u;
    inline constexpr TypeId kArray    = 0x0020u;
    inline constexpr TypeId kVector   = 0x0021u;
    inline constexpr TypeId kPair     = 0x0022u;
    inline constexpr TypeId kCustomBase = 0x1000u;
} // namespace TypeIds

/** @brief Current built-in codec schema version. */
inline constexpr FormatVersion kCodecVersion = 1u;

// ---------------------------------------------------------------------------
// Streaming Writer / Reader interfaces (avoids full-size temporary buffers)
// ---------------------------------------------------------------------------

/** @brief Abstract byte sink used by streaming serializers. */
class IWriter {
public:
    virtual ~IWriter() = default;
    virtual std::error_code write(const uint8_t* data, size_t len) noexcept = 0;
};

/** @brief Abstract byte source used by streaming deserializers. */
class IReader {
public:
    virtual ~IReader() = default;
    virtual std::error_code read(uint8_t* data, size_t len) noexcept = 0;
    virtual size_t remaining() const noexcept = 0;
};

/** @brief Fixed-buffer IWriter (zero heap allocation). */
class BufferWriter final : public IWriter {
public:
    BufferWriter(uint8_t* buf, size_t cap) noexcept : buf_(buf), cap_(cap) {}

    std::error_code write(const uint8_t* data, size_t len) noexcept override {
        if (len > cap_ - pos_) {
            return make_error_code(ErrorCode::BufferTooSmall);
        }
        if (len > 0 && data != nullptr) {
            std::memcpy(buf_ + pos_, data, len);
        }
        pos_ += len;
        return ok();
    }

    size_t written() const noexcept { return pos_; }

private:
    uint8_t* buf_;
    size_t cap_;
    size_t pos_ = 0;
};

/** @brief Size-counting IWriter that never stores bytes (computes exact serialized length). */
class CountingWriter final : public IWriter {
public:
    std::error_code write(const uint8_t*, size_t len) noexcept override {
        count_ += len;
        return ok();
    }
    size_t size() const noexcept { return count_; }

private:
    size_t count_ = 0;
};

/** @brief Fixed-buffer IReader (bounds-checked, zero heap allocation). */
class BufferReader final : public IReader {
public:
    BufferReader(const uint8_t* buf, size_t len) noexcept : buf_(buf), len_(len) {}

    std::error_code read(uint8_t* data, size_t len) noexcept override {
        if (len > remaining()) {
            return make_error_code(ErrorCode::DeserializationFailed);
        }
        if (len > 0 && data != nullptr) {
            std::memcpy(data, buf_ + pos_, len);
        }
        pos_ += len;
        return ok();
    }

    size_t remaining() const noexcept override { return len_ - pos_; }

private:
    const uint8_t* buf_;
    size_t len_;
    size_t pos_ = 0;
};

// ---------------------------------------------------------------------------
// Primary Serializer<T> extension point
// ---------------------------------------------------------------------------

/**
 * @brief Extensible serialization trait.
 *
 * Specialize smartkv::Serializer<YourType> to add custom persistent formats:
 * - static constexpr bool supported = true;
 * - (optional) static constexpr TypeId typeId = ...; // If omitted, auto-generated deterministically
 *   in [0x1000 .. 0xFFFF] from the type name at compile time (0 B RAM).
 * - static constexpr FormatVersion version = 1;
 * - static size_t encodedSize(const YourType& v) noexcept;
 * - static std::error_code serialize(const YourType& v, IWriter& w) noexcept;
 * - static std::error_code deserialize(YourType& out, IReader& r) noexcept;
 */
template <typename T, typename Enable = void>
struct Serializer {
    static constexpr bool supported = false;
    static constexpr TypeId typeId = TypeIds::kUnknown;
    static constexpr FormatVersion version = kCodecVersion;
};

// ---------------------------------------------------------------------------
// Deterministic compile-time automatic TypeId generation (0 B RAM)
// ---------------------------------------------------------------------------

namespace detail {

constexpr TypeId foldTypeIdHash(uint32_t h) noexcept {
    const uint16_t folded = static_cast<uint16_t>((h ^ (h >> 16)) & 0xFFFFu);
    const uint32_t span = 0x10000u - static_cast<uint32_t>(TypeIds::kCustomBase);
    return static_cast<TypeId>(TypeIds::kCustomBase + (static_cast<uint32_t>(folded) % span));
}

constexpr TypeId hashTypeIdRange(const char* s, size_t start, size_t end) noexcept {
    uint32_t h = 2166136261u; // FNV-1a 32-bit offset basis
    for (size_t i = start; i < end && s[i] != '\0'; ++i) {
        h ^= static_cast<uint8_t>(s[i]);
        h *= 16777619u;
    }
    return foldTypeIdHash(h);
}

template <typename T, typename = void>
struct HasCustomTypeId : std::false_type {};

template <typename T>
struct HasCustomTypeId<T, std::void_t<decltype(Serializer<T>::typeId)>> : std::true_type {};

} // namespace detail

/**
 * @brief Computes a stable compile-time custom TypeId in [0x1000 .. 0xFFFF] from @p name.
 *        Useful if you later rename a C++ struct and want to freeze its stored wire ID.
 */
constexpr TypeId autoTypeId(const char* name) noexcept {
    if (name == nullptr) {
        return TypeIds::kCustomBase;
    }
    size_t len = 0;
    while (name[len] != '\0') {
        ++len;
    }
    return detail::hashTypeIdRange(name, 0u, len);
}

/**
 * @brief Automatically generates a deterministic compile-time TypeId in [0x1000 .. 0xFFFF]
 *        from C++ type @p T (zero RAM, zero manual counters, stable across reboots/file order).
 */
template <typename T>
constexpr TypeId autoTypeIdFor() noexcept {
#if defined(__GNUC__) || defined(__clang__)
    const char* sig = __PRETTY_FUNCTION__;
    size_t start = 0u;
    while (sig[start] != '\0') {
        if (sig[start] == 'T' && sig[start + 1u] == ' ' &&
            sig[start + 2u] == '=' && sig[start + 3u] == ' ') {
            start += 4u;
            break;
        }
        ++start;
    }
    size_t end = start;
    while (sig[end] != '\0' && sig[end] != ';' && sig[end] != ']') {
        ++end;
    }
    return detail::hashTypeIdRange(sig, start, end);
#elif defined(_MSC_VER)
    const char* sig = __FUNCSIG__;
    size_t start = 0u;
    while (sig[start] != '\0') {
        if (sig[start] == '<') {
            ++start;
            break;
        }
        ++start;
    }
    size_t end = start;
    while (sig[end] != '\0' && sig[end] != '>') {
        ++end;
    }
    return detail::hashTypeIdRange(sig, start, end);
#else
    return TypeIds::kCustomBase;
#endif
}

/**
 * @brief Resolves Serializer<T>::typeId if explicitly declared, otherwise calls autoTypeIdFor<T>().
 */
template <typename T>
constexpr TypeId resolveTypeId() noexcept {
    if constexpr (detail::HasCustomTypeId<T>::value) {
        return Serializer<T>::typeId;
    } else {
        return autoTypeIdFor<T>();
    }
}

/** @brief Convenience macro to compute a stable compile-time TypeId from a type token. */
#define SKV_AUTO_TYPE_ID(TypeName) ::smartkv::autoTypeId(#TypeName)

// ---------------------------------------------------------------------------
// Primitive helper encoders/decoders (explicit little-endian)
// ---------------------------------------------------------------------------
namespace detail {

inline std::error_code writeU32Le(IWriter& w, uint32_t v) noexcept {
    uint8_t b[4];
    format::writeLe32(b, v);
    return w.write(b, 4);
}

inline std::error_code readU32Le(IReader& r, uint32_t& v) noexcept {
    uint8_t b[4];
    const auto ec = r.read(b, 4);
    if (!ec) {
        v = format::readLe32(b);
    }
    return ec;
}

template <typename IntT>
struct IntegralSerializer {
    static constexpr bool supported = true;
    static constexpr FormatVersion version = kCodecVersion;
    static constexpr TypeId typeId =
        std::is_same<IntT, bool>::value ? TypeIds::kBool :
        std::is_same<IntT, char>::value ? TypeIds::kChar :
        (sizeof(IntT) == 1 ? (std::is_signed<IntT>::value ? TypeIds::kInt8 : TypeIds::kUint8) :
         sizeof(IntT) == 2 ? (std::is_signed<IntT>::value ? TypeIds::kInt16 : TypeIds::kUint16) :
         sizeof(IntT) == 4 ? (std::is_signed<IntT>::value ? TypeIds::kInt32 : TypeIds::kUint32) :
                             (std::is_signed<IntT>::value ? TypeIds::kInt64 : TypeIds::kUint64));

    static size_t encodedSize(const IntT&) noexcept { return sizeof(IntT); }

    static std::error_code serialize(const IntT& value, IWriter& w) noexcept {
        using UnsignedT = typename std::make_unsigned<IntT>::type;
        const UnsignedT u = static_cast<UnsignedT>(value);
        uint8_t buf[sizeof(IntT)];
        for (size_t i = 0; i < sizeof(IntT); ++i) {
            buf[i] = static_cast<uint8_t>((u >> (i * 8u)) & 0xFFu);
        }
        return w.write(buf, sizeof(IntT));
    }

    static std::error_code deserialize(IntT& out, IReader& r) noexcept {
        using UnsignedT = typename std::make_unsigned<IntT>::type;
        uint8_t buf[sizeof(IntT)];
        const auto ec = r.read(buf, sizeof(IntT));
        if (ec) {
            return ec;
        }
        UnsignedT u = 0;
        for (size_t i = 0; i < sizeof(IntT); ++i) {
            u |= static_cast<UnsignedT>(static_cast<UnsignedT>(buf[i]) << (i * 8u));
        }
        out = static_cast<IntT>(u);
        return ok();
    }
};

} // namespace detail

// bool
template <>
struct Serializer<bool> {
    static constexpr bool supported = true;
    static constexpr TypeId typeId = TypeIds::kBool;
    static constexpr FormatVersion version = kCodecVersion;

    static size_t encodedSize(const bool&) noexcept { return 1; }
    static std::error_code serialize(const bool& v, IWriter& w) noexcept {
        const uint8_t b = v ? 1u : 0u;
        return w.write(&b, 1);
    }
    static std::error_code deserialize(bool& out, IReader& r) noexcept {
        uint8_t b = 0;
        const auto ec = r.read(&b, 1);
        if (ec) return ec;
        if (b > 1u) return make_error_code(ErrorCode::DeserializationFailed);
        out = (b != 0);
        return ok();
    }
};

// All standard integer and char types (excluding bool)
template <typename T>
struct Serializer<T, typename std::enable_if<
    std::is_integral<T>::value && !std::is_same<T, bool>::value>::type>
    : detail::IntegralSerializer<T> {};

// float (IEEE-754 32-bit little-endian)
template <>
struct Serializer<float> {
    static constexpr bool supported = true;
    static constexpr TypeId typeId = TypeIds::kFloat;
    static constexpr FormatVersion version = kCodecVersion;
    static_assert(sizeof(float) == 4, "float must be 32-bit IEEE-754");

    static size_t encodedSize(const float&) noexcept { return 4; }
    static std::error_code serialize(const float& v, IWriter& w) noexcept {
        uint32_t bits = 0;
        std::memcpy(&bits, &v, 4);
        return detail::writeU32Le(w, bits);
    }
    static std::error_code deserialize(float& out, IReader& r) noexcept {
        uint32_t bits = 0;
        const auto ec = detail::readU32Le(r, bits);
        if (!ec) std::memcpy(&out, &bits, 4);
        return ec;
    }
};

// double (IEEE-754 64-bit little-endian)
template <>
struct Serializer<double> {
    static constexpr bool supported = true;
    static constexpr TypeId typeId = TypeIds::kDouble;
    static constexpr FormatVersion version = kCodecVersion;
    static_assert(sizeof(double) == 8, "double must be 64-bit IEEE-754");

    static size_t encodedSize(const double&) noexcept { return 8; }
    static std::error_code serialize(const double& v, IWriter& w) noexcept {
        uint64_t bits = 0;
        std::memcpy(&bits, &v, 8);
        return Serializer<uint64_t>::serialize(bits, w);
    }
    static std::error_code deserialize(double& out, IReader& r) noexcept {
        uint64_t bits = 0;
        const auto ec = Serializer<uint64_t>::deserialize(bits, r);
        if (!ec) std::memcpy(&out, &bits, 8);
        return ec;
    }
};

// std::string (stored as raw UTF-8/bytes without extra length prefix — record valueLen carries length)
template <>
struct Serializer<std::string> {
    static constexpr bool supported = true;
    static constexpr TypeId typeId = TypeIds::kString;
    static constexpr FormatVersion version = kCodecVersion;

    static size_t encodedSize(const std::string& v) noexcept { return v.size(); }

    static std::error_code serialize(const std::string& v, IWriter& w) noexcept {
        if (v.empty()) return ok();
        return w.write(reinterpret_cast<const uint8_t*>(v.data()), v.size());
    }

    static std::error_code deserialize(std::string& out, IReader& r) noexcept {
        const size_t len = r.remaining();
        out.clear();
        out.resize(len);
        if (len == 0) return ok();
        return r.read(reinterpret_cast<uint8_t*>(&out[0]), len);
    }
};

#if defined(SKV_HAS_ARDUINO)
// Arduino String (shares TypeIds::kString — 100% interoperable with std::string and const char*)
template <>
struct Serializer<::String> {
    static constexpr bool supported = true;
    static constexpr TypeId typeId = TypeIds::kString;
    static constexpr FormatVersion version = kCodecVersion;

    static size_t encodedSize(const ::String& v) noexcept { return v.length(); }

    static std::error_code serialize(const ::String& v, IWriter& w) noexcept {
        const size_t len = v.length();
        if (len == 0) return ok();
        return w.write(reinterpret_cast<const uint8_t*>(v.c_str()), len);
    }

    static std::error_code deserialize(::String& out, IReader& r) noexcept {
        const size_t len = r.remaining();
        out = "";
        if (len == 0) return ok();
        if (!out.reserve(len)) {
            return make_error_code(ErrorCode::OutOfMemory);
        }
        char chunk[65];
        while (r.remaining() > 0) {
            const size_t n = (r.remaining() < 64u) ? r.remaining() : 64u;
            const auto ec = r.read(reinterpret_cast<uint8_t*>(chunk), n);
            if (ec) {
                out = "";
                return ec;
            }
            chunk[n] = '\0';
            if (!out.concat(chunk)) {
                out = "";
                return make_error_code(ErrorCode::OutOfMemory);
            }
        }
        return ok();
    }
};
#endif

// ByteSpan (read-only binary blob serialization)
template <>
struct Serializer<ByteSpan> {
    static constexpr bool supported = true;
    static constexpr TypeId typeId = TypeIds::kBlob;
    static constexpr FormatVersion version = kCodecVersion;

    static size_t encodedSize(const ByteSpan& v) noexcept { return v.size; }

    static std::error_code serialize(const ByteSpan& v, IWriter& w) noexcept {
        if (v.empty()) return ok();
        return w.write(v.data, v.size);
    }
};

// Nested helper for length-prefixed strings when embedded inside containers
namespace detail {
inline std::error_code writeNestedString(const std::string& s, IWriter& w) noexcept {
    const auto ec = writeU32Le(w, static_cast<uint32_t>(s.size()));
    if (ec) return ec;
    return s.empty() ? ok() : w.write(reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

inline std::error_code readNestedString(std::string& out, IReader& r) noexcept {
    uint32_t len = 0;
    const auto ec = readU32Le(r, len);
    if (ec || len > r.remaining()) {
        return ec ? ec : make_error_code(ErrorCode::DeserializationFailed);
    }
    out.clear();
    out.resize(len);
    return (len == 0) ? ok() : r.read(reinterpret_cast<uint8_t*>(&out[0]), len);
}

template <typename T>
inline size_t nestedEncodedSize(const T& v) noexcept {
    return Serializer<T>::encodedSize(v);
}
inline size_t nestedEncodedSize(const std::string& v) noexcept {
    return 4u + v.size();
}

template <typename T>
inline std::error_code serializeNested(const T& v, IWriter& w) noexcept {
    return Serializer<T>::serialize(v, w);
}
inline std::error_code serializeNested(const std::string& v, IWriter& w) noexcept {
    return writeNestedString(v, w);
}

template <typename T>
inline std::error_code deserializeNested(T& out, IReader& r) noexcept {
    return Serializer<T>::deserialize(out, r);
}
inline std::error_code deserializeNested(std::string& out, IReader& r) noexcept {
    return readNestedString(out, r);
}

#if defined(SKV_HAS_ARDUINO)
inline size_t nestedEncodedSize(const ::String& v) noexcept {
    return 4u + v.length();
}

inline std::error_code serializeNested(const ::String& v, IWriter& w) noexcept {
    const size_t len = v.length();
    const auto ec = writeU32Le(w, static_cast<uint32_t>(len));
    if (ec) return ec;
    return (len == 0) ? ok() : w.write(reinterpret_cast<const uint8_t*>(v.c_str()), len);
}

inline std::error_code deserializeNested(::String& out, IReader& r) noexcept {
    uint32_t len = 0;
    const auto ec = readU32Le(r, len);
    if (ec || len > r.remaining()) {
        return ec ? ec : make_error_code(ErrorCode::DeserializationFailed);
    }
    out = "";
    if (len == 0) return ok();
    if (!out.reserve(len)) {
        return make_error_code(ErrorCode::OutOfMemory);
    }
    char chunk[65];
    uint32_t left = len;
    while (left > 0) {
        const size_t n = (left < 64u) ? left : 64u;
        const auto rec = r.read(reinterpret_cast<uint8_t*>(chunk), n);
        if (rec) {
            out = "";
            return rec;
        }
        chunk[n] = '\0';
        if (!out.concat(chunk)) {
            out = "";
            return make_error_code(ErrorCode::OutOfMemory);
        }
        left -= static_cast<uint32_t>(n);
    }
    return ok();
}
#endif
} // namespace detail

// std::pair<A, B>
template <typename A, typename B>
struct Serializer<std::pair<A, B>> {
    static constexpr bool supported = Serializer<A>::supported && Serializer<B>::supported;
    static constexpr TypeId typeId = TypeIds::kPair;
    static constexpr FormatVersion version = kCodecVersion;

    static size_t encodedSize(const std::pair<A, B>& v) noexcept {
        return detail::nestedEncodedSize(v.first) + detail::nestedEncodedSize(v.second);
    }

    static std::error_code serialize(const std::pair<A, B>& v, IWriter& w) noexcept {
        auto ec = detail::serializeNested(v.first, w);
        if (ec) return ec;
        return detail::serializeNested(v.second, w);
    }

    static std::error_code deserialize(std::pair<A, B>& out, IReader& r) noexcept {
        auto ec = detail::deserializeNested(out.first, r);
        if (ec) return ec;
        return detail::deserializeNested(out.second, r);
    }
};

// std::array<T, N>
template <typename T, size_t N>
struct Serializer<std::array<T, N>> {
    static constexpr bool supported = Serializer<T>::supported;
    static constexpr TypeId typeId = TypeIds::kArray;
    static constexpr FormatVersion version = kCodecVersion;

    static size_t encodedSize(const std::array<T, N>& arr) noexcept {
        size_t total = 4u;
        for (size_t i = 0; i < N; ++i) {
            total += detail::nestedEncodedSize(arr[i]);
        }
        return total;
    }

    static std::error_code serialize(const std::array<T, N>& arr, IWriter& w) noexcept {
        auto ec = detail::writeU32Le(w, static_cast<uint32_t>(N));
        if (ec) return ec;
        for (size_t i = 0; i < N; ++i) {
            ec = detail::serializeNested(arr[i], w);
            if (ec) return ec;
        }
        return ok();
    }

    static std::error_code deserialize(std::array<T, N>& out, IReader& r) noexcept {
        uint32_t count = 0;
        auto ec = detail::readU32Le(r, count);
        if (ec) return ec;
        if (count != N) {
            return make_error_code(ErrorCode::TypeMismatch);
        }
        for (size_t i = 0; i < N; ++i) {
            ec = detail::deserializeNested(out[i], r);
            if (ec) return ec;
        }
        return ok();
    }
};

// std::vector<T>
template <typename T>
struct Serializer<std::vector<T>> {
    static constexpr bool supported = Serializer<T>::supported;
    static constexpr TypeId typeId = TypeIds::kVector;
    static constexpr FormatVersion version = kCodecVersion;

    static size_t encodedSize(const std::vector<T>& vec) noexcept {
        size_t total = 4u;
        for (size_t i = 0; i < vec.size(); ++i) {
            total += detail::nestedEncodedSize(vec[i]);
        }
        return total;
    }

    static std::error_code serialize(const std::vector<T>& vec, IWriter& w) noexcept {
        auto ec = detail::writeU32Le(w, static_cast<uint32_t>(vec.size()));
        if (ec) return ec;
        for (size_t i = 0; i < vec.size(); ++i) {
            ec = detail::serializeNested(vec[i], w);
            if (ec) return ec;
        }
        return ok();
    }

    static std::error_code deserialize(std::vector<T>& out, IReader& r) noexcept {
        uint32_t count = 0;
        auto ec = detail::readU32Le(r, count);
        if (ec) return ec;
        // Sanity check: guard against bogus lengths triggering excessive allocations under -fno-exceptions.
        if (count > 65535u || count > r.remaining()) {
            return make_error_code(ErrorCode::DeserializationFailed);
        }
        out.clear();
        out.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            T item{};
            ec = detail::deserializeNested(item, r);
            if (ec) {
                out.clear();
                return ec;
            }
            out.push_back(std::move(item));
        }
        return ok();
    }
};

} // namespace smartkv

#endif // SMARTKV_SERIALIZATION_H
