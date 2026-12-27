// SPDX-License-Identifier: Apache-2.0
#pragma once

// Non-cryptographic content hashes (XXH3, xxHash v0.8.4). 64-bit hashes key ECS state checks;
// 128-bit hashes key cooked artifacts and derived GUIDs (docs/data_model.md). Values are stable
// across runs, platforms and compilers for the same input bytes.

#include <compare>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace kagami {

struct Hash128 {
    std::uint64_t high = 0;
    std::uint64_t low = 0;

    friend constexpr auto operator<=>(const Hash128&, const Hash128&) noexcept = default;
};

[[nodiscard]] std::uint64_t hash64(std::span<const std::byte> bytes,
                                   std::uint64_t seed = 0) noexcept;
[[nodiscard]] Hash128 hash128(std::span<const std::byte> bytes, std::uint64_t seed = 0) noexcept;
[[nodiscard]] Hash128 hash128(std::string_view text, std::uint64_t seed = 0) noexcept;

/// Hashes the concatenation of the parts without allocating a contiguous buffer.
[[nodiscard]] Hash128 hash128(std::span<const std::span<const std::byte>> parts,
                              std::uint64_t seed = 0) noexcept;

/// 32 lowercase hex digits, high word first.
[[nodiscard]] std::string toHex(const Hash128& hash);

} // namespace kagami
