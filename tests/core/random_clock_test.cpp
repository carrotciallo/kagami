// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/clock.hpp>
#include <kagami/core/random.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cstdint>

TEST_CASE("Pcg32 reproduces the reference pcg32-demo sequence") {
    // pcg-c-basic pcg32-demo, seed 42, stream 54, first round.
    kagami::Pcg32 rng(42U, 54U);
    constexpr std::array<std::uint32_t, 6> kExpected{0xa15c02b7, 0x7b47f409, 0xba1d3330,
                                                     0x83d2f293, 0xbfa4784b, 0xcbed606e};
    for (const std::uint32_t expected : kExpected) {
        CHECK(rng.nextU32() == expected);
    }
}

TEST_CASE("Pcg32 ranges stay in bounds") {
    kagami::Pcg32 rng(7U, 1U);
    std::array<std::uint32_t, 6> histogram{};
    for (int i = 0; i < 60'000; ++i) {
        const std::uint32_t value = rng.nextBounded(6);
        REQUIRE(value < 6);
        ++histogram.at(value);
        const float f = rng.nextFloat01();
        REQUIRE(f >= 0.0F);
        REQUIRE(f < 1.0F);
        const double d = rng.nextDouble01();
        REQUIRE(d >= 0.0);
        REQUIRE(d < 1.0);
    }
    for (const std::uint32_t count : histogram) {
        CHECK(count > 9'000);
        CHECK(count < 11'000);
    }
}

TEST_CASE("Pcg32 streams are independent and seeding is pure") {
    kagami::Pcg32 a(1U, 1U);
    kagami::Pcg32 b(1U, 2U);
    kagami::Pcg32 c(1U, 1U);
    CHECK(a.nextU32() != b.nextU32());
    c.nextU32();
    CHECK(a == c);
}

TEST_CASE("FixedStepClock issues exactly 60 ticks per second without drift") {
    kagami::FixedStepClock clock(60, 1000);
    // One second delivered in uneven frame times.
    constexpr std::array<std::uint64_t, 7> kFrames{
        16'000'000, 17'500'000, 1'000'000, 300'000'000, 165'500'000, 250'000'000, 250'000'000};
    std::uint64_t ticks = 0;
    for (const std::uint64_t frame : kFrames) {
        ticks += clock.advance(frame);
    }
    CHECK(ticks == 60);
    CHECK(clock.tickIndex() == 60);
    CHECK(clock.interpolationAlpha() == 0.0);

    for (int second = 0; second < 3600; ++second) {
        clock.advance(1'000'000'000);
    }
    CHECK(clock.tickIndex() == 60 + (3600 * 60));
}

TEST_CASE("FixedStepClock bounds catch-up after a stall") {
    kagami::FixedStepClock clock(120, 4);
    CHECK(clock.advance(1'000'000'000) == 4);
    CHECK(clock.droppedTicks() == 116);
    CHECK(clock.advance(8'333'333) == 0); // just under one 120 Hz tick
    CHECK(clock.interpolationAlpha() > 0.99);
    CHECK(clock.advance(1) == 1);
}

TEST_CASE("FixedStepClock saturates instead of overflowing on huge elapsed times") {
    kagami::FixedStepClock clock(1'000'000, 8);
    // elapsed * rate would wrap a 64-bit accumulator; whole seconds are split off first.
    CHECK(clock.advance(UINT64_MAX / 2) == 8);
    CHECK(clock.tickIndex() == 8);
    CHECK(clock.droppedTicks() > 1'000'000'000'000ULL);
    CHECK(clock.interpolationAlpha() < 1.0);
}
