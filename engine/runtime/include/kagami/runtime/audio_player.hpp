// SPDX-License-Identifier: Apache-2.0
#pragma once

// Plays the sounds of a World (docs/audio.md §6, docs/gameplay.md §8): each frame it compares the
// AudioSource components, the sounds that scripts and sequences started and the music with the
// voices of the mixer.

#include <kagami/audio/mixer.hpp>
#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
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
#include <set>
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
    Entity source;     ///< Invalid for a started sound and for music.
    Guid sound;        ///< Of a cue: the variant.
    double time = 0.0; ///< Seconds into the sound, over all loops; not of a started sound.
    AudioBus bus = AudioBus::Effects;
    bool spatial = false;
    float loudness = 0.0F; ///< Gain with that of the bus and the distance attenuation.
    audio::VoiceParams params;
};

/// The taste of the player, on top of AudioMix, which belongs to the world and its scripts.
struct Volumes {
    float master = 1.0F;
    float music = 1.0F;
    float effects = 1.0F; ///< Also ambience and the UI.
    float voice = 1.0F;
    friend bool operator==(const Volumes&, const Volumes&) = default;
};

class MusicPlayer;
class SoundBank;

class AudioPlayer {
public:
    /// `hrtf`: a .khrtf, read before this returns. `jobs`: makes the impulse responses, inline
    /// without one; outlives the player.
    [[nodiscard]] static Result<AudioPlayer> create(std::span<const std::byte> hrtf,
                                                    JobSystem* jobs = nullptr);
    ~AudioPlayer();
    /// Not after the first update(): a job may be using the player.
    AudioPlayer(AudioPlayer&&) noexcept;
    AudioPlayer& operator=(AudioPlayer&&) = delete;
    AudioPlayer(const AudioPlayer&) = delete;
    AudioPlayer& operator=(const AudioPlayer&) = delete;

    /// Once per frame, `elapsedNanoseconds` after the last. Reads sounds that play for the first
    /// time from disk. `acoustics`: what the renderer found out about the acousticSources() of
    /// earlier updates; null without a renderer: then nothing muffles or reverberates.
    void update(World& world, const AssetLibrary& assets, const Listener& listener,
                std::uint64_t elapsedNanoseconds, const renderer::Acoustics* acoustics = nullptr);
    /// Between two updates: releases the sounds, cues and music that are not in `keep`
    /// (AssetLibrary::reach()) once nothing plays them.
    void unload(const std::set<Guid>& keep);
    /// From the next update().
    void setVolumes(const Volumes& volumes) noexcept { volumes_ = volumes; }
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

    /// What a sound or sound cue sounds like this time.
    struct Take {
        Guid sound;
        std::shared_ptr<const audio::Sound> data; ///< Null: nothing.
        float gain = 1.0F;                        ///< Multiplies, like pitch.
        float pitch = 1.0F;
        // Of a cue:
        std::optional<AudioBus> bus;
        std::optional<float> minDistance;
    };

    struct Playing {
        AudibleSound state;
        Guid named;                    ///< What was asked for: a sound or a cue.
        Take take;                     ///< Of a started sound: without data until its first update.
        float gain = 1.0F;             ///< Without that of the bus.
        std::uint64_t key = 0;         ///< AcousticSourceDesc::key.
        std::optional<Vec3d> position; ///< Of a spatial sound.
        std::uint64_t startTick = 0;   ///< Of a started sound.
        std::uint32_t number = 0;      ///< Among those that started in its tick.
        double sourceTime = 0.0;       ///< AudioSource::time as shown.
        bool loop = false;
        std::optional<audio::VoiceId> voice;
        std::uint32_t waited = 0; ///< Updates without a voice, for its acoustics.
    };

    void takeEvents(World& world);
    /// The same for the same start: `seed` and `stream` tell starts apart.
    [[nodiscard]] Take take(const AssetLibrary& assets, const Guid& named, std::uint64_t seed,
                            std::uint64_t stream);
    /// Prepares a started sound. False when it cannot be read or its cue drops it.
    [[nodiscard]] bool begin(const AssetLibrary& assets, Playing& started);
    [[nodiscard]] float gainOf(const World& world, AudioBus bus) const;
    void addSources(const World& world, const AssetLibrary& assets, const Listener& listener);
    void addStarted(const World& world, const AssetLibrary& assets, const Listener& listener);
    /// Moves the acoustics of the source on to `next`, and its voice when it can go on.
    void inherit(Playing& next);
    /// Makes a new response once what the room returns has changed.
    void updateReverb(const renderer::Acoustics& acoustics);
    /// Starts the voice of `playing`, or keeps it where the sound is. `pending`: its acoustics are
    /// on the way.
    void follow(Playing& playing, bool pending);

    audio::Mixer mixer_;
    std::unique_ptr<SoundBank> bank_;
    std::unique_ptr<MusicPlayer> music_;
    std::vector<Playing> playing_;
    std::vector<Playing> next_; ///< Of the update in progress.
    std::vector<AudibleSound> audible_;
    std::vector<renderer::AcousticSourceDesc> acousticSources_;
    std::unique_ptr<Reverb> reverb_;
    std::uint64_t started_ = 0;     ///< Sounds that scripts and sequences started, for their keys.
    std::uint64_t startTick_ = 0;   ///< Of the last of them,
    std::uint32_t startNumber_ = 0; ///< and how many that tick had.
    std::map<Guid, std::uint64_t> cueTicks_; ///< The last start of each cue.
    Volumes volumes_;
    float ducked_ = 0.0F;       ///< How far music and ambience have fallen, in [0, 1].
    std::uint64_t tick_ = 0;    ///< Of the world at the last update.
    std::uint64_t stalled_ = 0; ///< Nanoseconds since it changed.
};

} // namespace kagami::runtime
