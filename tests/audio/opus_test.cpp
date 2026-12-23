// SPDX-License-Identifier: Apache-2.0
// Opus voices against PCM voices of the same sound (docs/audio.md §6).
#include "cook_audio.hpp"
#include "mixer_fixture.hpp"
#include "realtime_probe.hpp"
#include "wav.hpp"

#include <chrono>
#include <numbers>

using namespace kagami;
using namespace kagami::audio;
using audio::test::largestStep;
using audio::test::makeMixer;
using audio::test::render;
using audio::test::rms;

namespace {

constexpr float kAmplitude = 0.3F;
constexpr std::uint32_t kFrames = kSampleRate / 2;

/// Half a second of 440 Hz, which loops without a seam, or a chord that identifies its position.
[[nodiscard]] std::shared_ptr<const Sound> cooked(cooker::SoundFormat format, bool chirp) {
    const auto wav = kagami::test::wavFile(kSampleRate, 1, kFrames, [&](double t, std::uint32_t) {
        const double hertz = chirp ? 200.0 + (2000.0 * t) : 440.0;
        return kAmplitude * std::sin(2.0 * std::numbers::pi * hertz * t);
    });
    auto sound = cooker::cookAudio(wav, format);
    REQUIRE(sound.has_value());
    return std::make_shared<const Sound>(std::move(*sound));
}

[[nodiscard]] std::vector<float> played(const std::shared_ptr<const Sound>& sound,
                                        const PlayDesc& desc, const VoiceParams& params,
                                        std::size_t frames) {
    Mixer mixer = makeMixer();
    REQUIRE(mixer.play(sound, desc, params).has_value());
    return render(mixer, frames).left;
}

[[nodiscard]] double relativeError(std::span<const float> actual, std::span<const float> expected) {
    std::vector<float> difference(actual.size());
    std::ranges::transform(actual, expected, difference.begin(), std::minus{});
    return rms(difference) / rms(expected);
}

} // namespace

TEST_CASE("audio: an Opus voice plays in step with the PCM one") {
    const auto pcm = cooked(cooker::SoundFormat::Pcm, true);
    const auto opus = cooked(cooker::SoundFormat::Opus, true);
    const PlayDesc desc{.spatial = false};
    CHECK(relativeError(played(opus, desc, {}, kFrames), played(pcm, desc, {}, kFrames)) < 0.05);
    for (const float pitch : {0.3F, 1.7F, 4.0F}) {
        CAPTURE(pitch);
        const auto frames = static_cast<std::size_t>(static_cast<float>(kFrames) / pitch);
        CHECK(relativeError(played(opus, desc, {.pitch = pitch}, frames),
                            played(pcm, desc, {.pitch = pitch}, frames)) < 0.05);
    }
}

TEST_CASE("audio: an Opus voice that starts in the middle settles first and then is exact") {
    const auto pcm = cooked(cooker::SoundFormat::Pcm, true);
    const auto opus = cooked(cooker::SoundFormat::Opus, true);
    constexpr std::size_t kLate = 4 * std::size_t{kBlockFrames};
    const PlayDesc desc{.startSeconds = 0.2, .spatial = false};
    const std::vector<float> expected = played(pcm, desc, {}, 10000);
    const std::vector<float> actual = played(opus, desc, {}, 10000 + kLate);
    const std::span settled = std::span(actual).subspan(kLate);
    CHECK(std::ranges::all_of(std::span(actual).first(kLate + kBlockFrames),
                              [](float s) { return s == 0.0F; }));
    CHECK(relativeError(settled, expected) < 0.05);
}

TEST_CASE("audio gate A-click: an Opus loop has no audible seam") {
    const auto opus = cooked(cooker::SoundFormat::Opus, false);
    const std::vector<float> loop =
        played(opus, {.loop = true, .spatial = false}, {}, std::size_t{5} * kFrames);
    const auto step = static_cast<float>(kAmplitude * 2.0 * std::numbers::pi * 440.0 / kSampleRate);
    MESSAGE("largest step ", largestStep(loop), ", of the tone ", step);
    // The codec rounds both ends on its own: 1.17 times with GCC and Clang, 1.28 with MSVC. A seam
    // that is out of phase would be 30 times and more.
    CHECK(largestStep(loop) <= step * 1.5F);
    CHECK(rms(std::span(loop).last(kFrames)) ==
          doctest::Approx(kAmplitude / std::sqrt(2.0)).epsilon(0.02));
}

TEST_CASE("audio gate A-rt: decoding Opus neither allocates nor locks") {
    if (!audio::test::RealtimeProbe::supported()) {
        MESSAGE("not instrumented in this build");
        return;
    }
    const auto opus = cooked(cooker::SoundFormat::Opus, true);
    Mixer mixer = makeMixer();
    std::vector<float> block(std::size_t{2} * kBlockFrames);
    std::uint32_t calls = 0;
    std::chrono::duration<double> spent{};
    std::chrono::duration<double> longest{};
    constexpr std::uint32_t kBlocks = 400;
    for (std::uint32_t i = 0; i < kBlocks; ++i) {
        while (mixer.play(opus, {.startSeconds = 0.001 * (i % 300), .loop = i % 2 == 0}, {})) {
        }
        const auto start = std::chrono::steady_clock::now();
        {
            const audio::test::RealtimeProbe probe;
            mixer.render(block);
            calls += audio::test::RealtimeProbe::calls();
        }
        const std::chrono::duration<double> time = std::chrono::steady_clock::now() - start;
        spent += time;
        longest = std::max(longest, time);
    }
    CHECK(calls == 0);
    MESSAGE("64 spatial Opus voices: ", 1.0e6 * spent.count() / kBlocks, " us per block, at most ",
            1.0e6 * longest.count(), " us, of 5333 us");
}
