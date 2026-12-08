// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/guid.hpp>
#include <kagami/core/hash.hpp>

#include <array>
#include <cstddef>
#include <random>

namespace kagami {
namespace {

// Sets the RFC 9562 version nibble and the 10xx variant bits.
constexpr Guid withVersion(Guid guid, std::uint64_t version) noexcept {
    guid.high = (guid.high & ~std::uint64_t{0xF000}) | (version << 12U);
    guid.low = (guid.low & ~(std::uint64_t{0xC} << 60U)) | (std::uint64_t{0x8} << 60U);
    return guid;
}

constexpr std::optional<std::uint64_t> hexDigit(char c) noexcept {
    if (c >= '0' && c <= '9') {
        return static_cast<std::uint64_t>(c - '0');
    }
    if (c >= 'a' && c <= 'f') {
        return static_cast<std::uint64_t>(c - 'a' + 10);
    }
    if (c >= 'A' && c <= 'F') {
        return static_cast<std::uint64_t>(c - 'A' + 10);
    }
    return std::nullopt;
}

constexpr std::array<std::size_t, 4> kDashes{8, 13, 18, 23};

} // namespace

std::string toString(const Guid& guid) {
    constexpr std::string_view kDigits = "0123456789abcdef";
    std::string text;
    text.reserve(36);
    for (int nibble = 31; nibble >= 0; --nibble) {
        const std::uint64_t word = nibble >= 16 ? guid.high : guid.low;
        const auto shift = static_cast<unsigned>((nibble % 16) * 4);
        text.push_back(kDigits[(word >> shift) & 0xFU]);
        if (text.size() == 8 || text.size() == 13 || text.size() == 18 || text.size() == 23) {
            text.push_back('-');
        }
    }
    return text;
}

std::optional<Guid> parseGuid(std::string_view text) noexcept {
    if (text.size() != 36) {
        return std::nullopt;
    }
    Guid guid;
    std::size_t digits = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (i == kDashes[0] || i == kDashes[1] || i == kDashes[2] || i == kDashes[3]) {
            if (text[i] != '-') {
                return std::nullopt;
            }
            continue;
        }
        const std::optional<std::uint64_t> value = hexDigit(text[i]);
        if (!value) {
            return std::nullopt;
        }
        std::uint64_t& word = digits < 16 ? guid.high : guid.low;
        word = (word << 4U) | *value;
        ++digits;
    }
    return guid;
}

Guid deriveGuid(const Guid& parent, std::string_view path) noexcept {
    const Hash128 hash = hash128(path, parent.high ^ (parent.low * 0x9E3779B97F4A7C15ULL));
    return withVersion(Guid{.high = hash.high, .low = hash.low}, 8);
}

Guid randomGuid() {
    std::random_device device;
    const auto word = [&device] {
        return (std::uint64_t{device()} << 32U) | std::uint64_t{device()};
    };
    return withVersion(Guid{.high = word(), .low = word()}, 4);
}

} // namespace kagami
