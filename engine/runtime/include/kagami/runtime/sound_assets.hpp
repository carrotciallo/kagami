// SPDX-License-Identifier: Apache-2.0
#pragma once

// Sound cues and music (docs/gameplay.md §8): the content of a .kcue and a .kmusic. AudioPlayer
// reads them; ticks do not.

#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/runtime/components.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::runtime {

inline constexpr std::size_t kMaxCueVariants = 32;
inline constexpr std::size_t kMaxMusicStates = 8;

/// One of several sounds, varied a little each time.
struct SoundCue {
    struct Variant {
        Guid sound;
        float weight = 1.0F; ///< Above 0.
    };
    struct Range {
        float low = 1.0F;
        float high = 1.0F;
    };

    std::vector<Variant> variants; ///< At least one.
    Range gain;                    ///< This and pitch multiply those of what plays the cue.
    Range pitch;
    AudioBus bus = AudioBus::Effects; ///< This and minDistance replace them.
    float minDistance = 1.0F;
    // Of the sounds that scripts and sequences start, not of an AudioSource:
    std::uint32_t maxInstances = 0;  ///< Another one ends the oldest; 0 is no limit.
    std::uint32_t cooldownTicks = 0; ///< Starts sooner than this after the last are dropped.
};

/// Sounds that run in parallel, of which one is heard.
struct MusicPiece {
    struct State {
        std::string name;
        Guid sound;
        float gain = 1.0F;
    };

    float tempo = 120.0F; ///< Beats per minute.
    std::uint32_t beatsPerBar = 4;
    float fade = 1.0F;         ///< Seconds from one state to the next.
    std::vector<State> states; ///< At least one, of different names.

    [[nodiscard]] double barSeconds() const noexcept {
        return 60.0 * beatsPerBar / static_cast<double>(tempo);
    }
    /// The state `name`, the first for an empty one, or null.
    [[nodiscard]] const State* find(std::string_view name) const noexcept;
};

[[nodiscard]] Result<void> validateCue(const SoundCue& cue);
[[nodiscard]] std::vector<std::byte> writeCue(const SoundCue& cue);
[[nodiscard]] Result<SoundCue> readCue(std::span<const std::byte> bytes);

[[nodiscard]] Result<void> validateMusicPiece(const MusicPiece& piece);
[[nodiscard]] std::vector<std::byte> writeMusicPiece(const MusicPiece& piece);
[[nodiscard]] Result<MusicPiece> readMusicPiece(std::span<const std::byte> bytes);

} // namespace kagami::runtime
