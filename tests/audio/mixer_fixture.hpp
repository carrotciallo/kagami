// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/audio/mixer.hpp>
#include <kagami/platform/system.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace kagami::audio::test {

[[nodiscard]] inline Mixer makeMixer() {
    const auto hrtf = platform::readFile(KAGAMI_DEFAULT_HRTF);
    REQUIRE(hrtf.has_value());
    Result<Mixer> mixer = Mixer::create(*hrtf);
    REQUIRE_MESSAGE(mixer.has_value(), mixer.error().message);
    return std::move(*mixer);
}

[[nodiscard]] inline std::shared_ptr<const Sound> mono(std::vector<std::int16_t> samples) {
    const std::uint64_t frames = samples.size();
    return std::make_shared<const Sound>(Sound{.frames = frames, .data = std::move(samples)});
}

struct Stereo {
    std::vector<float> left;
    std::vector<float> right;
};

[[nodiscard]] inline Stereo render(Mixer& mixer, std::size_t frames) {
    std::vector<float> interleaved(frames * 2);
    mixer.render(interleaved);
    Stereo out{.left = std::vector<float>(frames), .right = std::vector<float>(frames)};
    for (std::size_t i = 0; i < frames; ++i) {
        out.left[i] = interleaved[2 * i];
        out.right[i] = interleaved[(2 * i) + 1];
    }
    return out;
}

[[nodiscard]] inline double rms(std::span<const float> samples) {
    double sum = 0.0;
    for (const float sample : samples) {
        sum += static_cast<double>(sample) * sample;
    }
    return std::sqrt(sum / static_cast<double>(samples.size()));
}

[[nodiscard]] inline float largestStep(std::span<const float> samples) {
    float largest = 0.0F;
    for (std::size_t i = 1; i < samples.size(); ++i) {
        largest = std::max(largest, std::abs(samples[i] - samples[i - 1]));
    }
    return largest;
}

} // namespace kagami::audio::test
