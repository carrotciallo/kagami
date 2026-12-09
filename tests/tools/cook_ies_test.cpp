// SPDX-License-Identifier: Apache-2.0
// IES cooking (docs/rendering.md §3.5): LM-63 parsing, the five horizontal-symmetry modes,
// resampling, the solid-angle integral and rejection of malformed files.
#include "cook_ies.hpp"
#include "ies_text.hpp"

#include <kagami/runtime/cooked.hpp>
#include <kagami/runtime/cooked_assets.hpp>

#include <doctest/doctest.h>

#include <cmath>
#include <cstdint>
#include <format>
#include <functional>
#include <numbers>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace kagami;
using runtime::cooked::kLightProfileHeight;
using runtime::cooked::kLightProfileWidth;
using test::Candela;
using test::iesFile;
using test::range;

constexpr double kDegree = std::numbers::pi / 180.0;

[[nodiscard]] float fromHalf(std::uint16_t half) {
    const std::uint32_t bits = half;
    const std::uint32_t exponent = (bits >> 10U) & 0x1FU;
    const std::uint32_t mantissa = bits & 0x3FFU;
    if (exponent == 0) {
        return std::ldexp(static_cast<float>(mantissa), -24);
    }
    return std::ldexp(static_cast<float>(mantissa | 0x400U), static_cast<int>(exponent) - 25);
}

[[nodiscard]] float texel(const runtime::CookedLightProfile& profile, std::uint32_t column,
                          std::uint32_t row) {
    const std::size_t i = 2 * ((std::size_t{row} * kLightProfileWidth) + column);
    return fromHalf(
        static_cast<std::uint16_t>(std::to_integer<std::uint32_t>(profile.texels[i]) |
                                   (std::to_integer<std::uint32_t>(profile.texels[i + 1]) << 8U)));
}

[[nodiscard]] Result<runtime::CookedLightProfile> cook(std::string_view text) {
    return cooker::cookIes(std::as_bytes(std::span(text.data(), text.size())));
}

/// Largest texel error relative to the peak against `candela` / `peak`.
[[nodiscard]] double maxError(const runtime::CookedLightProfile& profile, const Candela& candela,
                              double peak) {
    double worst = 0.0;
    for (std::uint32_t row = 0; row < kLightProfileHeight; ++row) {
        for (std::uint32_t column = 0; column < kLightProfileWidth; ++column) {
            const double theta = (row + 0.5) * 180.0 / kLightProfileHeight;
            const double phi = (column + 0.5) * 360.0 / kLightProfileWidth;
            worst = std::max(worst,
                             std::abs(texel(profile, column, row) - (candela(theta, phi) / peak)));
        }
    }
    return worst;
}

} // namespace

TEST_CASE("IES cooking resamples every horizontal-symmetry mode") {
    const std::vector<double> vertical = range(0.0, 180.0, 2.5);
    const auto lobe = [](double theta) {
        return 200.0 + (800.0 * std::pow(std::cos(theta * kDegree / 2.0), 2.0));
    };
    struct Mode {
        const char* name;
        std::vector<double> horizontal;
        Candela candela; ///< Has the mode's symmetry.
    };
    const std::vector<Mode> modes = {
        {"rotational", {0.0}, [&](double t, double) { return lobe(t); }},
        {"quadrant 0-90", range(0.0, 90.0, 5.0),
         [&](double t, double p) { return lobe(t) * (1.5 + (0.5 * std::cos(2.0 * p * kDegree))); }},
        {"bilateral 0-180", range(0.0, 180.0, 5.0),
         [&](double t, double p) { return lobe(t) * (1.5 + (0.5 * std::cos(p * kDegree))); }},
        {"lateral 90-270", range(90.0, 270.0, 5.0),
         [&](double t, double p) { return lobe(t) * (1.5 + (0.5 * std::sin(p * kDegree))); }},
        {"full 0-360", range(0.0, 360.0, 5.0),
         [&](double t, double p) {
             return lobe(t) * (1.5 + (0.3 * std::cos(p * kDegree)) + (0.2 * std::sin(p * kDegree)));
         }},
    };
    for (const Mode& mode : modes) {
        CAPTURE(mode.name);
        auto profile = cook(iesFile(vertical, mode.horizontal, mode.candela, 2.0));
        REQUIRE(profile.has_value());
        double peak = 0.0;
        for (const double h : mode.horizontal) {
            for (const double v : vertical) {
                peak = std::max(peak, mode.candela(v, h));
            }
        }
        CHECK(profile->peakCandela == doctest::Approx(peak).epsilon(1e-5));
        // Linear interpolation of the 2.5 x 5 degree source grid plus binary16 rounding.
        CHECK(maxError(*profile, mode.candela, peak) < 2e-3);
        double integral = 0.0; // Midpoint rule on a fine grid.
        constexpr int kSteps = 720;
        for (int i = 0; i < kSteps; ++i) {
            const double theta = (i + 0.5) * 180.0 / kSteps;
            for (int j = 0; j < kSteps; ++j) {
                const double phi = (j + 0.5) * 360.0 / kSteps;
                integral += mode.candela(theta, phi) * std::sin(theta * kDegree);
            }
        }
        integral *= (std::numbers::pi / kSteps) * (2.0 * std::numbers::pi / kSteps) / peak;
        CHECK(profile->solidAngle == doctest::Approx(integral).epsilon(5e-3));
    }
}

TEST_CASE("IES cooking leaves angles outside the vertical table dark") {
    const auto down = [](double theta, double) { return 1000.0 * std::cos(theta * kDegree); };
    auto profile = cook(iesFile(range(0.0, 90.0, 5.0), {0.0}, down));
    REQUIRE(profile.has_value());
    CHECK(texel(*profile, 0, 0) ==
          doctest::Approx(std::cos(0.5 * 180.0 / 128.0 * kDegree)).epsilon(2e-3));
    CHECK(texel(*profile, 7, kLightProfileHeight / 2) == 0.0F);
    CHECK(texel(*profile, 63, kLightProfileHeight - 1) == 0.0F);
    CHECK(profile->solidAngle == doctest::Approx(std::numbers::pi).epsilon(5e-3));
}

TEST_CASE("IES cooking rejects malformed files") {
    const auto flat = [](double, double) { return 100.0; };
    const std::string valid = iesFile({0.0, 45.0, 90.0}, {0.0, 90.0}, flat);
    REQUIRE(cook(valid).has_value());
    const auto replace = [&](std::string_view from, std::string_view to) {
        std::string text = valid;
        const auto at = text.find(from);
        REQUIRE(at != std::string::npos);
        text.replace(at, from.size(), to);
        return text;
    };
    struct Case {
        const char* name;
        std::string text;
        ErrorCode code;
    };
    const std::vector<Case> cases = {
        {"truncated", valid.substr(0, valid.size() - 30), ErrorCode::InvalidArgument},
        {"trailing values", valid + "5\n", ErrorCode::InvalidArgument},
        {"negative candela", replace("100.000000 ", "-1 "), ErrorCode::InvalidArgument},
        {"non-monotonic vertical", replace("0 45 90", "0 60 45"), ErrorCode::InvalidArgument},
        {"non-monotonic horizontal", replace("\n0 90 \n", "\n90 0 \n"), ErrorCode::InvalidArgument},
        {"bad vertical range", replace("0 45 90", "10 45 90"), ErrorCode::InvalidArgument},
        {"bad horizontal range", replace("\n0 90 \n", "\n0 120 \n"), ErrorCode::InvalidArgument},
        {"malformed number", replace("0 45 90", "0 4x5 90"), ErrorCode::InvalidArgument},
        {"missing TILT", replace("TILT=NONE", "NOTILT"), ErrorCode::InvalidArgument},
        {"tilt data", replace("TILT=NONE", "TILT=INCLUDE"), ErrorCode::Unsupported},
        {"type B photometry", replace(" 1 2 0 0 0", " 2 2 0 0 0"), ErrorCode::Unsupported},
        {"zero multiplier", replace("1 -1 1 3", "1 -1 0 3"), ErrorCode::InvalidArgument},
        {"all dark", iesFile({0.0, 90.0}, {0.0}, [](double, double) { return 0.0; }),
         ErrorCode::InvalidArgument},
    };
    for (const Case& c : cases) {
        CAPTURE(c.name);
        const auto result = cook(c.text);
        REQUIRE_FALSE(result.has_value());
        CHECK((result.error().code == c.code));
    }
}

TEST_CASE(".kies files round-trip and reject corruption") {
    auto profile = cook(iesFile({0.0, 90.0, 180.0}, {0.0}, [](double, double) { return 50.0; }));
    REQUIRE(profile.has_value());
    const std::vector<std::byte> bytes = runtime::writeCookedLightProfile(*profile);
    auto read = runtime::readCookedLightProfile(bytes);
    REQUIRE(read.has_value());
    CHECK(read->peakCandela == profile->peakCandela);
    CHECK(read->solidAngle == doctest::Approx(4.0 * std::numbers::pi).epsilon(1e-4));
    CHECK(read->texels == profile->texels);
    CHECK_FALSE(runtime::readCookedLightProfile(std::span(bytes).first(bytes.size() - 2)));
    std::vector<std::byte> longer = bytes;
    longer.push_back(std::byte{0});
    CHECK_FALSE(runtime::readCookedLightProfile(longer));
}
