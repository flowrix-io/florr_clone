#pragma once
// Little-endian binary read/write cursors.
//
// Nothing here writes type tags: both sides read the fields a message
// declares, in order. That costs a version check at connect time and buys back
// roughly a third of the bytes a self-describing format would spend.
//
// Reads are total. Running off the end sets a sticky failure flag and returns
// zeroes rather than throwing or reading out of bounds, so a handler checks
// ok() once at the end of a message instead of after every field.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <cstdint>
#include <cstring>
#include <string>
#include <type_traits>
#include <vector>

#include "shared/core/types.h"

namespace flix {

class ByteWriter {
  public:
    // Set up the output buffer.
    // Time O(1), space O(1).
    ByteWriter() { bytes_.reserve(256); }
    // Set up the output buffer.
    // Time O(1), space O(1).
    explicit ByteWriter(std::size_t reserve) { bytes_.reserve(reserve); }

    // Write an 8-bit unsigned integer.
    // Time O(1), space O(1) (amortized).
    void u8(std::uint8_t v) { bytes_.push_back(static_cast<std::byte>(v)); }
    // Write an 8-bit signed integer.
    // Time O(1), space O(1) (amortized).
    void i8(std::int8_t v) { u8(static_cast<std::uint8_t>(v)); }
    // Write a 16-bit unsigned integer.
    // Time O(1), space O(1) (amortized).
    void u16(std::uint16_t v) { raw(&v, sizeof v); }
    // Write a 16-bit signed integer.
    // Time O(1), space O(1) (amortized).
    void i16(std::int16_t v) { raw(&v, sizeof v); }
    // Write a 32-bit unsigned integer.
    // Time O(1), space O(1) (amortized).
    void u32(std::uint32_t v) { raw(&v, sizeof v); }
    // Write a 32-bit signed integer.
    // Time O(1), space O(1) (amortized).
    void i32(std::int32_t v) { raw(&v, sizeof v); }
    // Write a 64-bit unsigned integer.
    // Time O(1), space O(1) (amortized).
    void u64(std::uint64_t v) { raw(&v, sizeof v); }
    // Write a 64-bit signed integer.
    // Time O(1), space O(1) (amortized).
    void i64(std::int64_t v) { raw(&v, sizeof v); }
    // Write a 32-bit float.
    // Time O(1), space O(1) (amortized).
    void f32(float v) { raw(&v, sizeof v); }
    // Write a 64-bit float.
    // Time O(1), space O(1) (amortized).
    void f64(double v) { raw(&v, sizeof v); }
    // Write a boolean.
    // Time O(1), space O(1) (amortized).
    void boolean(bool v) { u8(v ? 1 : 0); }

    /// Unsigned LEB128: seven bits a byte, low first, the top bit saying
    /// another follows. One byte under 128, two under 16384, five at most.
    /// For counts and id gaps that are nearly always small.
    /// Write a variable-length unsigned integer.
    /// Time O(1), space O(1) (amortized).
    void varU32(std::uint32_t v) {
        while (v >= 0x80) {
            u8(static_cast<std::uint8_t>(v | 0x80));
            v >>= 7;
        }
        u8(static_cast<std::uint8_t>(v));
    }

    /// Length-prefixed UTF-8, capped at 64KB.
    /// Write a length-prefixed string.
    /// Time O(bytes), space O(bytes) (amortized).
    void str(const std::string& v) {
        const std::uint16_t n = static_cast<std::uint16_t>(v.size() > 0xFFFF ? 0xFFFF : v.size());
        u16(n);
        raw(v.data(), n);
    }

    /// Length-prefixed bytes with no 64KB cap: for the link between two
    /// servers of a sharded game, never for a client.
    /// Write a length-prefixed byte sequence.
    /// Time O(bytes), space O(bytes) (amortized).
    void blob(const std::string& v) {
        u32(static_cast<std::uint32_t>(v.size()));
        raw(v.data(), v.size());
    }

    /// World position, as the simulation keeps it: a double per axis. An f32
    /// would do for a drawn map, but an endless realm reaches about +-2.7e11
    /// units (shared/game/generated_map.h), where an f32 is thousands of units
    /// coarse.
    /// Write a position.
    /// Time O(1), space O(1) (amortized).
    void position(Vec2 p) {
        f64(p.x);
        f64(p.y);
    }

    /// Angle quantised to 1/65536 of a turn (~0.005 degrees).
    /// Write an angle.
    /// Time O(1), space O(1) (amortized).
    void angle(double radians) {
        const double turns = wrapAngle(radians) / kTau + 0.5; // -> [0, 1)
        u16(static_cast<std::uint16_t>(clamp(turns, 0.0, 0.99998474) * 65536.0));
    }

    /// A 0..1 ratio in one byte, for health bars, cooldown fills and alphas
    /// where the reader only turns it back into a fraction of a pixel.
    /// Write a fraction encoded in one byte.
    /// Time O(1), space O(1) (amortized).
    void unitByte(double v) { u8(static_cast<std::uint8_t>(clamp(v, 0.0, 1.0) * 255.0 + 0.5)); }

    /// A 0..1 ratio in two bytes, for a fill a byte's 1/255 steps would
    /// visibly stair-step. Health is NOT one of these: a mob's pool spans nine
    /// orders of magnitude across the tier ladder, and at the top even
    /// 1/65535 of it is a hit the bar would swallow. See FieldHealth.
    /// Write a fraction encoded in two bytes.
    /// Time O(1), space O(1) (amortized).
    void unitShort(double v) { u16(static_cast<std::uint16_t>(clamp(v, 0.0, 1.0) * 65535.0 + 0.5)); }

    // Write a block of bytes.
    // Time O(bytes), space O(bytes) (amortized).
    void raw(const void* data, std::size_t n) {
        if (n == 0) return;
        const std::size_t at = bytes_.size();
        bytes_.resize(at + n);
        std::memcpy(bytes_.data() + at, data, n);
    }

    /// Reserves a u16 for patchU16 to fill in later, so a snapshot can stream
    /// entities straight out without first gathering them to learn the count.
    /// Leave room for a 16-bit count.
    /// Time O(1), space O(1) (amortized).
    std::size_t reserveU16() {
        const std::size_t at = bytes_.size();
        u16(0);
        return at;
    }

    // Fill in a reserved 16-bit value.
    // Time O(1), space O(1).
    void patchU16(std::size_t at, std::uint16_t v) { std::memcpy(bytes_.data() + at, &v, sizeof v); }

    // Get the bytes written so far.
    // Time O(1), space O(1).
    const std::byte* data() const { return bytes_.data(); }
    // Count the bytes written so far.
    // Time O(1), space O(1).
    std::size_t size() const { return bytes_.size(); }
    // Check whether the output buffer is empty.
    // Time O(1), space O(1).
    bool empty() const { return bytes_.empty(); }
    // Reset the output buffer.
    // Time O(bytes), space O(1).
    void clear() { bytes_.clear(); }
    // Access the output buffer.
    // Time O(1), space O(1).
    std::vector<std::byte>& buffer() { return bytes_; }
    // Access the output buffer.
    // Time O(1), space O(1).
    const std::vector<std::byte>& buffer() const { return bytes_; }

  private:
    std::vector<std::byte> bytes_;
};

class ByteReader {
  public:
    // Set up the packet reader.
    // Time O(1), space O(1).
    ByteReader(const std::byte* data, std::size_t size) : data_(data), size_(size) {}
    // Set up the packet reader.
    // Time O(1), space O(1).
    explicit ByteReader(const std::vector<std::byte>& bytes)
        : data_(bytes.data()), size_(bytes.size()) {}

    // Read an 8-bit unsigned integer.
    // Time O(1), space O(1).
    std::uint8_t u8() {
        if (!want(1)) return 0;
        return static_cast<std::uint8_t>(data_[pos_++]);
    }
    // Read an 8-bit signed integer.
    // Time O(1), space O(1).
    std::int8_t i8() { return static_cast<std::int8_t>(u8()); }
    // Read a 16-bit unsigned integer.
    // Time O(1), space O(1).
    std::uint16_t u16() { return read<std::uint16_t>(); }
    // Read a 16-bit signed integer.
    // Time O(1), space O(1).
    std::int16_t i16() { return read<std::int16_t>(); }
    // Read a 32-bit unsigned integer.
    // Time O(1), space O(1).
    std::uint32_t u32() { return read<std::uint32_t>(); }
    // Read a 32-bit signed integer.
    // Time O(1), space O(1).
    std::int32_t i32() { return read<std::int32_t>(); }
    // Read a 64-bit unsigned integer.
    // Time O(1), space O(1).
    std::uint64_t u64() { return read<std::uint64_t>(); }
    // Read a 64-bit signed integer.
    // Time O(1), space O(1).
    std::int64_t i64() { return read<std::int64_t>(); }
    // Read a 32-bit float.
    // Time O(1), space O(1).
    float f32() { return read<float>(); }
    // Read a 64-bit float.
    // Time O(1), space O(1).
    double f64() { return read<double>(); }
    // Read a boolean.
    // Time O(1), space O(1).
    bool boolean() { return u8() != 0; }

    /// Reads what varU32 wrote. A sixth byte, or a fifth carrying more than
    /// the four bits a u32 has left, fails the reader like a short frame.
    /// Read a variable-length unsigned integer.
    /// Time O(1), space O(1).
    std::uint32_t varU32() {
        std::uint32_t v = 0;
        for (int shift = 0; shift < 35; shift += 7) {
            const std::uint8_t b = u8();
            if (shift == 28 && b > 0x0F) {
                failed_ = true;
                return 0;
            }
            v |= static_cast<std::uint32_t>(b & 0x7F) << shift;
            if ((b & 0x80) == 0) return v;
        }
        failed_ = true;
        return 0;
    }

    // Read a length-prefixed string.
    // Time O(bytes), space O(bytes).
    std::string str() {
        const std::uint16_t n = u16();
        if (!want(n)) return {};
        std::string out(reinterpret_cast<const char*>(data_ + pos_), n);
        pos_ += n;
        return out;
    }

    // Read a length-prefixed byte sequence.
    // Time O(bytes), space O(bytes).
    std::string blob() {
        const std::uint32_t n = u32();
        if (!want(n)) return {};
        std::string out(reinterpret_cast<const char*>(data_ + pos_), n);
        pos_ += n;
        return out;
    }

    /// Borrow the next n bytes for the lifetime of the input frame.
    const std::byte* take(std::size_t n) {
        if (n > remaining()) {
            failed_ = true;
            return nullptr;
        }
        const auto* data = rest();
        pos_ += n;
        return data;
    }

    // Read a position.
    // Time O(1), space O(1).
    Vec2 position() {
        const double x = f64();
        const double y = f64();
        return {x, y};
    }

    // Read an angle.
    // Time O(1), space O(1).
    double angle() { return (static_cast<double>(u16()) / 65536.0 - 0.5) * kTau; }
    // Read a fraction encoded in one byte.
    // Time O(1), space O(1).
    double unitByte() { return static_cast<double>(u8()) / 255.0; }
    // Read a fraction encoded in two bytes.
    // Time O(1), space O(1).
    double unitShort() { return static_cast<double>(u16()) / 65535.0; }

    /// What is left unread, as bytes: a frame passed on rather than decoded.
    /// Access the remaining packet data.
    /// Time O(1), space O(1).
    const std::byte* rest() const { return data_ + pos_; }
    /// The whole frame, whatever has been read of it.
    /// Get the start of the packet.
    /// Time O(1), space O(1).
    const std::byte* begin() const { return data_; }
    // Get the size of the byte reader.
    // Time O(1), space O(1).
    std::size_t size() const { return size_; }

    // Count the unread bytes.
    // Time O(1), space O(1).
    std::size_t remaining() const { return failed_ ? 0 : size_ - pos_; }

    /// False once any read has run past the end. A truncated or hostile frame
    /// yields a message full of zeroes that the caller discards, rather than a
    /// half-applied one.
    /// Check whether all reads succeeded.
    /// Time O(1), space O(1).
    bool ok() const { return !failed_; }

  private:
    // Check that enough bytes remain.
    // Time O(1), space O(1).
    bool want(std::size_t n) {
        if (failed_ || pos_ + n > size_) {
            failed_ = true;
            return false;
        }
        return true;
    }

    // Copy bytes from the packet.
    // Time O(1), space O(1).
    template <class T>
    T read() {
        static_assert(std::is_trivially_copyable_v<T>);
        if (!want(sizeof(T))) return T{};
        T v;
        std::memcpy(&v, data_ + pos_, sizeof(T));
        pos_ += sizeof(T);
        return v;
    }

    const std::byte* data_;
    std::size_t size_;
    std::size_t pos_ = 0;
    bool failed_ = false;
};

} // namespace flix
