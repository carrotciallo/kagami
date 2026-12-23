// SPDX-License-Identifier: Apache-2.0
#include "realtime_probe.hpp"

#include <kagami/audio/mixer.hpp>
#include <kagami/platform/system.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <numbers>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <vector>

using namespace kagami;
using namespace kagami::audio;

namespace {

constexpr float kLimit = 0.97724F; // -0.2 dBFS

[[nodiscard]] Mixer makeMixer() {
    const auto hrtf = platform::readFile(KAGAMI_DEFAULT_HRTF);
    REQUIRE(hrtf.has_value());
    Result<Mixer> mixer = Mixer::create(*hrtf);
    REQUIRE_MESSAGE(mixer.has_value(), mixer.error().message);
    return std::move(*mixer);
}

[[nodiscard]] std::shared_ptr<const Sound> mono(std::vector<std::int16_t> samples) {
    return std::make_shared<const Sound>(Sound{.channels = 1, .samples = std::move(samples)});
}

/// One second, which holds whole periods: it loops without a seam.
[[nodiscard]] std::shared_ptr<const Sound> sine(float hertz, float amplitude) {
    std::vector<std::int16_t> samples(kSampleRate);
    for (std::size_t i = 0; i < samples.size(); ++i) {
        const double phase = 2.0 * std::numbers::pi * hertz * static_cast<double>(i) / kSampleRate;
        samples[i] = static_cast<std::int16_t>(std::lround(amplitude * 32767.0 * std::sin(phase)));
    }
    return mono(std::move(samples));
}

[[nodiscard]] std::shared_ptr<const Sound> noise(float amplitude) {
    std::vector<std::int16_t> samples(kSampleRate);
    std::uint32_t state = 1;
    for (std::int16_t& sample : samples) {
        state = (state * 1664525U) + 1013904223U;
        const float value = (static_cast<float>(state >> 16U) / 32768.0F) - 1.0F;
        sample = static_cast<std::int16_t>(value * amplitude * 32767.0F);
    }
    return mono(std::move(samples));
}

struct Stereo {
    std::vector<float> left;
    std::vector<float> right;
};

[[nodiscard]] Stereo render(Mixer& mixer, std::size_t frames) {
    std::vector<float> interleaved(frames * 2);
    mixer.render(interleaved);
    Stereo out{.left = std::vector<float>(frames), .right = std::vector<float>(frames)};
    for (std::size_t i = 0; i < frames; ++i) {
        out.left[i] = interleaved[2 * i];
        out.right[i] = interleaved[(2 * i) + 1];
    }
    return out;
}

[[nodiscard]] double rms(std::span<const float> samples) {
    double sum = 0.0;
    for (const float sample : samples) {
        sum += static_cast<double>(sample) * sample;
    }
    return std::sqrt(sum / static_cast<double>(samples.size()));
}

[[nodiscard]] double decibels(double ratio) {
    return 20.0 * std::log10(ratio);
}

[[nodiscard]] float largestStep(std::span<const float> samples) {
    float largest = 0.0F;
    for (std::size_t i = 1; i < samples.size(); ++i) {
        largest = std::max(largest, std::abs(samples[i] - samples[i - 1]));
    }
    return largest;
}

[[nodiscard]] float peak(const Stereo& audio) {
    float largest = 0.0F;
    for (const auto* channel : {&audio.left, &audio.right}) {
        for (const float sample : *channel) {
            largest = std::max(largest, std::abs(sample));
        }
    }
    return largest;
}

/// The delay of `late` after `early`, in samples, where they correlate best.
[[nodiscard]] int delay(std::span<const float> early, std::span<const float> late) {
    constexpr int kRange = 64;
    double best = 0.0;
    int bestLag = 0;
    for (int lag = -kRange; lag <= kRange; ++lag) {
        double sum = 0.0;
        for (std::size_t i = kRange; i + kRange < early.size(); ++i) {
            sum += static_cast<double>(early[i]) *
                   late[static_cast<std::size_t>(static_cast<std::ptrdiff_t>(i) + lag)];
        }
        if (sum > best) {
            best = sum;
            bestLag = lag;
        }
    }
    return bestLag;
}

/// Half a second of a looping spatial voice that has settled.
[[nodiscard]] Stereo settled(const std::shared_ptr<const Sound>& sound, const VoiceParams& params) {
    Mixer mixer = makeMixer();
    REQUIRE(mixer.play(sound, {.loop = true}, params).has_value());
    static_cast<void>(render(mixer, 8 * std::size_t{kBlockFrames}));
    return render(mixer, kSampleRate / 2);
}

} // namespace

TEST_CASE("audio: an HRTF set that is cut short or foreign is refused") {
    auto hrtf = platform::readFile(KAGAMI_DEFAULT_HRTF);
    REQUIRE(hrtf.has_value());
    CHECK_FALSE(Mixer::create(std::span(*hrtf).first(hrtf->size() - 2)).has_value());
    CHECK_FALSE(Mixer::create(std::span(*hrtf).first(10)).has_value());
    hrtf->front() ^= std::byte{1};
    CHECK_FALSE(Mixer::create(*hrtf).has_value());
}

TEST_CASE("audio: a voice that is not spatial plays its samples unchanged, one block late") {
    Mixer mixer = makeMixer();
    const auto sound = std::make_shared<const Sound>(
        Sound{.channels = 2, .samples = {8192, -8192, 16384, 4096, -16384, 0}});
    const auto voice = mixer.play(sound, {.spatial = false}, {});
    REQUIRE(voice.has_value());
    CHECK(mixer.playing(*voice));
    const Stereo out = render(mixer, 2 * std::size_t{kBlockFrames});
    CHECK(out.left[kBlockFrames - 1] == 0.0F);
    CHECK(out.left[kBlockFrames] == doctest::Approx(0.25F));
    CHECK(out.right[kBlockFrames] == doctest::Approx(-0.25F));
    CHECK(out.left[kBlockFrames + 1] == doctest::Approx(0.5F));
    CHECK(out.right[kBlockFrames + 1] == doctest::Approx(0.125F));
    CHECK(out.left[kBlockFrames + 2] == doctest::Approx(-0.5F));
    CHECK(out.left[kBlockFrames + 3] == 0.0F);
    CHECK_FALSE(mixer.playing(*voice));
}

TEST_CASE("audio: the size of the requested pieces does not change the output") {
    const auto sound = noise(0.3F);
    const auto play = [&](std::size_t piece) {
        Mixer mixer = makeMixer();
        REQUIRE(mixer.play(sound, {}, {.position = {1.0F, 0.0F, -1.0F}}).has_value());
        std::vector<float> samples(std::size_t{2} * 6000);
        for (std::span<float> rest = samples; !rest.empty();) {
            const std::size_t count = std::min(rest.size(), piece * 2);
            mixer.render(rest.first(count));
            rest = rest.subspan(count);
        }
        return samples;
    };
    CHECK(play(6000) == play(441));
}

TEST_CASE("audio: voices end, free their slot and their ids never reach a later voice") {
    Mixer mixer = makeMixer();
    const auto loop = sine(440.0F, 0.01F);
    const std::weak_ptr<const Sound> alive = [&] {
        const auto shot = mono(std::vector<std::int16_t>(100, 100));
        REQUIRE(mixer.play(shot, {}, {}).has_value());
        return std::weak_ptr(shot);
    }();
    std::vector<VoiceId> loops;
    for (std::uint32_t i = 1; i < kMaxVoices; ++i) {
        const auto voice = mixer.play(loop, {.loop = true}, {});
        REQUIRE(voice.has_value());
        loops.push_back(*voice);
    }
    CHECK_FALSE(mixer.play(loop, {}, {}).has_value());
    CHECK_FALSE(alive.expired());
    static_cast<void>(render(mixer, 4 * std::size_t{kBlockFrames}));
    CHECK(mixer.playing(loops.front()));
    CHECK(alive.expired());

    // A voice stopped before and after the audio thread saw it, and a stale id.
    const auto early = mixer.play(loop, {.loop = true}, {});
    REQUIRE(early.has_value());
    mixer.stop(*early);
    mixer.stop(loops.front());
    mixer.stop(loops.front());
    static_cast<void>(render(mixer, 5 * std::size_t{kBlockFrames}));
    CHECK_FALSE(mixer.playing(*early));
    CHECK_FALSE(mixer.playing(loops.front()));
    const auto later = mixer.play(loop, {.loop = true}, {});
    REQUIRE(later.has_value());
    mixer.stop(*early);
    mixer.stop(loops.front());
    static_cast<void>(render(mixer, 5 * std::size_t{kBlockFrames}));
    CHECK(mixer.playing(*later));
}

TEST_CASE("audio gate A-spatial: side, distance and air") {
    const auto sound = noise(0.2F);
    const Stereo right = settled(sound, {.position = {2.0F, 0.0F, 0.0F}, .minDistance = 2.0F});
    const Stereo left = settled(sound, {.position = {-2.0F, 0.0F, 0.0F}, .minDistance = 2.0F});
    const double rightDelay = 1000.0 * delay(right.right, right.left) / kSampleRate;
    const double leftDelay = 1000.0 * delay(left.left, left.right) / kSampleRate;
    const double rightLevel = decibels(rms(right.right) / rms(right.left));
    const double leftLevel = decibels(rms(left.left) / rms(left.right));
    MESSAGE("right: ", rightDelay, " ms, ", rightLevel, " dB; left: ", leftDelay, " ms, ",
            leftLevel, " dB");
    CHECK(rightDelay >= 0.6);
    CHECK(rightDelay <= 0.75);
    CHECK(leftDelay >= 0.6);
    CHECK(leftDelay <= 0.75);
    CHECK(rightLevel > 10.0);
    CHECK(leftLevel > 10.0);

    const auto level = [](const std::shared_ptr<const Sound>& played, float distance,
                          float minDistance) {
        return rms(
            settled(played, {.position = {0.0F, 0.0F, -distance}, .minDistance = minDistance})
                .left);
    };
    const auto low = sine(300.0F, 0.2F);
    CHECK(decibels(level(low, 2.0F, 1.0F) / level(low, 4.0F, 1.0F)) ==
          doctest::Approx(6.02).epsilon(0.02));
    CHECK(level(low, 0.0F, 1.0F) == doctest::Approx(level(low, 1.0F, 1.0F)).epsilon(0.02));
    // 50 m of air: exp(-0.01) for the low band, exp(-0.91) for the high one.
    const auto high = sine(16000.0F, 0.2F);
    CHECK(decibels(level(low, 1.0F, 50.0F) / level(low, 50.0F, 50.0F)) < 0.3);
    CHECK(decibels(level(high, 1.0F, 50.0F) / level(high, 50.0F, 50.0F)) ==
          doctest::Approx(7.75).epsilon(0.15));
}

TEST_CASE("audio: band gains reach their band, down to silence") {
    const auto level = [](float hertz, std::array<float, kBands> gains) {
        return rms(
            settled(sine(hertz, 0.2F), {.position = {0.0F, 0.0F, -1.0F}, .bandGains = gains}).left);
    };
    const std::array<float, kBands> muffled{0.5F, 0.2F, 0.05F};
    const std::array<float, kBands> open{1.0F, 1.0F, 1.0F};
    CHECK(decibels(level(100.0F, open) / level(100.0F, muffled)) ==
          doctest::Approx(6.0).epsilon(0.15));
    CHECK(decibels(level(2500.0F, open) / level(2500.0F, muffled)) ==
          doctest::Approx(14.0).epsilon(0.15));
    CHECK(decibels(level(16000.0F, open) / level(16000.0F, muffled)) > 20.0);
    CHECK(level(100.0F, {0.0F, 0.0F, 0.0F}) < 1.0e-6);
}

TEST_CASE("audio gate A-click: starting, stopping, looping and moving adds no step") {
    const auto tone = sine(440.0F, 0.5F);
    const auto step = static_cast<float>(0.5 * 2.0 * std::numbers::pi * 440.0 / kSampleRate);
    SUBCASE("not spatial") {
        Mixer mixer = makeMixer();
        // Entered at the crest of a period.
        const auto voice =
            mixer.play(tone, {.startSeconds = 0.25 / 440.0, .loop = true, .spatial = false}, {});
        REQUIRE(voice.has_value());
        std::vector<float> all = render(mixer, kSampleRate + 1000).left;
        const auto append = [&](std::size_t frames) {
            const Stereo more = render(mixer, frames);
            all.insert(all.end(), more.left.begin(), more.left.end());
        };
        mixer.set(*voice, {.gain = 0.2F});
        append(3000);
        mixer.set(*voice, {.gain = 1.0F});
        append(3100);
        mixer.stop(*voice);
        append(3000);
        CHECK(all.back() == 0.0F);
        MESSAGE("largest step ", largestStep(all), ", of the tone ", step);
        CHECK(largestStep(all) <= step * 1.05F);
    }
    SUBCASE("spatial") {
        const auto at = [](float degrees) {
            const float angle = degrees * std::numbers::pi_v<float> / 180.0F;
            return VoiceParams{.position = {std::sin(angle), 0.0F, -std::cos(angle)}};
        };
        float steady = 0.0F;
        for (int degrees = 0; degrees < 360; degrees += 30) {
            steady =
                std::max(steady, largestStep(settled(tone, at(static_cast<float>(degrees))).left));
        }
        Mixer mixer = makeMixer();
        const auto voice = mixer.play(tone, {.startSeconds = 0.25 / 440.0, .loop = true}, at(0.0F));
        REQUIRE(voice.has_value());
        std::vector<float> all;
        for (int frame = 0; frame < 120; ++frame) { // two turns in two seconds
            mixer.set(*voice, at(static_cast<float>(frame) * 6.0F));
            const Stereo more = render(mixer, 800);
            all.insert(all.end(), more.left.begin(), more.left.end());
        }
        mixer.stop(*voice);
        const Stereo end = render(mixer, 2000);
        all.insert(all.end(), end.left.begin(), end.left.end());
        CHECK(all.back() == 0.0F);
        MESSAGE("largest step ", largestStep(all), ", at rest ", steady);
        CHECK(largestStep(all) <= steady * 1.1F);
    }
}

TEST_CASE("audio gate A-limit: 64 loud voices stay below -0.2 dBFS") {
    Mixer mixer = makeMixer();
    const auto loud = noise(1.0F);
    const auto quiet = sine(440.0F, 0.1F);
    std::vector<VoiceId> voices;
    REQUIRE(mixer.play(quiet, {.loop = true, .spatial = false}, {}).has_value());
    CHECK(peak(render(mixer, 4800)) == doctest::Approx(0.1).epsilon(0.01));
    for (std::uint32_t i = 1; i < kMaxVoices; ++i) {
        const auto voice = mixer.play(loud, {.startSeconds = 0.01 * i, .spatial = i % 2 == 0},
                                      {.gain = 4.0F, .position = {0.5F, 0.0F, 0.0F}});
        REQUIRE(voice.has_value());
        voices.push_back(*voice);
    }
    const float loudest = peak(render(mixer, kSampleRate / 2));
    MESSAGE("peak ", loudest);
    CHECK(loudest <= kLimit);
    CHECK(loudest > 0.5F);
    for (const VoiceId voice : voices) {
        mixer.stop(voice);
    }
    static_cast<void>(render(mixer, kSampleRate)); // the gain recovers
    CHECK(peak(render(mixer, 4800)) == doctest::Approx(0.1).epsilon(0.01));
}

TEST_CASE("audio: the reverb convolves the sends and swaps its response smoothly") {
    Mixer mixer = makeMixer();
    // One echo per ear, the later one near the end of the longest response.
    constexpr std::size_t kLate = kMaxReverbFrames - 100;
    std::vector<float> left(kMaxReverbFrames);
    std::vector<float> right(kMaxReverbFrames + 5000); // cut
    left[1000] = 0.5F;
    right[kLate] = 0.25F;
    right[kMaxReverbFrames + 10] = 1.0F;
    REQUIRE(mixer.setReverb(left, right));
    CHECK_FALSE(mixer.setReverb(left, right));
    static_cast<void>(render(mixer, kBlockFrames));
    // The direct path is silent: bands at zero.
    const auto click = mono({16384});
    REQUIRE(
        mixer.play(click, {}, {.bandGains = {0.0F, 0.0F, 0.0F}, .reverbSend = 1.0F}).has_value());
    const Stereo out = render(mixer, kMaxReverbFrames + 4096);
    CHECK(out.left[kBlockFrames + 1000] == doctest::Approx(0.25F).epsilon(0.001));
    CHECK(out.right[kBlockFrames + kLate] == doctest::Approx(0.125F).epsilon(0.001));
    CHECK(rms(out.left) == doctest::Approx(0.25 / std::sqrt(out.left.size())).epsilon(0.001));
    CHECK(rms(out.right) == doctest::Approx(0.125 / std::sqrt(out.right.size())).epsilon(0.001));

    const auto tone = sine(440.0F, 0.5F);
    REQUIRE(mixer.play(tone, {.loop = true}, {.bandGains = {0.0F, 0.0F, 0.0F}, .reverbSend = 1.0F})
                .has_value());
    static_cast<void>(render(mixer, 48000));
    const Stereo before = render(mixer, 4800);
    REQUIRE(mixer.setReverb({}, {}));
    const Stereo after = render(mixer, 4800);
    CHECK(largestStep(after.left) <= largestStep(before.left) * 1.1F);
    CHECK(std::abs(after.left.back()) < 1.0e-6F);
}

TEST_CASE("audio gate A-rt: rendering neither allocates nor locks") {
    if (!test::RealtimeProbe::supported()) {
        MESSAGE("not instrumented in this build");
        return;
    }
    {
        const test::RealtimeProbe probe;
        const auto allocated = std::make_unique<int>(1);
        REQUIRE(*allocated == 1);
        REQUIRE(test::RealtimeProbe::calls() > 0); // the instrument works
    }
    Mixer mixer = makeMixer();
    const auto loop = sine(440.0F, 0.1F);
    const auto shot = mono(std::vector<std::int16_t>(700, 1000));
    const std::vector<float> response(kMaxReverbFrames, 0.0001F);
    std::vector<float> block(std::size_t{2} * 480);
    std::vector<VoiceId> voices;
    std::uint32_t calls = 0;
    double seconds = 0.0;
    constexpr int kSteps = 400;
    for (int step = 0; step < kSteps; ++step) {
        const auto angle = static_cast<float>(step) * 0.1F;
        const VoiceParams params{.pitch = 1.0F + (0.5F * std::sin(angle)),
                                 .position = {3.0F * std::sin(angle), 1.0F, std::cos(angle)},
                                 .reverbSend = 0.2F};
        while (const auto voice =
                   mixer.play(step % 3 == 0 ? shot : loop, {.loop = step % 3 != 0}, params)) {
            voices.push_back(*voice);
        }
        for (const VoiceId voice : voices) {
            mixer.set(voice, params);
        }
        if (step % 5 == 0) {
            mixer.stop(voices[static_cast<std::size_t>(step) % voices.size()]);
            static_cast<void>(mixer.setReverb(response, response));
        }
        const auto start = std::chrono::steady_clock::now();
        {
            const test::RealtimeProbe probe;
            mixer.render(block);
            calls += test::RealtimeProbe::calls();
        }
        seconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    }
    CHECK(calls == 0);
    MESSAGE("64 spatial voices with reverb: ", 1.0e6 * seconds * kBlockFrames / (480.0 * kSteps),
            " us per block of 5333 us");
}

TEST_CASE("audio: one thread controls while another renders") {
    Mixer mixer = makeMixer();
    const auto shot = noise(0.1F);
    std::atomic<bool> done = false;
    std::thread audio([&] {
        std::vector<float> block(std::size_t{2} * 300);
        while (!done.load(std::memory_order_relaxed)) {
            mixer.render(block);
        }
    });
    const std::vector<float> response(4800, 0.001F);
    std::vector<VoiceId> voices;
    std::uint32_t started = 0;
    // At least until voices have been reused, however late the other thread starts.
    for (std::uint32_t step = 0; step < 3000 || started <= 2 * kMaxVoices; ++step) {
        const VoiceParams params{.position = {static_cast<float>(step % 7) - 3.0F, 0.0F, 1.0F},
                                 .reverbSend = 0.1F};
        if (const auto voice =
                mixer.play(shot, {.startSeconds = 0.0003 * step, .loop = step % 2 == 0}, params)) {
            voices.push_back(*voice);
            ++started;
        }
        for (const VoiceId voice : voices) {
            mixer.set(voice, params);
        }
        if (step % 3 == 0 && !voices.empty()) {
            mixer.stop(voices[step % voices.size()]);
        }
        std::erase_if(voices, [&](VoiceId voice) { return !mixer.playing(voice); });
        static_cast<void>(mixer.setReverb(response, response));
    }
    done = true;
    audio.join();
}
