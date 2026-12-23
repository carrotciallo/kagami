// SPDX-License-Identifier: Apache-2.0
#include "exchange.hpp"
#include "limiter.hpp"
#include "spatial.hpp"

#include <kagami/audio/mixer.hpp>
#include <kagami/core/assert.hpp>

#include <xmmintrin.h>

#include <algorithm>
#include <cmath>
#include <optional>
#include <utility>

namespace kagami::audio {
namespace {

constexpr float kBlockLength = static_cast<float>(kBlockFrames);
/// The part of the way to its target that a gain has left after a block: exp(-0.8), or 5 % after
/// 20 ms.
constexpr float kSmoothing = 0.449329F;
/// What air absorbs per metre, by band.
constexpr std::array<float, kBands> kAirAbsorption{0.0002F, 0.0017F, 0.0182F};
constexpr float kMinBandGain = 1.0F / 16.0F;
/// Blocks after the last input until the filters of a voice are silent.
constexpr std::uint32_t kTailBlocks = 2;
constexpr std::uint32_t kSlotBits = 6;
static_assert(kMaxVoices == 1U << kSlotBits);

struct Command {
    enum class Kind : std::uint8_t { Start, Stop };
    Kind kind = Kind::Start;
    std::uint32_t slot = 0;
    VoiceId id{};
    const Sound* sound = nullptr;
    PlayDesc desc;
};

/// Flushes denormals to zero while it lives: tails would otherwise slow the filters down.
class FlushDenormals {
public:
    FlushDenormals() noexcept : saved_(_mm_getcsr()) { _mm_setcsr(saved_ | kFlushAndZero); }
    ~FlushDenormals() { _mm_setcsr(saved_); }
    FlushDenormals(const FlushDenormals&) = delete;
    FlushDenormals& operator=(const FlushDenormals&) = delete;
    FlushDenormals(FlushDenormals&&) = delete;
    FlushDenormals& operator=(FlushDenormals&&) = delete;

private:
    static constexpr unsigned int kFlushAndZero = 0x8040;
    unsigned int saved_;
};

/// A value that moves towards its target, linearly within a block.
struct Smoothed {
    float from = 0.0F;
    float to = 0.0F;

    void start(float value) noexcept { from = to = value; }
    void next(float target) noexcept {
        from = to;
        to = target + ((to - target) * kSmoothing);
    }
    void fadeOut() noexcept {
        from = to;
        to = 0.0F;
    }
    [[nodiscard]] float at(std::uint32_t frame) const noexcept {
        return from + ((to - from) * (static_cast<float>(frame) / kBlockLength));
    }
};

/// The state of a voice on the audio thread.
struct Voice {
    enum class Phase : std::uint8_t { Free, Starting, Playing, Stopping, Tail };

    explicit Voice(const Hrtf& hrtf) : filter(hrtf) {}

    Phase phase = Phase::Free;
    VoiceId id{};
    const Sound* sound = nullptr;
    PlayDesc desc;
    double position = 0.0; ///< In frames of the sound.
    std::uint32_t tailBlocks = 0;
    Smoothed pitch;
    Smoothed gain;
    Smoothed send;
    SpatialFilter filter;
};

/// Where a spatial voice is heard and how strong each path is.
struct Placement {
    Vec3 direction{0.0F, 0.0F, -1.0F};
    std::array<float, kBands> bandGains{};
    float gain = 0.0F;
};

[[nodiscard]] Placement place(const VoiceParams& params) noexcept {
    Placement placement;
    const float distance = length(params.position);
    if (distance > 1.0e-4F) {
        placement.direction = params.position * (1.0F / distance);
    }
    float loudest = 0.0F;
    for (std::uint32_t band = 0; band < kBands; ++band) {
        placement.bandGains.at(band) =
            params.bandGains.at(band) * std::exp(-kAirAbsorption.at(band) * distance);
        loudest = std::max(loudest, placement.bandGains.at(band));
    }
    // The equalizer only shapes: the loudest band moves into the gain.
    for (float& gain : placement.bandGains) {
        gain = loudest > 0.0F ? std::max(gain / loudest, kMinBandGain) : 1.0F;
    }
    placement.gain =
        params.gain * loudest * params.minDistance / std::max(distance, params.minDistance);
    return placement;
}

/// Reads the block of `voice` at its pitch, interpolated with a Catmull-Rom spline, and advances
/// it. True when a sound that does not loop ended.
[[nodiscard]] bool readBlock(Voice& voice, StereoBlock& out) noexcept {
    const Sound& sound = *voice.sound;
    const auto frames = static_cast<std::int64_t>(sound.frames());
    const std::uint32_t channels = sound.channels;
    const auto sample = [&](std::int64_t frame, std::uint32_t channel) {
        if (voice.desc.loop) {
            frame %= frames;
            frame += frame < 0 ? frames : 0;
        } else if (frame < 0 || frame >= frames) {
            return 0.0F;
        }
        constexpr float kScale = 1.0F / 32768.0F;
        return kScale * static_cast<float>(
                            sound.samples[(static_cast<std::size_t>(frame) * channels) + channel]);
    };
    for (std::uint32_t i = 0; i < kBlockFrames; ++i) {
        const auto base = static_cast<std::int64_t>(voice.position);
        const auto t = static_cast<float>(voice.position - static_cast<double>(base));
        for (std::uint32_t channel = 0; channel < channels; ++channel) {
            const float a = sample(base - 1, channel);
            const float b = sample(base, channel);
            const float c = sample(base + 1, channel);
            const float d = sample(base + 2, channel);
            const float slope = c - a;
            const float square = (2.0F * a) - (5.0F * b) + (4.0F * c) - d;
            const float cube = (3.0F * (b - c)) + d - a;
            out.at(channel).samples.at(i) = b + (0.5F * t * (slope + (t * (square + (t * cube)))));
        }
        voice.position += static_cast<double>(voice.pitch.at(i));
        if (voice.desc.loop && voice.position >= static_cast<double>(frames)) {
            voice.position = std::fmod(voice.position, static_cast<double>(frames));
        }
    }
    return !voice.desc.loop && voice.position >= static_cast<double>(frames);
}

/// Moves `voice` on by a block: its smoothed values, and the samples of its sound into `out`, which
/// stays silent in the tail.
void advance(Voice& voice, float pitch, float gain, float send, StereoBlock& out) noexcept {
    switch (voice.phase) {
    case Voice::Phase::Starting:
        voice.pitch.start(pitch);
        // A sound keeps its own attack; one entered in the middle fades in.
        voice.gain.start(voice.position > 0.0 ? 0.0F : gain);
        voice.send.start(voice.position > 0.0 ? 0.0F : send);
        voice.phase = Voice::Phase::Playing;
        [[fallthrough]];
    case Voice::Phase::Playing:
        voice.pitch.next(pitch);
        voice.gain.next(gain);
        voice.send.next(send);
        if (readBlock(voice, out)) {
            voice.phase = Voice::Phase::Tail;
        }
        return;
    case Voice::Phase::Stopping:
        voice.pitch.next(pitch);
        voice.gain.fadeOut();
        voice.send.fadeOut();
        static_cast<void>(readBlock(voice, out));
        voice.phase = Voice::Phase::Tail;
        return;
    case Voice::Phase::Tail:
        ++voice.tailBlocks;
        return;
    case Voice::Phase::Free:
        return;
    }
}

void add(const StereoBlock& block, StereoBlock& mix) noexcept {
    for (std::uint32_t ear = 0; ear < 2; ++ear) {
        for (std::uint32_t i = 0; i < kBlockFrames; ++i) {
            mix.at(ear).samples.at(i) += block.at(ear).samples.at(i);
        }
    }
}

} // namespace

struct Mixer::Impl {
    explicit Impl(Hrtf loaded) : hrtf(std::move(loaded)) {
        voices.reserve(kMaxVoices);
        for (std::uint32_t i = 0; i < kMaxVoices; ++i) {
            voices.emplace_back(hrtf);
        }
    }

    struct Slot {
        VoiceId id{};
        std::shared_ptr<const Sound> sound; ///< Null: free.
        bool stopping = false;
    };

    // Shared. Between two blocks a voice can end by itself, be stopped too late, start again and be
    // stopped: three commands per voice at most.
    Ring<Command, 4 * kMaxVoices> commands;
    Ring<std::uint32_t, kMaxVoices> ended;
    std::array<Latest<VoiceParams>, kMaxVoices> params;
    Convolver reverb;

    // Control side.
    std::array<Slot, kMaxVoices> slots;
    std::uint64_t played = 0;

    // Audio thread.
    Hrtf hrtf;
    std::vector<Voice> voices;
    std::uint32_t outputRead = kBlockFrames;
    StereoBlock output;
    Limiter limiter;

    [[nodiscard]] Slot* find(VoiceId voice) {
        while (const std::optional<std::uint32_t> slot = ended.pop()) {
            slots.at(*slot) = {};
        }
        Slot& slot = slots.at(std::to_underlying(voice) % kMaxVoices);
        return slot.sound != nullptr && slot.id == voice ? &slot : nullptr;
    }

    void takeCommands() noexcept;
    void renderVoice(std::uint32_t slot, Channel& send, StereoBlock& mix) noexcept;
    void renderBlock() noexcept;
};

void Mixer::Impl::takeCommands() noexcept {
    while (const std::optional<Command> command = commands.pop()) {
        Voice& voice = voices[command->slot];
        switch (command->kind) {
        case Command::Kind::Start:
            voice.phase = Voice::Phase::Starting;
            voice.id = command->id;
            voice.sound = command->sound;
            voice.desc = command->desc;
            voice.position = command->desc.startSeconds * kSampleRate;
            if (voice.desc.loop) {
                voice.position =
                    std::fmod(voice.position, static_cast<double>(voice.sound->frames()));
            }
            voice.tailBlocks = 0;
            voice.filter.reset();
            break;
        case Command::Kind::Stop:
            // The voice may have ended by itself in the meantime.
            if (voice.id != command->id) {
                break;
            }
            if (voice.phase == Voice::Phase::Playing) {
                voice.phase = Voice::Phase::Stopping;
            } else if (voice.phase == Voice::Phase::Starting) {
                voice.phase = Voice::Phase::Tail; // never heard
            }
            break;
        }
    }
}

void Mixer::Impl::renderVoice(std::uint32_t slot, Channel& send, StereoBlock& mix) noexcept {
    Voice& voice = voices[slot];
    const VoiceParams& target = params.at(slot).read();
    if (voice.desc.spatial) {
        const Placement placement = place(target);
        StereoBlock block;
        advance(voice, target.pitch, placement.gain, target.gain * target.reverbSend, block);
        Channel mono;
        const Channel& second = block.at(voice.sound->channels - 1);
        for (std::uint32_t i = 0; i < kBlockFrames; ++i) {
            const float value = 0.5F * (block[0].samples.at(i) + second.samples.at(i));
            send.samples.at(i) += value * voice.send.at(i);
            mono.samples.at(i) = value * voice.gain.at(i);
        }
        voice.filter.process(hrtf, placement.bandGains, placement.direction, mono, block);
        add(block, mix);
    } else {
        StereoBlock block;
        advance(voice, target.pitch, target.gain, 0.0F, block);
        for (std::uint32_t ear = 0; ear < 2; ++ear) {
            const Channel& source = block.at(std::min(ear, voice.sound->channels - 1));
            for (std::uint32_t i = 0; i < kBlockFrames; ++i) {
                mix.at(ear).samples.at(i) += source.samples.at(i) * voice.gain.at(i);
            }
        }
    }
    if (voice.phase == Voice::Phase::Tail &&
        (!voice.desc.spatial || voice.tailBlocks == kTailBlocks)) {
        voice.phase = Voice::Phase::Free;
        voice.sound = nullptr;
        ended.push(slot);
    }
}

void Mixer::Impl::renderBlock() noexcept {
    takeCommands();
    Channel send;
    StereoBlock mix;
    for (std::uint32_t slot = 0; slot < kMaxVoices; ++slot) {
        if (voices[slot].phase != Voice::Phase::Free) {
            renderVoice(slot, send, mix);
        }
    }
    StereoBlock wet;
    reverb.process(send, wet);
    add(wet, mix);
    limiter.process(mix, output);
}

Mixer::Mixer(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
Mixer::~Mixer() = default;
Mixer::Mixer(Mixer&&) noexcept = default;
Mixer& Mixer::operator=(Mixer&&) noexcept = default;

Result<Mixer> Mixer::create(std::span<const std::byte> hrtf) {
    Result<Hrtf> loaded = Hrtf::load(hrtf);
    if (!loaded) {
        return std::unexpected(loaded.error());
    }
    return Mixer(std::make_unique<Impl>(std::move(*loaded)));
}

Result<VoiceId> Mixer::play(std::shared_ptr<const Sound> sound, const PlayDesc& desc,
                            const VoiceParams& params) {
    KAGAMI_ASSERT(sound != nullptr && (sound->channels == 1 || sound->channels == 2) &&
                      sound->frames() > 0,
                  "a sound has one or two channels and is not empty");
    Impl& d = *impl_;
    static_cast<void>(d.find({})); // frees the voices that ended
    const auto slot = static_cast<std::uint32_t>(
        std::ranges::find(d.slots, nullptr, &Impl::Slot::sound) - d.slots.begin());
    if (slot == kMaxVoices) {
        return makeError(ErrorCode::OutOfMemory, "every voice is in use");
    }
    const VoiceId id{(++d.played << kSlotBits) | slot};
    d.params.at(slot).write(params);
    d.commands.push(
        {.kind = Command::Kind::Start, .slot = slot, .id = id, .sound = sound.get(), .desc = desc});
    d.slots.at(slot) = {.id = id, .sound = std::move(sound)};
    return id;
}

void Mixer::set(VoiceId voice, const VoiceParams& params) {
    if (impl_->find(voice) != nullptr) {
        impl_->params.at(std::to_underlying(voice) % kMaxVoices).write(params);
    }
}

void Mixer::stop(VoiceId voice) {
    Impl::Slot* slot = impl_->find(voice);
    if (slot == nullptr || slot->stopping) {
        return;
    }
    slot->stopping = true;
    impl_->commands.push(
        {.kind = Command::Kind::Stop,
         .slot = static_cast<std::uint32_t>(std::to_underlying(voice) % kMaxVoices),
         .id = voice});
}

bool Mixer::playing(VoiceId voice) {
    return impl_->find(voice) != nullptr;
}

bool Mixer::setReverb(std::span<const float> left, std::span<const float> right) {
    return impl_->reverb.setResponse(left, right);
}

void Mixer::render(std::span<float> interleaved) noexcept {
    KAGAMI_ASSERT(interleaved.size() % 2 == 0, "stereo frames");
    const FlushDenormals flush;
    Impl& d = *impl_;
    for (std::size_t i = 0; i < interleaved.size(); i += 2) {
        if (d.outputRead == kBlockFrames) {
            d.renderBlock();
            d.outputRead = 0;
        }
        interleaved[i] = d.output[0].samples.at(d.outputRead);
        interleaved[i + 1] = d.output[1].samples.at(d.outputRead);
        ++d.outputRead;
    }
}

} // namespace kagami::audio
