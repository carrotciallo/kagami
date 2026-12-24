// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "cook_output.hpp"
#include "scratch_dir.hpp"

#include <kagami/audio/sound.hpp>
#include <kagami/core/jobs.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/audio_player.hpp>
#include <kagami/runtime/sound_assets.hpp>
#include <kagami/runtime/world.hpp>

#include <doctest/doctest.h>

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace kagami::test {

inline constexpr Guid kRamp{.high = 1, .low = 1};
inline constexpr double kRampSeconds = 4.0;
inline constexpr float kRampTop = 0.5F;
/// Sounds of a constant level.
inline constexpr Guid kLow{.high = 1, .low = 2};
inline constexpr Guid kHigh{.high = 1, .low = 3};
inline constexpr float kLowLevel = 0.1F;
inline constexpr float kHighLevel = 0.3F;
inline constexpr Guid kCue{.high = 1, .low = 4};
/// Bars of 2 s; its states "calm" and "tense" are kLow and kHigh.
inline constexpr Guid kScore{.high = 1, .low = 5};

/// A cooked directory with the assets above. The level of kRamp tells the time: it rises from 0 to
/// kRampTop.
class SoundAssets {
public:
    explicit SoundAssets(const runtime::SoundCue& cue = {.variants = {{.sound = kLow},
                                                                      {.sound = kHigh}}})
        : scratch_("sounds") {
        using runtime::cooked::AssetType;
        CookOutput output(scratch_.path());
        output.add(kRamp, AssetType::Sound, soundOf(0.0F, kRampTop));
        output.add(kLow, AssetType::Sound, soundOf(kLowLevel, kLowLevel));
        output.add(kHigh, AssetType::Sound, soundOf(kHighLevel, kHighLevel));
        output.add(kCue, AssetType::SoundCue, runtime::writeCue(cue));
        output.add(kScore, AssetType::Music,
                   runtime::writeMusicPiece({.tempo = 120.0F,
                                             .beatsPerBar = 4,
                                             .fade = 0.5F,
                                             .states = {{.name = "calm", .sound = kLow},
                                                        {.name = "tense", .sound = kHigh}}}));
        output.finish();
        auto opened = runtime::AssetLibrary::open(scratch_.path());
        REQUIRE(opened.has_value());
        library_ = std::move(*opened);
    }

    [[nodiscard]] runtime::AssetLibrary& library() { return library_; }

private:
    /// kRampSeconds long, from one level to the other.
    [[nodiscard]] static std::vector<std::byte> soundOf(float from, float to) {
        std::vector<std::int16_t> samples(
            static_cast<std::size_t>(kRampSeconds * audio::kSampleRate));
        for (std::size_t i = 0; i < samples.size(); ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(samples.size());
            samples[i] = static_cast<std::int16_t>((from + ((to - from) * t)) * 32767.0F);
        }
        const std::uint64_t frames = samples.size();
        return audio::writeSound(audio::Sound{.frames = frames, .data = std::move(samples)});
    }

    ScratchDir scratch_;
    runtime::AssetLibrary library_;
};

[[nodiscard]] inline runtime::AudioPlayer makePlayer(JobSystem* jobs = nullptr) {
    const auto hrtf = platform::readFile(KAGAMI_DEFAULT_HRTF);
    REQUIRE(hrtf.has_value());
    auto player = runtime::AudioPlayer::create(*hrtf, jobs);
    REQUIRE(player.has_value());
    return std::move(*player);
}

/// At least a tick: every frame runs one.
inline constexpr std::uint64_t kFrameNanoseconds = 16'666'667;

/// Runs `frames` frames of 1/60 s and returns the last sample of the left ear.
inline float run(runtime::World& world, runtime::AudioPlayer& player, SoundAssets& assets,
                 int frames) {
    std::vector<float> block(std::size_t{2} * 800);
    for (int i = 0; i < frames; ++i) {
        world.advance(kFrameNanoseconds);
        player.update(world, assets.library(), {}, kFrameNanoseconds);
        player.render(block);
    }
    return block[block.size() - 2];
}

[[nodiscard]] inline runtime::World makeWorld() {
    auto world = runtime::World::create(runtime::Registry{});
    REQUIRE(world.has_value());
    return std::move(*world);
}

} // namespace kagami::test
