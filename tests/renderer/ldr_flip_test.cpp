// SPDX-License-Identifier: Apache-2.0
#include "ldr_flip.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

namespace flip = kagami::test::ldr_flip;

TEST_CASE("LDR-FLIP identical patterned RGB8 images have exactly zero error") {
    std::vector<std::uint8_t> pixels(std::size_t{13} * 11 * 3);
    for (std::size_t i = 0; i < pixels.size(); ++i) {
        pixels[i] = static_cast<std::uint8_t>((i * 37) % 256);
    }
    const flip::Image image{13, 11, std::span<const std::uint8_t>(pixels)};
    const auto comparison = flip::compare(image, image);
    REQUIRE(comparison.has_value());
    CHECK(comparison->mean == 0.0);
    CHECK(comparison->p95 == 0.0F);
    CHECK(std::ranges::all_of(comparison->error, [](float error) { return error == 0.0F; }));
}

TEST_CASE("LDR-FLIP uniform colors agree with hand-derived HyAB and redistribution") {
    const std::array<std::uint8_t, 3> black{0, 0, 0};
    const std::array<std::uint8_t, 3> white{255, 255, 255};
    const auto comparison = flip::compare({1, 1, std::span(black)}, {1, 1, std::span(white)});
    REQUIRE(comparison.has_value());
    // Uniform fields survive the normalized CSFs and have zero derivatives. CIE D65 green
    // and blue give Hunt-Lab (87.734722,-75.612167,72.977146) and
    // (32.297011,25.575202,-34.835608), so cmax=41.2754870535 after power 0.7.
    // Black/white HyAB=100: eq. 9 gives 0, eq. 10 reduces to the upper branch of section 4.1.3's
    // redistribution: .95+.05*(100^.7-.4*cmax)/(.6*cmax)=.9673805126.
    CHECK(comparison->mean == doctest::Approx(0.9673805126).epsilon(1.0e-6));
    CHECK(comparison->p95 == doctest::Approx(comparison->mean));
    const std::array<float, 3> green{0.0F, 1.0F, 0.0F};
    const std::array<float, 3> blue{0.0F, 0.0F, 1.0F};
    const auto maximum = flip::compare({1, 1, std::span(green), flip::Encoding::Linear},
                                       {1, 1, std::span(blue), flip::Encoding::Linear});
    REQUIRE(maximum.has_value());
    CHECK(maximum->mean == doctest::Approx(1.0).epsilon(1.0e-6));
}

TEST_CASE("LDR-FLIP sRGB bytes, sRGB floats and linear floats describe the same colors") {
    std::array<std::uint8_t, 9> bytes{0, 11, 12, 64, 128, 200, 255, 43, 1};
    std::array<float, 9> encoded{};
    std::array<float, 9> linear{};
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        const double value = static_cast<double>(bytes[i]) / 255.0;
        encoded[i] = static_cast<float>(value);
        linear[i] = static_cast<float>(value <= 0.04045 ? value / 12.92
                                                        : std::pow((value + 0.055) / 1.055, 2.4));
    }
    const flip::Image reference{3, 1, std::span<const std::uint8_t>(bytes)};
    for (const auto image :
         {flip::Image{3, 1, std::span<const float>(encoded)},
          flip::Image{3, 1, std::span<const float>(linear), flip::Encoding::Linear}}) {
        const auto comparison = flip::compare(reference, image);
        REQUIRE(comparison.has_value());
        CHECK(comparison->mean < 1.0e-5);
        CHECK(comparison->p95 < 1.0e-5F);
    }
}

TEST_CASE("LDR-FLIP matches independently evaluated two-dimensional paper equations") {
    // 7x5 linear RGB ramp, with a chromatic edit in its central 3x3 rectangle. Expected
    // values were evaluated in double precision directly from eqs. 4–10 with full 21x21
    // radial CSFs and 19x19 derivative kernels, normalized in 2D with replicated borders.
    // That calculation uses neither separable kernels nor this library. The asymmetric
    // pattern covers both axes, chromatic mixture weights, border extension and features.
    std::vector<float> reference;
    std::vector<float> candidate;
    for (int y = 0; y < 5; ++y) {
        for (int x = 0; x < 7; ++x) {
            const auto r = static_cast<float>(x) / 6.0F;
            const auto g = static_cast<float>(y) / 4.0F;
            const auto b = static_cast<float>((x + y) % 3) / 2.0F;
            reference.insert(reference.end(), {r, g, b});
            const bool edited = x >= 2 && x <= 4 && y >= 1 && y <= 3;
            candidate.insert(candidate.end(), {edited ? 1.0F - r : r, edited ? g * 0.8F : g, b});
        }
    }
    constexpr std::array<float, 35> kExpected{
        0.0571562694F, 0.1113593550F, 0.1418862065F, 0.1461567566F, 0.1342406426F, 0.1021303129F,
        0.0602125105F, 0.0864206315F, 0.1795270517F, 0.2498750127F, 0.2397631457F, 0.1827168494F,
        // NOLINTNEXTLINE(modernize-use-std-numbers): golden data, not 1/pi.
        0.1370499152F, 0.0741702637F, 0.1008095123F, 0.2187375325F, 0.3175568036F, 0.2891307157F,
        0.2056071045F, 0.1535472735F, 0.0736416231F, 0.0953777895F, 0.2087581736F, 0.2914408537F,
        0.2752957309F, 0.1886064945F, 0.1366428524F, 0.0750934229F, 0.0589923220F, 0.1279364952F,
        0.1800636289F, 0.1673943715F, 0.1168334241F, 0.0887805219F, 0.0588378735F};
    const flip::Image first{7, 5, std::span<const float>(reference), flip::Encoding::Linear};
    const flip::Image second{7, 5, std::span<const float>(candidate), flip::Encoding::Linear};
    const auto comparison = flip::compare(first, second);
    const auto reversed = flip::compare(second, first);
    REQUIRE(comparison.has_value());
    REQUIRE(reversed.has_value());
    REQUIRE(comparison->error.size() == kExpected.size());
    for (std::size_t i = 0; i < kExpected.size(); ++i) {
        CHECK(comparison->error[i] == doctest::Approx(kExpected[i]).epsilon(2.0e-5));
        CHECK(comparison->error[i] == reversed->error[i]);
    }
    CHECK(comparison->mean == doctest::Approx(0.1523356984).epsilon(2.0e-5));
    CHECK(comparison->p95 == doctest::Approx(0.2914408537).epsilon(2.0e-5));
}

TEST_CASE("LDR-FLIP rejects malformed dimensions and nonfinite or out-of-range floats") {
    const std::array<float, 3> valid{0.1F, 0.2F, 0.3F};
    const flip::Image image{1, 1, std::span(valid)};
    CHECK_FALSE(flip::compare({}, image).has_value());
    CHECK_FALSE(flip::compare(image, {2, 1, std::span(valid)}).has_value());
    CHECK_FALSE(flip::compare(image, {1, 1, std::span<const float>{}}).has_value());
    for (const float value :
         {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(),
          -std::numeric_limits<float>::infinity(), -0.1F, 1.1F}) {
        const std::array<float, 3> invalid{0.1F, value, 0.3F};
        CHECK_FALSE(flip::compare(image, {1, 1, std::span(invalid)}).has_value());
        CHECK_FALSE(flip::compare({1, 1, std::span(invalid)}, image).has_value());
    }
}
