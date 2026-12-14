// SPDX-License-Identifier: Apache-2.0
// GPU-free auto-exposure math (docs/rendering.md §11): the trimmed histogram mean on synthetic
// bins and the asymmetric exponential adaptation. White-box: includes engine/renderer/src.

#include "exposure.hpp"

#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>

namespace kagami::test {
namespace {

using renderer::detail::adaptEv;
using renderer::detail::histogramEv;

constexpr double kBinEv =
    (gpu::kExposureMaxEv - gpu::kExposureMinEv) / static_cast<double>(gpu::kExposureBins);

[[nodiscard]] double binCenter(std::size_t bin) {
    return gpu::kExposureMinEv + ((static_cast<double>(bin) + 0.5) * kBinEv);
}

} // namespace

TEST_CASE("Auto-exposure: an empty histogram has no target; a single bin is its center") {
    std::array<std::uint32_t, gpu::kExposureBins> bins{};
    CHECK_FALSE(histogramEv(bins).has_value());
    bins[70] = 1000;
    REQUIRE(histogramEv(bins).has_value());
    CHECK(histogramEv(bins).value_or(0.0) == doctest::Approx(binCenter(70)));
}

TEST_CASE("Auto-exposure: the mean ignores the darkest 50 % and the brightest 2 %") {
    std::array<std::uint32_t, gpu::kExposureBins> bins{};
    bins[0] = 500;  // Black: entirely below the 50 % cut.
    bins[40] = 200; // Kept.
    bins[60] = 280; // Kept.
    bins[127] = 20; // Specular highlights: entirely above the 98 % cut.
    const double expected = ((200.0 * binCenter(40)) + (280.0 * binCenter(60))) / 480.0;
    CHECK(histogramEv(bins).value_or(0.0) == doctest::Approx(expected));

    // A bin straddling a cut contributes only its share inside [50 %, 98 %].
    bins = {};
    bins[10] = 400;
    bins[20] = 200; // 100 below the 50 % cut, 100 above it.
    bins[30] = 400; // 380 below the 98 % cut, 20 above it.
    const double straddled = ((100.0 * binCenter(20)) + (380.0 * binCenter(30))) / 480.0;
    CHECK(histogramEv(bins).value_or(0.0) == doctest::Approx(straddled));
}

TEST_CASE("Auto-exposure: adaptation brightens with 0.3 s and darkens with 1.0 s") {
    // Brightening the image lowers EV100: one time constant closes 1 - 1/e of the gap.
    CHECK(adaptEv(10.0, 6.0, 0.3) == doctest::Approx(6.0 + (4.0 / std::numbers::e)));
    CHECK(adaptEv(6.0, 10.0, 1.0) == doctest::Approx(10.0 - (4.0 / std::numbers::e)));
    CHECK(adaptEv(6.0, 10.0, 0.0) == doctest::Approx(6.0));
    // Within 0.25 EV of a 4 EV step after 3 time constants (4 / e^3 = 0.2).
    double ev = 6.0;
    for (int frame = 0; frame < 180; ++frame) {
        ev = adaptEv(ev, 10.0, 1.0 / 60.0);
    }
    CHECK(std::abs(ev - 10.0) <= 0.25);
}

} // namespace kagami::test
