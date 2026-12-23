// SPDX-License-Identifier: Apache-2.0
#pragma once

// Impulse responses from the energy that a room returns over time (docs/audio.md §7).

#include <kagami/audio/mixer.hpp>

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace kagami::audio {

/// For Mixer::setReverb().
struct ReverbResponse {
    std::vector<float> left;
    std::vector<float> right;
};

class ReverbShaper {
public:
    ReverbShaper();

    /// Noise, different per ear, whose energy follows `energies`: one entry per `binFrames`, not
    /// negative. Its bands carry the mean energy 1 altogether, however loud `energies` are. Ends
    /// where less than -60 dB are left; empty when there is no energy.
    [[nodiscard]] ReverbResponse shape(std::span<const std::array<float, kBands>> energies,
                                       std::uint32_t binFrames) const;

private:
    /// White noise of variance 1, limited to each band; per ear.
    std::array<std::array<std::vector<float>, kBands>, 2> noise_;
};

} // namespace kagami::audio
