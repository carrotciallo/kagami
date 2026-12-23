// SPDX-License-Identifier: Apache-2.0
#pragma once

// Plays the sounds of a World (docs/audio.md §6): each frame it compares the AudioSource components
// and the sounds that scripts started with the voices of the mixer.

#include <kagami/audio/mixer.hpp>
#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/core/hash.hpp>
#include <kagami/core/jobs.hpp>
#include <kagami/core/math.hpp>
#include <kagami/renderer/acoustics.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/world.hpp>

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace kagami::runtime {

/// The ears. Looks along -Z.
struct Listener {
    Vec3d position;
    Quat rotation;
};

/// A sound that is heard, as of the last update().
struct AudibleSound {
    Entity source; ///< Invalid for a sound that a script started.
    Guid sound;
    double time = 0.0; ///< Seconds into the sound, over all loops; of a source only.
    bool spatial = false;
    float loudness = 0.0F; ///< Gain with the distance attenuation.
    audio::VoiceParams params;
};

class AudioPlayer {
public:
    /// `hrtf`: a .khrtf, read before this returns. `jobs`: makes the impulse responses, inline
    /// without one; outlives the player.
    [[nodiscard]] static Result<AudioPlayer> create(std::span<const std::byte> hrtf,
                                                    JobSystem* jobs = nullptr);
    ~AudioPlayer();
    /// Not after the first update().
    AudioPlayer(AudioPlayer&&) noexcept;
    AudioPlayer& operator=(AudioPlayer&&) noexcept;
    AudioPlayer(const AudioPlayer&) = delete;
    AudioPlayer& operator=(const AudioPlayer&) = delete;

    /// Once per frame, `elapsedNanoseconds` after the last. Reads sounds that play for the first
    /// time from disk. `acoustics`: what the renderer found out about the acousticSources() of
    /// earlier updates; null without a renderer: then nothing muffles or reverberates.
    void update(World& world, const AssetLibrary& assets, const Listener& listener,
                std::uint64_t elapsedNanoseconds, const renderer::Acoustics* acoustics = nullptr);
    /// For renderer::FrameDesc::acousticSources of the frame seen by the same listener: the loudest
    /// spatial sounds, valid until the next update().
    [[nodiscard]] std::span<const renderer::AcousticSourceDesc> acousticSources() const noexcept {
        return acousticSources_;
    }
    /// Loudest first.
    [[nodiscard]] std::span<const AudibleSound> audible() const noexcept { return audible_; }

    /// Audio thread: audio::Mixer::render().
    void render(std::span<float> interleaved) noexcept { mixer_.render(interleaved); }

private:
    struct Reverb;
    AudioPlayer(audio::Mixer mixer, JobSystem* jobs);

    struct Playing {
        AudibleSound state;
        std::uint64_t key = 0;         ///< AcousticSourceDesc::key.
        std::optional<Vec3d> position; ///< Of a spatial sound.
        std::uint64_t startTick = 0;   ///< Of a started sound.
        std::shared_ptr<const audio::Sound> data;
        bool loop = false;
        std::optional<audio::VoiceId> voice;
        std::uint32_t waited = 0; ///< Updates without a voice, for its acoustics.
    };

    void takeEvents(World& world);
    [[nodiscard]] std::shared_ptr<const audio::Sound> load(const AssetLibrary& assets,
                                                           const Guid& guid);
    void addSources(const World& world, const AssetLibrary& assets, const Listener& listener);
    void addStarted(const AssetLibrary& assets, const Listener& listener);
    /// Moves the acoustics of the source on to `next`, and its voice when it can go on.
    void inherit(Playing& next);
    /// Makes a new response once what the room returns has changed.
    void updateReverb(const renderer::Acoustics& acoustics);
    /// Starts the voice of `playing`, or keeps it where the sound is. `pending`: its acoustics are
    /// on the way.
    void follow(Playing& playing, bool pending);

    audio::Mixer mixer_;
    struct Loaded {
        Hash128 hash;                              ///< Of the artifact.
        std::shared_ptr<const audio::Sound> sound; ///< Null when it could not be read.
    };
    std::map<Guid, Loaded> loaded_;
    std::vector<Playing> playing_;
    std::vector<Playing> next_; ///< Of the update in progress.
    std::vector<AudibleSound> audible_;
    std::vector<renderer::AcousticSourceDesc> acousticSources_;
    std::unique_ptr<Reverb> reverb_;
    std::uint64_t started_ = 0; ///< Sounds that scripts started, for their keys.
    std::uint64_t tick_ = 0;    ///< Of the world at the last update.
    std::uint64_t stalled_ = 0; ///< Nanoseconds since it changed.
};

} // namespace kagami::runtime
