// SPDX-License-Identifier: Apache-2.0
#pragma once

// Little-endian byte streams for cooked formats and canonical state serialization. Generated
// serializers (tools/schemac) call these field by field. The reader is sticky: an overrun
// returns zeros from then on and ok() turns false, so callers check once at the end.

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
    void bytes(std::span<const std::byte> data) {
        bytes_.insert(bytes_.end(), data.begin(), data.end());
    }
    /// Length-prefixed (u32) UTF-8 text.
    void string(std::string_view text) {
        u32(static_cast<std::uint32_t>(text.size()));
        bytes(std::as_bytes(std::span(text.data(), text.size())));
    }

    [[nodiscard]] std::span<const std::byte> view() const noexcept { return bytes_; }
    [[nodiscard]] std::size_t size() const noexcept { return bytes_.size(); }
    [[nodiscard]] std::vector<std::byte> take() noexcept { return std::move(bytes_); }
    /// Overwrites a u32 written earlier (sizes and offsets patched after the fact).
    void patchU32(std::size_t offset, std::uint32_t value) noexcept {
        const auto raw = std::bit_cast<std::array<std::byte, sizeof(value)>>(value);
        std::ranges::copy(raw, std::span(bytes_).subspan(offset, raw.size()).begin());
    }

private:
    template <typename T>
    void raw(T value) {
        const auto bytes = std::bit_cast<std::array<std::byte, sizeof(T)>>(value);
        bytes_.insert(bytes_.end(), bytes.begin(), bytes.end());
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

    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] std::size_t offset() const noexcept { return offset_; }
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
