// SPDX-License-Identifier: Apache-2.0
#include "music_player.hpp"
#include "sound_bank.hpp"

#include <kagami/audio/reverb.hpp>
#include <kagami/core/random.hpp>
#include <kagami/runtime/audio_player.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <iterator>
#include <numeric>
#include <ranges>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>

namespace kagami::runtime {
namespace {

/// Sources fade out when the world has not ticked for this long: before their voices drift.
constexpr std::uint64_t kMaxStall = 50'000'000;
constexpr float kInaudible = 1.0e-4F; ///< -80 dB
/// Keeps two sounds of about the same loudness from taking the last voice in turns.
constexpr float kVoiceBonus = 1.1F;
/// A new voice waits this many updates for its acoustics, else it would start in the open.
constexpr std::uint32_t kMaxWait = rhi::kFramesInFlight + 1;
/// Marks the keys of started sounds; those of entities have it clear.
constexpr std::uint64_t kStartedKey = std::uint64_t{1} << 63U;
constexpr std::uint64_t kNoTick = ~std::uint64_t{0};
/// The shown time of a source falls back by up to a tick when the world pauses and goes on.
constexpr double kJitter = 1.5 * audio::kMaxPitch / World::kTicksPerSecond;
constexpr float kSourceRadius = 0.25F;
/// Seconds that music and ambience take to fall when something plays on the bus Voice, and to rise.
constexpr float kDuckSeconds = 0.2F;
constexpr float kUnduckSeconds = 0.6F;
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
    : mixer_(std::move(mixer)), bank_(std::make_unique<SoundBank>()),
      music_(std::make_unique<MusicPlayer>()), reverb_(std::make_unique<Reverb>()) {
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

void AudioPlayer::unload(const std::set<Guid>& keep) {
    bank_->retain(keep);
}

void AudioPlayer::takeEvents(World& world) {
    for (const SoundEvent& event : world.takeSoundEvents()) {
        std::visit(
            [this]<typename E>(const E& e) {
                if constexpr (std::is_same_v<E, SoundStart>) {
                    startNumber_ = e.tick == startTick_ ? startNumber_ + 1 : 0;
                    startTick_ = e.tick;
                    playing_.push_back(
                        {.state = {.bus = e.bus,
                                   .params = {.pitch = e.pitch, .minDistance = e.minDistance}},
                         .named = e.sound,
                         .gain = e.gain,
                         .key = kStartedKey | ++started_,
                         .position = e.position,
                         .startTick = e.tick,
                         .number = startNumber_});
                } else {
                    static_assert(std::is_same_v<E, SoundRewind>);
                    startTick_ = kNoTick;
                    std::erase_if(cueTicks_,
                                  [&](const auto& start) { return start.second >= e.tick; });
                    music_->rewind();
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

AudioPlayer::Take AudioPlayer::take(const AssetLibrary& assets, const Guid& named,
                                    std::uint64_t seed, std::uint64_t stream) {
    const auto* cue = std::get_if<SoundCue>(&bank_->get(assets, named));
    if (cue == nullptr) {
        return {.sound = named, .data = bank_->sound(assets, named)};
    }
    Pcg32 random(splitMix64(seed), stream);
    const auto within = [&random](const SoundCue::Range& range) {
        return std::lerp(range.low, range.high, random.nextFloat01());
    };
    float total = 0.0F;
    for (const SoundCue::Variant& variant : cue->variants) {
        total += variant.weight;
    }
    float left = random.nextFloat01() * total;
    // The last one takes what rounding leaves.
    const auto chosen = std::ranges::find_if(
        cue->variants.begin(), cue->variants.end() - 1,
        [&left](const SoundCue::Variant& variant) { return (left -= variant.weight) < 0.0F; });
    return {.sound = chosen->sound,
            .data = bank_->sound(assets, chosen->sound),
            .gain = within(cue->gain),
            .pitch = within(cue->pitch),
            .bus = cue->bus,
            .minDistance = cue->minDistance};
}

float AudioPlayer::gainOf(const World& world, AudioBus bus) const {
    const auto& mix = world.registry().resource<AudioMix>();
    const float ducked = 1.0F - (mix.duck * ducked_);
    const float effects = volumes_.master * volumes_.effects;
    switch (bus) {
    case AudioBus::Music:
        return mix.music * ducked * volumes_.master * volumes_.music;
    case AudioBus::Ambience:
        return mix.ambience * ducked * effects;
    case AudioBus::Effects:
        return mix.effects * effects;
    case AudioBus::Voice:
        return mix.voice * volumes_.master * volumes_.voice;
    case AudioBus::Ui:
        return mix.ui * effects;
    }
    return 1.0F;
}

void AudioPlayer::inherit(Playing& next) {
    const auto old = std::ranges::find(playing_, next.key, &Playing::key);
    if (old == playing_.end()) {
        return;
    }
    next.waited = old->waited;
    next.state.params.bandGains = old->state.params.bandGains;
    next.state.params.reverbSend = old->state.params.reverbSend;
    if (old->take.data != next.take.data || old->loop != next.loop ||
        old->state.spatial != next.state.spatial || next.sourceTime < old->sourceTime - kJitter) {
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
        const double time = std::max(source->time - (behind * source->pitch), 0.0);
        const auto old = std::ranges::find(playing_, entity.packed(), &Playing::key);
        const bool goesOn = old != playing_.end() && old->named == source->sound && old->take.bus &&
                            time >= old->sourceTime - kJitter;
        const auto ticks = static_cast<std::uint64_t>(
            std::llround(source->time * World::kTicksPerSecond / source->pitch));
        Take now = goesOn
                       ? old->take // Of a cue: whatever the pitch does, it stays with its choice.
                       : take(assets, source->sound, tick_ - ticks, entity.packed());
        const float pitch =
            std::clamp(source->pitch * now.pitch, audio::kMinPitch, audio::kMaxPitch);
        const bool placed =
            source->spatial != 0 && world.registry().get<Transform>(entity) != nullptr;
        Playing next{
            .state = {.source = entity,
                      .sound = now.sound,
                      .time = time * (pitch / source->pitch),
                      .bus = now.bus.value_or(source->bus),
                      .params = {.pitch = pitch,
                                 .minDistance = now.minDistance.value_or(source->minDistance)}},
            .named = source->sound,
            .take = std::move(now),
            .key = entity.packed(),
            .position =
                placed ? std::optional(world.renderTransform(entity).position) : std::nullopt,
            .sourceTime = time,
            .loop = source->playback == Playback::Loop};
        if (next.take.data == nullptr ||
            (!next.loop && next.state.time >= seconds(*next.take.data))) {
            continue;
        }
        next.state.params.gain = source->gain * next.take.gain * gainOf(world, next.state.bus);
        place(next.state, next.position, listener);
        inherit(next);
        next_.push_back(std::move(next));
    }
}

bool AudioPlayer::begin(const AssetLibrary& assets, Playing& started) {
    started.take = take(assets, started.named, started.startTick, started.number);
    if (started.take.data == nullptr) {
        return false;
    }
    AudibleSound& state = started.state;
    state.sound = started.take.sound;
    state.bus = started.take.bus.value_or(state.bus);
    state.params.pitch =
        std::clamp(state.params.pitch * started.take.pitch, audio::kMinPitch, audio::kMaxPitch);
    state.params.minDistance = started.take.minDistance.value_or(state.params.minDistance);
    started.gain *= started.take.gain;
    const auto* cue = std::get_if<SoundCue>(&bank_->get(assets, started.named));
    if (cue == nullptr) {
        return true;
    }
    const auto [last, first] = cueTicks_.try_emplace(started.named, started.startTick);
    if (!first && started.startTick < last->second + cue->cooldownTicks) {
        return false;
    }
    last->second = started.startTick;
    const auto same = [&started](const Playing& other) {
        return !other.state.source.isValid() && other.named == started.named;
    };
    if (cue->maxInstances > 0 &&
        std::cmp_greater_equal(std::ranges::count_if(next_, same), cue->maxInstances)) {
        auto playing = next_ | std::views::filter(same);
        const auto oldest = std::ranges::min_element(playing, {}, &Playing::key).base();
        if (oldest->voice) {
            mixer_.stop(*oldest->voice);
        }
        next_.erase(oldest);
    }
    return true;
}

void AudioPlayer::addStarted(const World& world, const AssetLibrary& assets,
                             const Listener& listener) {
    for (Playing& started : playing_) {
        if (started.state.source.isValid() ||
            (started.take.data == nullptr && !begin(assets, started)) ||
            (started.voice && !mixer_.playing(*started.voice))) {
            continue;
        }
        started.state.params.gain = started.gain * gainOf(world, started.state.bus);
        place(started.state, started.position, listener);
        next_.push_back(started);
        started.voice.reset();
    }
}

void AudioPlayer::follow(Playing& playing, bool pending) {
    const AudibleSound& state = playing.state;
    if (playing.voice && state.source.isValid()) {
        const double length = seconds(*playing.take.data);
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
    if (const auto voice = mixer_.play(playing.take.data, desc, state.params)) {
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
    const auto elapsed = static_cast<float>(static_cast<double>(elapsedNanoseconds) * 1.0e-9);
    const bool speech = std::ranges::contains(audible_, AudioBus::Voice, &AudibleSound::bus);
    ducked_ = std::clamp(ducked_ + (speech ? elapsed / kDuckSeconds : -elapsed / kUnduckSeconds),
                         0.0F, 1.0F);
    const float musicGain = gainOf(world, AudioBus::Music);
    next_.clear();
    if (stalled_ < kMaxStall) {
        addSources(world, assets, listener);
        music_->update(mixer_, *bank_, assets, world.registry().resource<Music>(),
                       {.tick = static_cast<double>(tick_) - 1.0 + world.interpolationAlpha(),
                        .elapsed = elapsed,
                        .gain = musicGain});
    } else {
        music_->pause(mixer_);
    }
    addStarted(world, assets, listener);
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
    const auto kept =
        std::min(std::distance(next_.begin(), silent),
                 static_cast<std::ptrdiff_t>(audio::kMaxVoices - music_->voiceCount()));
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
    music_->describe(audible_, musicGain);
    std::ranges::stable_sort(audible_, std::greater{}, &AudibleSound::loudness);
    if (acoustics != nullptr) {
        updateReverb(*acoustics);
    }
}

} // namespace kagami::runtime
