// SPDX-License-Identifier: Apache-2.0
#include <kagami/audio/reverb.hpp>
#include <kagami/core/log.hpp>
#include <kagami/runtime/audio_player.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <iterator>
#include <numeric>
#include <tuple>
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
/// A new voice waits this many updates for its acoustics, else it would start in the open.
constexpr std::uint32_t kMaxWait = rhi::kFramesInFlight + 1;
/// Marks the keys of started sounds; those of entities have it clear.
constexpr std::uint64_t kStartedKey = std::uint64_t{1} << 63U;
constexpr float kSourceRadius = 0.25F;
/// Sum of absolute differences between scaled energies that is worth a new response.
constexpr float kReverbChange = 0.1F;
static_assert(gpu::kAcousticBins * gpu::kAcousticBinSeconds * audio::kSampleRate <=
              audio::kMaxReverbFrames);
static_assert(std::tuple_size_v<renderer::BandValues> == audio::kBands);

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

/// Makes the impulse responses, one at a time.
struct AudioPlayer::Reverb {
    using Shape = std::array<renderer::BandValues, gpu::kAcousticBins>;

    JobSystem* jobs = nullptr;
    audio::ReverbShaper shaper;
    /// What the response in use was made from, scaled to the sum 1; all 0 without one.
    Shape used{};
    // Of the job while it runs.
    JobCounter running;
    audio::Mixer* mixer = nullptr;
    Shape next{};

    void make() {
        constexpr auto kBinFrames =
            static_cast<std::uint32_t>(gpu::kAcousticBinSeconds * audio::kSampleRate);
        const audio::ReverbResponse response = shaper.shape(next, kBinFrames);
        if (mixer->setReverb(response.left, response.right)) {
            used = next;
        }
    }
};

AudioPlayer::AudioPlayer(audio::Mixer mixer, JobSystem* jobs)
    : mixer_(std::move(mixer)), reverb_(std::make_unique<Reverb>()) {
    reverb_->jobs = jobs;
}

AudioPlayer::AudioPlayer(AudioPlayer&&) noexcept = default;
AudioPlayer& AudioPlayer::operator=(AudioPlayer&&) noexcept = default;

AudioPlayer::~AudioPlayer() {
    if (reverb_ != nullptr && reverb_->jobs != nullptr) {
        reverb_->jobs->wait(reverb_->running);
    }
}

Result<AudioPlayer> AudioPlayer::create(std::span<const std::byte> hrtf, JobSystem* jobs) {
    return audio::Mixer::create(hrtf).transform(
        [jobs](audio::Mixer&& mixer) { return AudioPlayer(std::move(mixer), jobs); });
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
                                        .key = kStartedKey | ++started_,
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
    const auto old = std::ranges::find(playing_, next.key, &Playing::key);
    if (old == playing_.end()) {
        return;
    }
    next.waited = old->waited;
    next.state.params.bandGains = old->state.params.bandGains;
    next.state.params.reverbSend = old->state.params.reverbSend;
    // The interpolated time falls back by up to a tick when the world pauses and goes on.
    const double jitter = 1.5 * next.state.params.pitch / World::kTicksPerSecond;
    if (old->data != next.data || old->loop != next.loop ||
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
        const bool placed =
            source->spatial != 0 && world.registry().get<Transform>(entity) != nullptr;
        Playing next{.state = {.source = entity,
                               .sound = source->sound,
                               .time = std::max(source->time - (behind * source->pitch), 0.0),
                               .params = {.gain = source->gain,
                                          .pitch = source->pitch,
                                          .minDistance = source->minDistance}},
                     .key = entity.packed(),
                     .position = placed ? std::optional(world.renderTransform(entity).position)
                                        : std::nullopt,
                     .data = load(assets, source->sound),
                     .loop = source->playback == Playback::Loop};
        if (next.data == nullptr || (!next.loop && next.state.time >= seconds(*next.data))) {
            continue;
        }
        place(next.state, next.position, listener);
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

void AudioPlayer::follow(Playing& playing, bool pending) {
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
    if (pending && playing.waited < kMaxWait) {
        ++playing.waited;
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

void AudioPlayer::updateReverb(const renderer::Acoustics& acoustics) {
    // Without a result the room before goes on.
    if (!acoustics.reflections || !reverb_->running.isDone()) {
        return;
    }
    Reverb::Shape shape = *acoustics.reflections;
    float total = 0.0F;
    for (const renderer::BandValues& bin : shape) {
        total = std::reduce(bin.begin(), bin.end(), total);
    }
    float change = 0.0F;
    for (std::size_t bin = 0; bin < shape.size(); ++bin) {
        for (std::size_t band = 0; band < audio::kBands; ++band) {
            float& energy = shape.at(bin).at(band);
            energy = total > 0.0F ? energy / total : 0.0F;
            change += std::abs(energy - reverb_->used.at(bin).at(band));
        }
    }
    if (change < kReverbChange) {
        return;
    }
    reverb_->mixer = &mixer_;
    reverb_->next = shape;
    if (reverb_->jobs == nullptr) {
        reverb_->make();
        return;
    }
    const Job job{.function = [](void* reverb) { static_cast<Reverb*>(reverb)->make(); },
                  .userData = reverb_.get()};
    reverb_->jobs->submit({&job, 1}, reverb_->running);
}

void AudioPlayer::update(World& world, const AssetLibrary& assets, const Listener& listener,
                         std::uint64_t elapsedNanoseconds, const renderer::Acoustics* acoustics) {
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
    acousticSources_.clear();
    for (Playing& playing : next_) {
        audio::VoiceParams& params = playing.state.params;
        const bool traced = playing.position && acousticSources_.size() < gpu::kMaxAcousticSources;
        if (traced) {
            acousticSources_.push_back({.key = playing.key,
                                        .position = *playing.position,
                                        .radius = std::min(kSourceRadius, params.minDistance),
                                        .entity = playing.state.source.isValid()
                                                      ? playing.state.source.index()
                                                      : renderer::kNoAcousticEntity,
                                        .gain = params.gain,
                                        .minDistance = params.minDistance});
        }
        bool pending = traced && acoustics != nullptr;
        if (pending) {
            const auto found = std::ranges::find(acoustics->sources, playing.key,
                                                 &renderer::AcousticSourceResult::key);
            if (found != acoustics->sources.end()) {
                params.bandGains = found->bandGains;
                params.reverbSend = found->reverbSend;
                pending = false;
            }
        }
        follow(playing, pending);
        if (playing.voice && mixer_.playing(*playing.voice)) {
            audible_.push_back(playing.state);
        }
    }
    playing_.swap(next_);
    if (acoustics != nullptr) {
        updateReverb(*acoustics);
    }
}

} // namespace kagami::runtime
