// SPDX-License-Identifier: Apache-2.0
#pragma once

// Fixed-step simulation clock (Charter §6.2). Wall time only decides how many fixed ticks run
// per frame; simulation itself sees tick indices and the fixed tick duration, so results do
// not depend on frame timing. Accumulation is exact integer arithmetic: a 60 Hz clock runs
// exactly 60 ticks per 10^9 ns with no drift.

#include <kagami/core/assert.hpp>

#include <cstdint>
#include <limits>

namespace kagami {

class FixedStepClock {
public:
    static constexpr std::uint64_t kNanosecondsPerSecond = 1'000'000'000ULL;

    /// `maxTicksPerAdvance` bounds catch-up work after a stall; excess ticks are dropped and
    /// counted in droppedTicks().
    explicit constexpr FixedStepClock(std::uint32_t ticksPerSecond,
                                      std::uint32_t maxTicksPerAdvance = 8) noexcept
        : ticksPerSecond_(ticksPerSecond), maxTicksPerAdvance_(maxTicksPerAdvance) {
        KAGAMI_ASSERT(ticksPerSecond > 0, "FixedStepClock needs a positive tick rate");
    }

    /// Adds elapsed wall time and returns how many fixed ticks to simulate now.
    constexpr std::uint32_t advance(std::uint64_t elapsedNanoseconds) noexcept {
        // Accumulator unit: ns * ticksPerSecond. One tick = 10^9 units. Whole seconds are split
        // off first so the product cannot overflow: remainder * rate < 10^9 * 2^32 < 2^63.
        constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
        const std::uint64_t wholeSeconds = elapsedNanoseconds / kNanosecondsPerSecond;
        accumulator_ += (elapsedNanoseconds % kNanosecondsPerSecond) * ticksPerSecond_;
        std::uint64_t ticks = accumulator_ / kNanosecondsPerSecond;
        accumulator_ %= kNanosecondsPerSecond;
        const std::uint64_t wholeTicks =
            wholeSeconds > kMax / ticksPerSecond_ ? kMax : wholeSeconds * ticksPerSecond_;
        ticks = wholeTicks > kMax - ticks ? kMax : ticks + wholeTicks;
        if (ticks > maxTicksPerAdvance_) {
            droppedTicks_ += ticks - maxTicksPerAdvance_;
            ticks = maxTicksPerAdvance_;
        }
        tickIndex_ += ticks;
        return static_cast<std::uint32_t>(ticks);
    }

    /// Fraction of the next tick already elapsed, for render interpolation; in [0, 1).
    [[nodiscard]] constexpr double interpolationAlpha() const noexcept {
        return static_cast<double>(accumulator_) / static_cast<double>(kNanosecondsPerSecond);
    }

    [[nodiscard]] constexpr double tickSeconds() const noexcept {
        return 1.0 / static_cast<double>(ticksPerSecond_);
    }
    [[nodiscard]] constexpr std::uint32_t ticksPerSecond() const noexcept {
        return ticksPerSecond_;
    }
    /// Total ticks issued so far (the simulation tick counter).
    [[nodiscard]] constexpr std::uint64_t tickIndex() const noexcept { return tickIndex_; }
    [[nodiscard]] constexpr std::uint64_t droppedTicks() const noexcept { return droppedTicks_; }

private:
    std::uint64_t accumulator_ = 0;
    std::uint64_t tickIndex_ = 0;
    std::uint64_t droppedTicks_ = 0;
    std::uint32_t ticksPerSecond_;
    std::uint32_t maxTicksPerAdvance_;
};

} // namespace kagami
