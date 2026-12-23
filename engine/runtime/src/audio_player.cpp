// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/log.hpp>
#include <kagami/runtime/audio_player.hpp>

#include <algorithm>
#include <cmath>
#include <functional>
#include <iterator>
#include <type_traits>
#include <variant>

namespace kagami::runtime {
namespace {

/// How far a voice may be from its source, in seconds. Covers the time until the audio thread
/// starts it (up to 50 ms with ALSA, 21 ms more for Opus) and the jitter of frames; a voice that
/// starts anew is always well within it.
constexpr double kMaxDrift = 0.1;
/// Sources fade out when the world has not ticked for this long: before their voices drift.
constexpr std::uint64_t kMaxStall = 50'000'000;
constexpr float kInaudible = 1.0e-4F; ///< -80 dB
/// Keeps two sounds of about the same loudness from taking the last voice in turns.
constexpr float kVoiceBonus = 1.1F;

[[nodiscard]] double seconds(const audio::Sound& sound) {
    return static_cast<double>(sound.frames) / audio::kSampleRate;
}

/// Fills the place and loudness of `state`. No position: at the ears.
void place(AudibleSound& state, const std::optional<Vec3d>& position, const Listener& listener) {
    state.spatial = position.has_value();
    state.loudness = state.params.gain;
    if (!position) {
        return;
    }
    const Vec3d& ears = listener.position;
    const Vec3 offset{static_cast<float>(position->x - ears.x),
                      static_cast<float>(position->y - ears.y),
                      static_cast<float>(position->z - ears.z)};
    state.params.position = rotate(conjugate(listener.rotation), offset);
    state.loudness *= state.params.minDistance / std::max(length(offset), state.params.minDistance);
}

} // namespace

Result<AudioPlayer> AudioPlayer::create(std::span<const std::byte> hrtf) {
    return audio::Mixer::create(hrtf).transform(
        [](audio::Mixer&& mixer) { return AudioPlayer(std::move(mixer)); });
}

void AudioPlayer::takeEvents(World& world) {
    for (const SoundEvent& event : world.takeSoundEvents()) {
        std::visit(
            [this]<typename E>(const E& e) {
                if constexpr (std::is_same_v<E, SoundStart>) {
                    playing_.push_back({.state = {.sound = e.sound,
                                                  .params = {.gain = e.gain,
                                                             .pitch = e.pitch,
                                                             .minDistance = e.minDistance}},
                                        .position = e.position,
                                        .startTick = e.tick});
                } else {
                    static_assert(std::is_same_v<E, SoundRewind>);
                    std::erase_if(playing_, [&](const Playing& playing) {
                        const bool undone =
                            !playing.state.source.isValid() && playing.startTick >= e.tick;
                        if (undone && playing.voice) {
                            mixer_.stop(*playing.voice);
                        }
                        return undone;
                    });
                }
            },
            event);
    }
}

std::shared_ptr<const audio::Sound> AudioPlayer::load(const AssetLibrary& assets,
                                                      const Guid& guid) {
    const cooked::ManifestEntry* entry = assets.manifest().find(guid);
    const Hash128 hash = entry != nullptr ? Manifest::hashOf(*entry) : Hash128{};
    const auto [found, added] = loaded_.try_emplace(guid);
    if (added || found->second.hash != hash) {
        auto sound = assets.loadSound(guid);
        if (!sound) {
            logWarn("audio: {}", sound.error().message);
        }
        found->second = {.hash = hash, .sound = std::move(sound).value_or(nullptr)};
    }
    return found->second.sound;
}

void AudioPlayer::inherit(Playing& next) {
    const auto old = std::ranges::find_if(playing_, [&](const Playing& playing) {
        return playing.state.source == next.state.source && playing.voice.has_value();
    });
    // The interpolated time falls back by up to a tick when the world pauses and goes on.
    const double jitter = 1.5 * next.state.params.pitch / World::kTicksPerSecond;
    if (old == playing_.end() || old->data != next.data || old->loop != next.loop ||
        old->state.spatial != next.state.spatial ||
        next.state.time < old->state.time - jitter) { // sought backwards
        return;
    }
    next.voice = std::exchange(old->voice, std::nullopt);
}

void AudioPlayer::addSources(const World& world, const AssetLibrary& assets,
                             const Listener& listener) {
    // Seconds since the state that the tick left.
    const double behind = (1.0 - world.interpolationAlpha()) / World::kTicksPerSecond;
    for (const Entity entity : world.registry().entities()) {
        const auto* source = world.registry().get<AudioSource>(entity);
        if (source == nullptr || source->playing == 0 || source->sound.isNull()) {
            continue;
        }
        Playing next{.state = {.source = entity,
                               .sound = source->sound,
                               .time = std::max(source->time - (behind * source->pitch), 0.0),
                               .params = {.gain = source->gain,
                                          .pitch = source->pitch,
                                          .minDistance = source->minDistance}},
                     .data = load(assets, source->sound),
                     .loop = source->playback == Playback::Loop};
        if (next.data == nullptr || (!next.loop && next.state.time >= seconds(*next.data))) {
            continue;
        }
        const bool placed =
            source->spatial != 0 && world.registry().get<Transform>(entity) != nullptr;
        place(next.state,
              placed ? std::optional(world.renderTransform(entity).position) : std::nullopt,
              listener);
        inherit(next);
        next_.push_back(std::move(next));
    }
}

void AudioPlayer::addStarted(const AssetLibrary& assets, const Listener& listener) {
    for (Playing& started : playing_) {
        if (started.state.source.isValid()) {
            continue;
        }
        if (started.data == nullptr) {
            started.data = load(assets, started.state.sound);
        }
        if (started.data == nullptr || (started.voice && !mixer_.playing(*started.voice))) {
            continue;
        }
        place(started.state, started.position, listener);
        next_.push_back(started);
        started.voice.reset();
    }
}

void AudioPlayer::follow(Playing& playing) {
    const AudibleSound& state = playing.state;
    if (playing.voice && state.source.isValid()) {
        const double length = seconds(*playing.data);
        double drift = state.time - mixer_.position(*playing.voice).value_or(length);
        if (playing.loop) {
            drift = std::remainder(drift, length);
        }
        if (std::abs(drift) > kMaxDrift) {
            mixer_.stop(*playing.voice);
            playing.voice.reset();
        }
    }
    if (playing.voice) {
        mixer_.set(*playing.voice, state.params);
        return;
    }
    // A sound that just began keeps its attack.
    const audio::PlayDesc desc{.startSeconds = state.time < kMaxDrift ? 0.0 : state.time,
                               .loop = playing.loop,
                               .spatial = state.spatial};
    if (const auto voice = mixer_.play(playing.data, desc, state.params)) {
        playing.voice = *voice;
    }
    // Else voices are still fading out: again in the next frame.
}

void AudioPlayer::update(World& world, const AssetLibrary& assets, const Listener& listener,
                         std::uint64_t elapsedNanoseconds) {
    takeEvents(world);
    stalled_ = world.tickIndex() == tick_ ? stalled_ + elapsedNanoseconds : 0;
    tick_ = world.tickIndex();
    next_.clear();
    if (stalled_ < kMaxStall) {
        addSources(world, assets, listener);
    }
    addStarted(assets, listener);
    std::ranges::stable_sort(next_, std::greater{}, [](const Playing& playing) {
        return playing.state.loudness * (playing.voice ? kVoiceBonus : 1.0F);
    });
    const auto stop = [this](const Playing& playing) {
        if (playing.voice) {
            mixer_.stop(*playing.voice);
        }
    };
    std::ranges::for_each(playing_, stop); // Whose voices nothing took over.
    const auto silent = std::ranges::find_if(
        next_, [](const Playing& playing) { return playing.state.loudness < kInaudible; });
    const auto kept = std::min(std::distance(next_.begin(), silent),
                               static_cast<std::ptrdiff_t>(audio::kMaxVoices));
    std::ranges::for_each(next_.begin() + kept, next_.end(), stop);
    next_.erase(next_.begin() + kept, next_.end());
    audible_.clear();
    for (Playing& playing : next_) {
        follow(playing);
        if (playing.voice && mixer_.playing(*playing.voice)) {
            audible_.push_back(playing.state);
        }
    }
    playing_.swap(next_);
}

} // namespace kagami::runtime
