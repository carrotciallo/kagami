// SPDX-License-Identifier: Apache-2.0
#pragma once

// Deterministic pseudo-random numbers (Charter §4). Simulation code draws randomness only from
// these generators; their output depends solely on the seed, never on platform or time.
//
// Pcg32 implements PCG-XSH-RR 64/32 (M. E. O'Neill, "PCG: A Family of Simple Fast
// Space-Efficient Statistically Good Algorithms for Random Number Generation", 2014).

#include <cstdint>

namespace kagami {

/// SplitMix64 (Steele, Lea, Flood 2014): used to expand one seed into independent streams.
[[nodiscard]] constexpr std::uint64_t splitMix64(std::uint64_t& state) noexcept {
    state += 0x9E3779B97F4A7C15ULL;
    std::uint64_t z = state;
    z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31U);
}

class Pcg32 {
public:
    constexpr Pcg32() noexcept : Pcg32(0x853C49E6748FEA9BULL, 0xDA3E39CB94B95BDBULL) {}

    /// `stream` selects one of 2^63 independent sequences for the same seed.
    constexpr Pcg32(std::uint64_t seed, std::uint64_t stream) noexcept
        : increment_((stream << 1U) | 1U) {
        nextU32();
        state_ += seed;
        nextU32();
    }

    constexpr std::uint32_t nextU32() noexcept {
        const std::uint64_t old = state_;
        state_ = (old * kMultiplier) + increment_;
        const auto xorShifted = static_cast<std::uint32_t>(((old >> 18U) ^ old) >> 27U);
        const auto rotation = static_cast<std::uint32_t>(old >> 59U);
        return (xorShifted >> rotation) | (xorShifted << ((0U - rotation) & 31U));
    }

    /// Uniform integer in [0, bound) without modulo bias (Lemire's method). `bound` > 0.
    constexpr std::uint32_t nextBounded(std::uint32_t bound) noexcept {
        std::uint64_t product = std::uint64_t{nextU32()} * bound;
        auto low = static_cast<std::uint32_t>(product);
        if (low < bound) {
            const std::uint32_t threshold = (0U - bound) % bound;
            while (low < threshold) {
                product = std::uint64_t{nextU32()} * bound;
                low = static_cast<std::uint32_t>(product);
            }
        }
        return static_cast<std::uint32_t>(product >> 32U);
    }

    /// Uniform float in [0, 1) with 24 random mantissa bits.
    constexpr float nextFloat01() noexcept {
        return static_cast<float>(nextU32() >> 8U) * 0x1.0p-24F;
    }

    /// Uniform double in [0, 1) with 53 random mantissa bits.
    constexpr double nextDouble01() noexcept {
        const std::uint64_t high = nextU32() >> 5U;
        const std::uint64_t low = nextU32() >> 6U;
        return static_cast<double>((high << 26U) | low) * 0x1.0p-53;
    }

    [[nodiscard]] constexpr std::uint64_t state() const noexcept { return state_; }

    friend constexpr bool operator==(const Pcg32&, const Pcg32&) = default;

private:
    static constexpr std::uint64_t kMultiplier = 6364136223846793005ULL;

    std::uint64_t state_ = 0;
    std::uint64_t increment_ = 0;
};

} // namespace kagami
