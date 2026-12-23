// SPDX-License-Identifier: Apache-2.0
// Gate A-cost (docs/audio.md §9): CPU time of the mixer at full load, and of a new impulse
// response.
#include "mixer_fixture.hpp"

#include <kagami/audio/mixer.hpp>
#include <kagami/audio/reverb.hpp>
#include <kagami/core/random.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace kagami::audio {
namespace {

using Clock = std::chrono::steady_clock;

[[nodiscard]] double milliseconds(Clock::duration duration) {
    return std::chrono::duration<double, std::milli>(duration).count();
}

[[nodiscard]] double median(std::vector<double> values) {
    std::ranges::nth_element(values, values.begin() + (std::ssize(values) / 2));
    return values[values.size() / 2];
}

} // namespace

TEST_CASE("audio perf A-cost: 64 spatial voices with reverb") {
    Mixer mixer = test::makeMixer();
    Pcg32 random(1, 1);
    std::vector<std::int16_t> noise(kSampleRate);
    std::ranges::generate(
        noise, [&] { return static_cast<std::int16_t>(4000.0F * (random.nextFloat01() - 0.5F)); });
    const auto sound = test::mono(std::move(noise));
    std::vector<std::array<float, kBands>> energies(150);
    for (std::size_t i = 0; i < energies.size(); ++i) {
        energies[i].fill(std::exp(-0.03F * static_cast<float>(i)));
    }
    const ReverbShaper shaper;
    std::vector<double> making;
    std::vector<double> taking;
    std::vector<float> block(std::size_t{2} * kBlockFrames);
    for (int i = 0; i < 20; ++i) {
        const auto start = Clock::now();
        const ReverbResponse response = shaper.shape(energies, 480);
        const auto shaped = Clock::now();
        REQUIRE(mixer.setReverb(response.left, response.right));
        taking.push_back(milliseconds(Clock::now() - shaped));
        making.push_back(milliseconds(shaped - start));
        mixer.render(block);
    }
    const auto params = [](std::uint32_t voice, std::size_t step) {
        const float angle = (0.1F * static_cast<float>(voice)) + (0.01F * static_cast<float>(step));
        return VoiceParams{.gain = 0.1F,
                           .pitch = 1.1F,
                           .position = {4.0F * std::cos(angle), 0.5F, 4.0F * std::sin(angle)},
                           .bandGains = {0.9F, 0.5F, 0.2F},
                           .reverbSend = 0.3F};
    };
    std::vector<VoiceId> voices;
    for (std::uint32_t i = 0; i < kMaxVoices; ++i) {
        const auto voice = mixer.play(sound, {.loop = true}, params(i, 0));
        REQUIRE(voice.has_value());
        voices.push_back(*voice);
    }
    std::vector<double> blocks;
    for (std::size_t step = 0; step < 1000; ++step) {
        for (std::uint32_t i = 0; i < kMaxVoices; ++i) {
            mixer.set(voices[i], params(i, step));
        }
        const auto start = Clock::now();
        mixer.render(block);
        blocks.push_back(milliseconds(Clock::now() - start));
    }
    constexpr double kBlockMilliseconds = 1000.0 * kBlockFrames / kSampleRate;
    const double cost = median(blocks);
    MESSAGE("block: median ", cost, " ms (", 100.0 * cost / kBlockMilliseconds, " %), largest ",
            *std::ranges::max_element(blocks), " ms; response: ", median(making), " ms to make, ",
            median(taking), " ms to take");
#ifdef NDEBUG
    CHECK(cost < 0.25 * kBlockMilliseconds);
#endif
}

} // namespace kagami::audio
