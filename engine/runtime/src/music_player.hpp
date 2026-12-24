// SPDX-License-Identifier: Apache-2.0
#pragma once

// Plays the resource Music (docs/gameplay.md §8): one voice per state, all in phase, and the fades
// between them.

#include "sound_bank.hpp"

#include <kagami/audio/mixer.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/audio_player.hpp>
#include <kagami/runtime/components.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace kagami::runtime {

/// How far a voice may be from its source, in seconds. Covers the time until the audio thread
/// starts it (up to 50 ms with ALSA, 21 ms more for Opus) and the jitter of frames; a voice that
/// starts anew is always well within it.
inline constexpr double kMaxDrift = 0.1;

class MusicPlayer {
public:
    struct Frame {
        double tick = 0.0;    ///< Of the world, as shown.
        float elapsed = 0.0F; ///< Seconds since the last update.
        float gain = 1.0F;    ///< Of the bus.
    };
    void update(audio::Mixer& mixer, SoundBank& bank, const AssetLibrary& assets,
                const Music& music, const Frame& frame);
    /// Stops the voices until the next update().
    void pause(audio::Mixer& mixer);
    /// The world went to another state: the next update() shows it without a fade of its own.
    void rewind() noexcept { fresh_ = true; }

    [[nodiscard]] std::size_t voiceCount() const noexcept;
    /// Appends the states that are heard, with the gain of the bus.
    void describe(std::vector<AudibleSound>& out, float gain) const;

private:
    struct State {
        std::string name;
        Guid guid;
        std::shared_ptr<const audio::Sound> sound;
        float gain = 1.0F;
        float level = 0.0F; ///< Of the fade, in [0, 1].
    };
    struct Piece {
        Guid asset;
        std::uint64_t startTick = 0;
        double barSeconds = 1.0;
        float fade = 0.0F;
        std::vector<State> states;
        std::vector<audio::VoiceId> voices; ///< Of the states, or none.
        std::string selected;               ///< As last looked up.
        double time = 0.0;                  ///< Seconds since the start.
    };

    [[nodiscard]] static Piece load(SoundBank& bank, const AssetLibrary& assets,
                                    const Music& music);
    void setLevels(Piece& piece, const Music& music, float elapsed) const;
    static void follow(audio::Mixer& mixer, Piece& piece, float gain);
    static void stop(audio::Mixer& mixer, Piece& piece);

    std::optional<Piece> current_;
    std::optional<Piece> leaving_; ///< What played before, fading out.
    bool fresh_ = true;
};

} // namespace kagami::runtime
