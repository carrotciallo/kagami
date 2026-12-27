// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/hash.hpp>

#include <format>

// Inline every xxHash symbol into this unit so none leak into other modules.
#define XXH_INLINE_ALL
#include <xxhash.h>

namespace kagami {

std::uint64_t hash64(std::span<const std::byte> bytes, std::uint64_t seed) noexcept {
    return XXH3_64bits_withSeed(bytes.data(), bytes.size(), seed);
}

Hash128 hash128(std::span<const std::byte> bytes, std::uint64_t seed) noexcept {
    const XXH128_hash_t hash = XXH3_128bits_withSeed(bytes.data(), bytes.size(), seed);
    return Hash128{.high = hash.high64, .low = hash.low64};
}

Hash128 hash128(std::string_view text, std::uint64_t seed) noexcept {
    return hash128(std::as_bytes(std::span(text.data(), text.size())), seed);
}

Hash128 hash128(std::span<const std::span<const std::byte>> parts, std::uint64_t seed) noexcept {
    XXH3_state_t state{};
    XXH3_128bits_reset_withSeed(&state, seed);
    for (const auto part : parts) {
        XXH3_128bits_update(&state, part.data(), part.size());
    }
    const XXH128_hash_t hash = XXH3_128bits_digest(&state);
    return {.high = hash.high64, .low = hash.low64};
}

std::string toHex(const Hash128& hash) {
    return std::format("{:016x}{:016x}", hash.high, hash.low);
}

} // namespace kagami
