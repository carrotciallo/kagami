// SPDX-License-Identifier: Apache-2.0
#pragma once

// Little-endian byte streams for cooked formats and canonical state serialization. Generated
// serializers (tools/schemac) call these field by field. The reader is sticky: an overrun
// returns zeros from then on and ok() turns false, so callers check once at the end.

#include <kagami/core/guid.hpp>
#include <kagami/core/hash.hpp>
#include <kagami/core/math.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace kagami {

static_assert(std::endian::native == std::endian::little, "cooked formats assume little-endian");

class BinaryWriter {
public:
    void u8(std::uint8_t value) { raw(value); }
    void u32(std::uint32_t value) { raw(value); }
    void u64(std::uint64_t value) { raw(value); }
    void i32(std::int32_t value) { raw(value); }
    void f32(float value) { raw(value); }
    void f64(double value) { raw(value); }
    void bytes(std::span<const std::byte> data) { append(data); }
    /// Length-prefixed (u32) UTF-8 text.
    void string(std::string_view text) {
        u32(static_cast<std::uint32_t>(text.size()));
        bytes(std::as_bytes(std::span(text.data(), text.size())));
    }
    void guid(const Guid& value) {
        u64(value.high);
        u64(value.low);
    }
    void hash128(const Hash128& value) {
        u64(value.high);
        u64(value.low);
    }
    void vec3(const Vec3& value) {
        f32(value.x);
        f32(value.y);
        f32(value.z);
    }
    void vec3d(const Vec3d& value) {
        f64(value.x);
        f64(value.y);
        f64(value.z);
    }

    /// Discard the current stream while retaining capacity for the next one.
    void clear() noexcept { bytes_.clear(); }

    [[nodiscard]] std::span<const std::byte> view() const noexcept { return bytes_; }
    [[nodiscard]] std::size_t size() const noexcept { return bytes_.size(); }
    [[nodiscard]] std::vector<std::byte> take() noexcept { return std::move(bytes_); }

private:
    template <typename T>
    void raw(T value) {
        append(std::bit_cast<std::array<std::byte, sizeof(T)>>(value));
    }
    // Grow explicitly, then insert within capacity: GCC 14 at -O3 reports false
    // -Wstringop-overflow / -Warray-bounds on the inlined growth paths of both
    // vector::insert and vector::resize, depending on the caller.
    void append(std::span<const std::byte> data) {
        if (bytes_.capacity() - bytes_.size() < data.size()) {
            bytes_.reserve(std::max(2 * bytes_.capacity(), bytes_.size() + data.size()));
        }
        bytes_.insert(bytes_.end(), data.begin(), data.end());
    }

    std::vector<std::byte> bytes_;
};

class BinaryReader {
public:
    explicit BinaryReader(std::span<const std::byte> data) noexcept : data_(data) {}

    std::uint8_t u8() noexcept { return raw<std::uint8_t>(); }
    std::uint32_t u32() noexcept { return raw<std::uint32_t>(); }
    std::uint64_t u64() noexcept { return raw<std::uint64_t>(); }
    std::int32_t i32() noexcept { return raw<std::int32_t>(); }
    float f32() noexcept { return raw<float>(); }
    double f64() noexcept { return raw<double>(); }
    /// Next `count` bytes, or an empty span (and failure) on overrun.
    std::span<const std::byte> bytes(std::size_t count) noexcept {
        if (!take(count)) {
            return {};
        }
        return data_.subspan(offset_ - count, count);
    }
    std::string_view string() noexcept {
        const std::span<const std::byte> text = bytes(u32());
        return {reinterpret_cast<const char*>(text.data()), text.size()}; // NOLINT: UTF-8 bytes
    }
    Guid guid() noexcept {
        const std::uint64_t high = u64();
        const std::uint64_t low = u64();
        return ok_ ? Guid{.high = high, .low = low} : Guid{};
    }
    Hash128 hash128() noexcept {
        const std::uint64_t high = u64();
        const std::uint64_t low = u64();
        return ok_ ? Hash128{.high = high, .low = low} : Hash128{};
    }
    Vec3 vec3() noexcept {
        const float x = f32();
        const float y = f32();
        const float z = f32();
        return ok_ ? Vec3{.x = x, .y = y, .z = z} : Vec3{};
    }
    Vec3d vec3d() noexcept {
        const double x = f64();
        const double y = f64();
        const double z = f64();
        return ok_ ? Vec3d{.x = x, .y = y, .z = z} : Vec3d{};
    }

    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] std::size_t remaining() const noexcept { return data_.size() - offset_; }
    /// Marks the stream invalid (semantic checks by the caller).
    void fail() noexcept { ok_ = false; }

private:
    bool take(std::size_t count) noexcept {
        if (!ok_ || count > data_.size() - offset_) {
            ok_ = false;
            return false;
        }
        offset_ += count;
        return true;
    }

    template <typename T>
    T raw() noexcept {
        std::array<std::byte, sizeof(T)> bytes{};
        if (take(sizeof(T))) {
            std::ranges::copy(data_.subspan(offset_ - sizeof(T), sizeof(T)), bytes.begin());
        }
        return std::bit_cast<T>(bytes);
    }

    std::span<const std::byte> data_;
    std::size_t offset_ = 0;
    bool ok_ = true;
};

} // namespace kagami
