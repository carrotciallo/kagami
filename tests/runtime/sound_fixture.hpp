// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "scratch_dir.hpp"

#include <kagami/audio/sound.hpp>
#include <kagami/core/hash.hpp>
#include <kagami/core/jobs.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/audio_player.hpp>
#include <kagami/runtime/manifest.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

namespace kagami::test {

inline constexpr Guid kRamp{.high = 1, .low = 1};
inline constexpr double kRampSeconds = 4.0;
inline constexpr float kRampTop = 0.5F;
/// A cooked directory with a sound whose level tells the time: it rises from 0 to kRampTop.
class SoundAssets {
public:
    SoundAssets() : scratch_("sounds") {
        std::vector<std::int16_t> samples(
            static_cast<std::size_t>(kRampSeconds * audio::kSampleRate));
        for (std::size_t i = 0; i < samples.size(); ++i) {
            samples[i] = static_cast<std::int16_t>(kRampTop * 32767.0F * static_cast<float>(i) /
                                                   static_cast<float>(samples.size()));
        }
        const std::uint64_t frames = samples.size();
        const auto bytes =
            audio::writeSound(audio::Sound{.frames = frames, .data = std::move(samples)});
        const Hash128 hash = hash128(bytes);
        runtime::cooked::ManifestEntry entry{.guid = kRamp,
                                             .type = runtime::cooked::AssetType::Sound,
                                             .contentHash = {hash.high, hash.low},
                                             .size = bytes.size()};
        std::ranges::copy(std::string_view("ramp.kaudio"), entry.path.begin());
        std::ranges::copy(std::string_view("ramp"), entry.name.begin());
        REQUIRE(platform::writeFileAtomic(scratch_.path() / "ramp.kaudio", bytes).has_value());
        REQUIRE(platform::writeFileAtomic(
                    scratch_.path() / "manifest.bin",
                    runtime::writeManifest({.entries = {entry}, .dependencies = {}}))
                    .has_value());
        auto opened = runtime::AssetLibrary::open(scratch_.path());
        REQUIRE(opened.has_value());
        library_ = std::move(*opened);
    }

    [[nodiscard]] runtime::AssetLibrary& library() { return library_; }

private:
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

} // namespace kagami::test
