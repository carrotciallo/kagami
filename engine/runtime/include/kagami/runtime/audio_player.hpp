// SPDX-License-Identifier: Apache-2.0
#pragma once

// Plays the sounds of a World (docs/audio.md §6): each frame it compares the AudioSource components
// and the sounds that scripts started with the voices of the mixer.

#include <kagami/audio/mixer.hpp>
#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/core/hash.hpp>
#include <kagami/core/math.hpp>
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
    /// `hrtf`: a .khrtf, read before this returns.
    [[nodiscard]] static Result<AudioPlayer> create(std::span<const std::byte> hrtf);

    /// Once per frame, `elapsedNanoseconds` after the last. Reads sounds that play for the first
    /// time from disk.
    void update(World& world, const AssetLibrary& assets, const Listener& listener,
                std::uint64_t elapsedNanoseconds);
    /// Loudest first.
    [[nodiscard]] std::span<const AudibleSound> audible() const noexcept { return audible_; }

    /// Audio thread: audio::Mixer::render().
    void render(std::span<float> interleaved) noexcept { mixer_.render(interleaved); }

private:
    explicit AudioPlayer(audio::Mixer mixer) noexcept : mixer_(std::move(mixer)) {}

    struct Playing {
        AudibleSound state;
        std::optional<Vec3d> position; ///< Of a started sound.
        std::uint64_t startTick = 0;   ///< Of a started sound.
        std::shared_ptr<const audio::Sound> data;
        bool loop = false;
        std::optional<audio::VoiceId> voice;
    };

    void takeEvents(World& world);
    [[nodiscard]] std::shared_ptr<const audio::Sound> load(const AssetLibrary& assets,
                                                           const Guid& guid);
    void addSources(const World& world, const AssetLibrary& assets, const Listener& listener);
    void addStarted(const AssetLibrary& assets, const Listener& listener);
    /// Moves the voice of the source on to `next` when it can go on.
    void inherit(Playing& next);
    /// Starts the voice of `playing`, or keeps it where the sound is.
    void follow(Playing& playing);

    audio::Mixer mixer_;
    struct Loaded {
        Hash128 hash;                              ///< Of the artifact.
        std::shared_ptr<const audio::Sound> sound; ///< Null when it could not be read.
    };
    std::map<Guid, Loaded> loaded_;
    std::vector<Playing> playing_;
    std::vector<Playing> next_; ///< Of the update in progress.
    std::vector<AudibleSound> audible_;
    std::uint64_t tick_ = 0;    ///< Of the world at the last update.
    std::uint64_t stalled_ = 0; ///< Nanoseconds since it changed.
};

} // namespace kagami::runtime
