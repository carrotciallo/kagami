// SPDX-License-Identifier: Apache-2.0
// Impulse responses made from energies over time (docs/audio.md §7).
#include <kagami/audio/reverb.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <span>
#include <vector>

namespace kagami::audio {
namespace {

using Energies = std::vector<std::array<float, kBands>>;

constexpr std::uint32_t kBinFrames = 480;

[[nodiscard]] double energy(std::span<const float> samples) {
    return std::transform_reduce(samples.begin(), samples.end(), 0.0, std::plus{},
                                 [](float s) { return static_cast<double>(s) * s; });
}

} // namespace

TEST_CASE("audio: a reverb response follows the energy over time at the loudness 1") {
    // Decays by 1/e in 10 bins.
    Energies energies(100);
    for (std::size_t i = 0; i < energies.size(); ++i) {
        energies[i].fill(37.0F * std::exp(-0.1F * static_cast<float>(i)));
    }
    const ReverbShaper shaper;
    const ReverbResponse response = shaper.shape(energies, kBinFrames);
    CHECK(response.left.size() == 101 * kBinFrames);
    for (const auto& ear : {response.left, response.right}) {
        // With the same energy in each band: the mean over all frequencies.
        CHECK(energy(ear) == doctest::Approx(1.0).epsilon(0.1));
        const std::span samples(ear);
        const double early = energy(samples.subspan(std::size_t{5} * kBinFrames, 4800));
        const double late = energy(samples.subspan(std::size_t{25} * kBinFrames, 4800));
        CHECK(std::log(early / late) == doctest::Approx(2.0).epsilon(0.1));
    }
    const double common = std::transform_reduce(response.left.begin(), response.left.end(),
                                                response.right.begin(), 0.0);
    CHECK(std::abs(common) < 0.1); // independent ears
}

TEST_CASE("audio: a reverb response ends with its energy, and there is none without") {
    const ReverbShaper shaper;
    Energies energies(150);
    CHECK(shaper.shape(energies, kBinFrames).left.empty());
    CHECK(shaper.shape({}, kBinFrames).left.empty());
    energies[3] = {0.0F, 1.0F, 0.0F};
    const ReverbResponse response = shaper.shape(energies, kBinFrames);
    CHECK(response.left.size() == 5 * kBinFrames);
    CHECK(response.left.front() == 0.0F);
    // Only the frequencies from 0.8 to 8 kHz of 24 kHz.
    CHECK(energy(response.left) == doctest::Approx(3.0 * 0.3).epsilon(0.25));
}

} // namespace kagami::audio
