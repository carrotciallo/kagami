// SPDX-License-Identifier: Apache-2.0
// Sound cooking (docs/audio.md §6): WAV input, resampling, the choice of the format, .kaudio files.
#include "cook_audio.hpp"
#include "cooker_fixtures.hpp"
#include "scratch_dir.hpp"
#include "wav.hpp"

#include <cmath>
#include <numbers>

namespace {

using namespace kagami;
using test::wavFile;

[[nodiscard]] double tone(double seconds, std::uint32_t channel) {
    const double hertz = channel == 0 ? 1000.0 : 15000.0;
    return 0.5 * std::sin(2.0 * std::numbers::pi * hertz * seconds);
}

} // namespace

TEST_CASE("sound cooking resamples to 48 kHz") {
    for (const std::uint32_t rate : {44100U, 96000U, 48000U}) {
        CAPTURE(rate);
        const auto sound =
            cooker::cookAudio(wavFile(rate, 2, rate / 2, tone), cooker::SoundFormat::Auto);
        REQUIRE(sound.has_value());
        CHECK(sound->channels == 2);
        CHECK(sound->frames == audio::kSampleRate / 2);
        const auto& samples = std::get<audio::PcmSamples>(sound->data);
        double worst = 0.0;
        for (std::uint32_t frame = 100; frame < sound->frames - 100; ++frame) { // off the ends
            for (std::uint32_t channel = 0; channel < 2; ++channel) {
                const double expected =
                    tone(static_cast<double>(frame) / audio::kSampleRate, channel);
                worst = std::max(worst,
                                 std::abs((samples[(frame * 2) + channel] / 32768.0) - expected));
            }
        }
        CHECK(worst < 0.0005); // -60 dB of the tone
    }
}

TEST_CASE("sound cooking chooses Opus for long sounds and keeps their length") {
    const auto wav = wavFile(48000, 1, 48000 * 11, tone);
    const auto sound = cooker::cookAudio(wav, cooker::SoundFormat::Auto);
    REQUIRE(sound.has_value());
    CHECK(sound->frames == 48000 * 11);
    CHECK(std::holds_alternative<audio::OpusPackets>(sound->data));
    CHECK(audio::writeSound(*sound).size() < 48000 * 11 * 2 / 8);
    const auto pcm = cooker::cookAudio(wav, cooker::SoundFormat::Pcm);
    REQUIRE(pcm.has_value());
    CHECK(std::holds_alternative<audio::PcmSamples>(pcm->data));
}

TEST_CASE("sound cooking refuses what is not a mono or stereo WAV file") {
    const auto cook = [](std::span<const std::byte> bytes) {
        return cooker::cookAudio(bytes, cooker::SoundFormat::Auto).has_value();
    };
    const auto valid = wavFile(48000, 1, 100, tone);
    CHECK(cook(valid));
    CHECK_FALSE(cook(std::span(valid).first(20)));
    CHECK_FALSE(cook(wavFile(48000, 3, 100, tone)));
    CHECK_FALSE(cook(wavFile(48000, 1, 0, tone)));
    CHECK_FALSE(cook(wavFile(4000, 1, 100, tone)));
    CHECK_FALSE(cook(wavFile(48000, 1, 100, [](double, std::uint32_t) { return NAN; })));
}

TEST_CASE(".kaudio files round-trip and reject corruption") {
    for (const auto format : {cooker::SoundFormat::Pcm, cooker::SoundFormat::Opus}) {
        const auto sound = cooker::cookAudio(wavFile(48000, 2, 5000, tone), format);
        REQUIRE(sound.has_value());
        const std::vector<std::byte> bytes = audio::writeSound(*sound);
        const auto read = audio::readSound(bytes);
        REQUIRE(read.has_value());
        CHECK(audio::writeSound(*read) == bytes);
        CHECK_FALSE(audio::readSound(std::span(bytes).first(bytes.size() - 2)).has_value());
        CHECK_FALSE(audio::readSound(std::span(bytes).first(30)).has_value());
        std::vector<std::byte> longer = bytes;
        longer.resize(bytes.size() + 4);
        CHECK_FALSE(audio::readSound(longer).has_value());
    }
}

TEST_CASE("the cooker turns WAV files into sound artifacts") {
    const test::ScratchDir scratch("cook-audio");
    const std::filesystem::path source = scratch.path() / "source";
    const std::filesystem::path out = scratch.path() / "out";
    const auto wav = wavFile(48000, 1, 4800, tone);
    const auto meta = [&](std::string_view name, std::string_view text) {
        std::filesystem::create_directories(source);
        REQUIRE(platform::writeFileAtomic(source / name, wav).has_value());
        test::writeText(source / (std::string(name) + ".meta.json"), text);
    };
    meta("step.wav", R"({"guid":"11111111-1111-4111-8111-111111111111"})");
    meta("wind.wav",
         R"({"guid":"22222222-2222-4222-8222-222222222222","sound":{"format":"opus"}})");
    CHECK(test::cook(source, out).misses == 2);
    const auto load = [&](const char* guid) {
        const auto sound = audio::readSound(test::artifactOf(out, *parseGuid(guid)));
        REQUIRE(sound.has_value());
        CHECK(sound->frames == 4800);
        return sound->data.index();
    };
    CHECK(load("11111111-1111-4111-8111-111111111111") == 0);
    CHECK(load("22222222-2222-4222-8222-222222222222") == 1);
    meta("wind.wav", R"({"guid":"22222222-2222-4222-8222-222222222222","sound":{"format":"mp3"}})");
    CHECK(test::cook(source, out).failed == 1);
}
