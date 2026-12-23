// SPDX-License-Identifier: Apache-2.0
#include <kagami/audio/mixer.hpp>
#include <kagami/platform/audio_output.hpp>
#include <kagami/platform/system.hpp>

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace kagami;
using namespace std::chrono_literals;

namespace {

/// Plays `voiceCount` quiet noise loops that circle the listener, with reverb.
void playScene(audio::Mixer& mixer, const platform::AudioOutput& output, std::uint32_t voiceCount,
               float gain, std::chrono::seconds duration) {
    std::vector<std::int16_t> samples(audio::kSampleRate);
    std::uint32_t state = 1;
    for (std::int16_t& sample : samples) {
        state = (state * 1664525U) + 1013904223U;
        sample = static_cast<std::int16_t>(state >> 18U);
    }
    const auto sound = std::make_shared<const audio::Sound>(
        audio::Sound{.channels = 1, .samples = std::move(samples)});
    const std::vector<float> response(audio::kSampleRate / 2, 0.0005F);
    REQUIRE(mixer.setReverb(response, response));
    std::vector<audio::VoiceId> voices;
    const auto place = [&](std::uint32_t voice, std::uint32_t step) {
        const float angle = (0.02F * static_cast<float>(step)) + static_cast<float>(voice);
        return audio::VoiceParams{.gain = gain,
                                  .position = {2.0F * std::sin(angle), 0.0F, std::cos(angle)},
                                  .reverbSend = 0.2F};
    };
    for (std::uint32_t i = 0; i < voiceCount; ++i) {
        const auto voice = mixer.play(sound, {.startSeconds = 0.01 * i, .loop = true}, place(i, 0));
        REQUIRE(voice.has_value());
        voices.push_back(*voice);
    }
    const auto end = std::chrono::steady_clock::now() + duration;
    for (std::uint32_t step = 0; std::chrono::steady_clock::now() < end; ++step) {
        for (std::uint32_t i = 0; i < voiceCount; ++i) {
            mixer.set(voices[i], place(i, step));
        }
        std::this_thread::sleep_for(16ms);
    }
    const platform::AudioOutputStats stats = output.stats();
    MESSAGE(toString(stats.backend), ": ", stats.frames, " frames, ", stats.underruns,
            " underruns");
}

[[nodiscard]] audio::Mixer makeMixer() {
    const auto hrtf = platform::readFile(KAGAMI_DEFAULT_HRTF);
    REQUIRE(hrtf.has_value());
    auto mixer = audio::Mixer::create(*hrtf);
    REQUIRE(mixer.has_value());
    return std::move(*mixer);
}

} // namespace

TEST_CASE("audio output: the null output keeps the pace of the clock until it is destroyed") {
    std::atomic<std::uint64_t> rendered = 0;
    const auto start = std::chrono::steady_clock::now();
    {
        const platform::AudioOutput output(
            {.device = false}, [&](std::span<float> frames) { rendered += frames.size(); });
        std::this_thread::sleep_for(300ms);
        CHECK((output.stats().backend == platform::AudioBackend::Null));
    }
    const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
    const std::uint64_t frames = rendered / 2;
    CHECK(static_cast<double>(frames) <= (elapsed.count() + 0.03) * platform::kAudioSampleRate);
    CHECK(frames >= platform::kAudioSampleRate / 10); // a busy machine may wake it late
    std::this_thread::sleep_for(50ms);
    CHECK(rendered / 2 == frames);
}

TEST_CASE("audio gate A-underrun: the mixer keeps up with the null output") {
    audio::Mixer mixer = makeMixer();
    const platform::AudioOutput output({.device = false},
                                       [&](std::span<float> frames) { mixer.render(frames); });
    playScene(mixer, output, 4, 1.0F, 2s);
    CHECK(output.stats().frames > platform::kAudioSampleRate);
    CHECK(output.stats().underruns == 0);
}

// Audible, though barely. KAGAMI_SOAK_SECONDS shortens it.
TEST_CASE("audio soak: 64 voices on the real device" * doctest::skip()) {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment
    const char* const seconds = std::getenv("KAGAMI_SOAK_SECONDS");
    audio::Mixer mixer = makeMixer();
    const platform::AudioOutput output({}, [&](std::span<float> frames) { mixer.render(frames); });
    playScene(mixer, output, audio::kMaxVoices, 0.001F,
              std::chrono::seconds(seconds != nullptr ? std::stoi(seconds) : 1800));
    CHECK((output.stats().backend != platform::AudioBackend::Null));
    CHECK(output.stats().underruns == 0);
}
