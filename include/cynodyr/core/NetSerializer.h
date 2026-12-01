#pragma once

/// @file NetSerializer.h
/// The autonomous binary codec of CyNodyr (ByteWriter / ByteReader, little-endian, varints) and the
/// INetSerializer interface through which an external schema-aware codec (CyKive) can replace the
/// built-in delta of opaque entity payloads.
///
/// ByteReader never reads out of bounds and never throws: a read past the end returns zero and sets
/// a sticky failure flag, checked once with ok() after a whole frame was decoded.

#include <cynodyr/core/Types.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace cynodyr {

class ByteWriter {
public:
    ByteWriter() = default;
    explicit ByteWriter(std::size_t reserve) { buffer_.reserve(reserve); }

    void u8(std::uint8_t v) { buffer_.push_back(v); }
    void u16(std::uint16_t v) { le(v, 2); }
    void u32(std::uint32_t v) { le(v, 4); }
    void u64(std::uint64_t v) { le(v, 8); }
    void i64(std::int64_t v) { le(static_cast<std::uint64_t>(v), 8); }
    void f32(float v) {
        std::uint32_t bits;
        std::memcpy(&bits, &v, sizeof bits);
        u32(bits);
    }
    void f64(double v) {
        std::uint64_t bits;
        std::memcpy(&bits, &v, sizeof bits);
        u64(bits);
    }
    /// Unsigned LEB128, 1 to 10 bytes.
    void varU(std::uint64_t v) {
        while (v >= 0x80) {
            buffer_.push_back(static_cast<std::uint8_t>((v & 0x7F) | 0x80));
            v >>= 7;
        }
        buffer_.push_back(static_cast<std::uint8_t>(v));
    }
    /// Zigzag signed varint.
    void varI(std::int64_t v) { varU((static_cast<std::uint64_t>(v) << 1) ^ static_cast<std::uint64_t>(v >> 63)); }
    /// Raw bytes, no length prefix.
    void raw(std::span<const std::uint8_t> data) { buffer_.insert(buffer_.end(), data.begin(), data.end()); }
    /// Length-prefixed bytes.
    void bytes(std::span<const std::uint8_t> data) {
        varU(data.size());
        raw(data);
    }
    void str(std::string_view text) {
        varU(text.size());
        buffer_.insert(buffer_.end(), text.begin(), text.end());
    }
    void peerId(const PeerId &id) {
        const auto b = id.bytes();
        buffer_.insert(buffer_.end(), b.begin(), b.end());
    }
    void vec3d(const cyskalyr::DVec3 &v) {
        f64(v.x);
        f64(v.y);
        f64(v.z);
    }
    void patchU32(std::size_t offset, std::uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            buffer_[offset + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v >> (8 * i));
        }
    }

    [[nodiscard]] std::size_t size() const noexcept { return buffer_.size(); }
    [[nodiscard]] bool empty() const noexcept { return buffer_.empty(); }
    [[nodiscard]] std::span<const std::uint8_t> view() const noexcept { return buffer_; }
    [[nodiscard]] std::vector<std::uint8_t> &buffer() noexcept { return buffer_; }
    [[nodiscard]] std::vector<std::uint8_t> take() noexcept { return std::move(buffer_); }
    void clear() noexcept { buffer_.clear(); }
    void truncate(std::size_t size) { buffer_.resize(size); }

private:
    void le(std::uint64_t v, int count) {
        for (int i = 0; i < count; ++i) {
            buffer_.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
        }
    }
    std::vector<std::uint8_t> buffer_;
};

class ByteReader {
public:
    ByteReader() = default;
    explicit ByteReader(std::span<const std::uint8_t> data) noexcept : data_(data) {}

    [[nodiscard]] bool ok() const noexcept { return !failed_; }
    [[nodiscard]] std::size_t remaining() const noexcept { return data_.size() - pos_; }
    [[nodiscard]] bool atEnd() const noexcept { return pos_ == data_.size(); }
    [[nodiscard]] std::size_t position() const noexcept { return pos_; }
    void fail() noexcept { failed_ = true; }

    std::uint8_t u8() noexcept { return static_cast<std::uint8_t>(le(1)); }
    std::uint16_t u16() noexcept { return static_cast<std::uint16_t>(le(2)); }
    std::uint32_t u32() noexcept { return static_cast<std::uint32_t>(le(4)); }
    std::uint64_t u64() noexcept { return le(8); }
    std::int64_t i64() noexcept { return static_cast<std::int64_t>(le(8)); }
    float f32() noexcept {
        const std::uint32_t bits = u32();
        float v;
        std::memcpy(&v, &bits, sizeof v);
        return v;
    }
    double f64() noexcept {
        const std::uint64_t bits = u64();
        double v;
        std::memcpy(&v, &bits, sizeof v);
        return v;
    }
    std::uint64_t varU() noexcept {
        std::uint64_t v = 0;
        for (int shift = 0; shift < 70; shift += 7) {
            if (pos_ >= data_.size()) {
                failed_ = true;
                return 0;
            }
            const std::uint8_t b = data_[pos_++];
            if (shift == 63 && b > 1) {
                failed_ = true; // overflows 64 bits
                return 0;
            }
            v |= static_cast<std::uint64_t>(b & 0x7F) << shift;
            if ((b & 0x80) == 0) {
                return v;
            }
        }
        failed_ = true;
        return 0;
    }
    std::int64_t varI() noexcept {
        const std::uint64_t z = varU();
        return static_cast<std::int64_t>((z >> 1) ^ (~(z & 1) + 1));
    }
    /// A varint that must not exceed `max`; fails otherwise.
    std::uint64_t varUBounded(std::uint64_t max) noexcept {
        const std::uint64_t v = varU();
        if (v > max) {
            failed_ = true;
            return 0;
        }
        return v;
    }
    /// `count` raw bytes; an empty span and a failure when fewer remain.
    std::span<const std::uint8_t> raw(std::size_t count) noexcept {
        if (failed_ || count > remaining()) {
            failed_ = true;
            return {};
        }
        const auto out = data_.subspan(pos_, count);
        pos_ += count;
        return out;
    }
    /// Length-prefixed bytes of at most `maxLength`.
    std::span<const std::uint8_t> bytes(std::size_t maxLength) noexcept {
        const std::uint64_t n = varU();
        if (failed_ || n > maxLength) {
            failed_ = true;
            return {};
        }
        return raw(static_cast<std::size_t>(n));
    }
    std::string str(std::size_t maxLength) {
        const auto b = bytes(maxLength);
        return std::string(reinterpret_cast<const char *>(b.data()), b.size());
    }
    PeerId peerId() noexcept {
        const auto b = raw(PeerId::kSize);
        if (b.size() != PeerId::kSize) {
            return {};
        }
        return PeerId::fromBytes(b).value_or(PeerId{});
    }
    cyskalyr::DVec3 vec3d() noexcept {
        cyskalyr::DVec3 v;
        v.x = f64();
        v.y = f64();
        v.z = f64();
        return v;
    }
    /// Everything not read yet, consumed.
    std::span<const std::uint8_t> rest() noexcept { return raw(remaining()); }

private:
    std::uint64_t le(int count) noexcept {
        if (failed_ || static_cast<std::size_t>(count) > remaining()) {
            failed_ = true;
            return 0;
        }
        std::uint64_t v = 0;
        for (int i = 0; i < count; ++i) {
            v |= static_cast<std::uint64_t>(data_[pos_ + static_cast<std::size_t>(i)]) << (8 * i);
        }
        pos_ += static_cast<std::size_t>(count);
        return v;
    }

    std::span<const std::uint8_t> data_{};
    std::size_t pos_{0};
    bool failed_{false};
};

/// Delta codec of the opaque, game-defined payload of an entity.
///
/// CyNodyr replicates the transform of an entity itself and treats the rest of its state as a byte
/// blob of a given TypeId. The default implementation diffs blobs byte-wise; a schema-aware codec
/// (CyNodyr::CyKiveCodec, on CyKive's BitStream and DeltaCodec) implements this interface to diff
/// field by field and to version the layout.
///
/// Implementations must be deterministic and thread-safe, and decodeDelta() must reject any input
/// that would produce more than `maxSize` bytes.
class INetSerializer {
public:
    virtual ~INetSerializer() = default;

    /// Writes what turns `baseline` into `current`. `baseline` is empty for a first transmission.
    virtual void encodeDelta(TypeId type, std::span<const std::uint8_t> baseline,
                             std::span<const std::uint8_t> current, ByteWriter &out) const = 0;

    /// Rebuilds `current` from `baseline` and the bytes written by encodeDelta().
    /// @return false when the input is malformed; `out` is then unspecified.
    [[nodiscard]] virtual bool decodeDelta(TypeId type, std::span<const std::uint8_t> baseline, ByteReader &in,
                                           std::vector<std::uint8_t> &out, std::size_t maxSize) const = 0;
};

/// The built-in codec: XOR against the baseline, zero runs elided. No schema needed.
class XorDeltaSerializer final : public INetSerializer {
public:
    void encodeDelta(TypeId type, std::span<const std::uint8_t> baseline, std::span<const std::uint8_t> current,
                     ByteWriter &out) const override;
    [[nodiscard]] bool decodeDelta(TypeId type, std::span<const std::uint8_t> baseline, ByteReader &in,
                                   std::vector<std::uint8_t> &out, std::size_t maxSize) const override;
};

/// Shared instance of the built-in codec.
[[nodiscard]] const INetSerializer &defaultNetSerializer() noexcept;

} // namespace cynodyr
