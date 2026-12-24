// SPDX-License-Identifier: Apache-2.0
#include "validation.hpp"

#include <kagami/audio/mixer.hpp>
#include <kagami/core/binary_io.hpp>
#include <kagami/runtime/sound_assets.hpp>
#include <kagami/runtime/world.hpp>

#include <algorithm>
#include <format>
#include <utility>

namespace kagami::runtime {
namespace {

constexpr std::uint32_t kCueMagic = 0x4555434B;   // "KCUE"
constexpr std::uint32_t kMusicMagic = 0x53554D4B; // "KMUS"
constexpr std::uint32_t kVersion = 1;             // Of both.
constexpr std::uint32_t kMaxInstances = 64;
constexpr std::uint32_t kMaxCooldown = 3600 * World::kTicksPerSecond;
constexpr float kMaxFade = 60.0F;

[[nodiscard]] std::unexpected<Error> invalid(std::string message) {
    return makeError(ErrorCode::InvalidArgument, std::move(message));
}

/// False for NaN.
[[nodiscard]] bool within(float v, float low, float high) noexcept {
    return v >= low && v <= high;
}

[[nodiscard]] bool validRange(const SoundCue::Range& range, float low, float high) noexcept {
    return within(range.low, low, high) && within(range.high, range.low, high);
}

void write(BinaryWriter& out, const Guid& guid) {
    out.u64(guid.high);
    out.u64(guid.low);
}

void read(BinaryReader& in, Guid& guid) {
    guid.high = in.u64();
    guid.low = in.u64();
}

/// Reads a count and then as many elements with `get`.
template <typename T, typename F>
void readAll(BinaryReader& in, std::vector<T>& items, const F& get) {
    const std::uint32_t count = in.u32();
    for (std::uint32_t i = 0; in.ok() && i < count; ++i) {
        get(items.emplace_back());
    }
}

} // namespace

const MusicPiece::State* MusicPiece::find(std::string_view name) const noexcept {
    const auto it = name.empty() ? states.begin() : std::ranges::find(states, name, &State::name);
    return it != states.end() ? &*it : nullptr;
}

Result<void> validateCue(const SoundCue& cue) {
    if (cue.variants.empty() || cue.variants.size() > kMaxCueVariants) {
        return invalid(std::format("a sound cue has 1 to {} variants", kMaxCueVariants));
    }
    if (!std::ranges::all_of(cue.variants, [](const SoundCue::Variant& variant) {
            return !variant.sound.isNull() && variant.weight > 0.0F && variant.weight <= 1000.0F;
        })) {
        return invalid("a variant has a sound and a weight above 0 and at most 1000");
    }
    if (!validRange(cue.gain, 0.0F, kMaxSoundGain) ||
        !validRange(cue.pitch, audio::kMinPitch, audio::kMaxPitch)) {
        return invalid("gain and pitch are ranges [low, high] within [0, 16] and [0.25, 4]");
    }
    if (!within(cue.minDistance, kMinSoundDistance, kMaxSoundDistance)) {
        return invalid("minDistance is within 0.01 and 10000 m");
    }
    if (cue.maxInstances > kMaxInstances || cue.cooldownTicks > kMaxCooldown) {
        return invalid(
            std::format("maxInstances is at most {}, cooldown at most 1 h", kMaxInstances));
    }
    return {};
}

std::vector<std::byte> writeCue(const SoundCue& cue) {
    BinaryWriter out;
    out.u32(kCueMagic);
    out.u32(kVersion);
    out.u32(static_cast<std::uint32_t>(cue.variants.size()));
    for (const SoundCue::Variant& variant : cue.variants) {
        write(out, variant.sound);
        out.f32(variant.weight);
    }
    out.f32(cue.gain.low);
    out.f32(cue.gain.high);
    out.f32(cue.pitch.low);
    out.f32(cue.pitch.high);
    out.u32(static_cast<std::uint32_t>(cue.bus));
    out.f32(cue.minDistance);
    out.u32(cue.maxInstances);
    out.u32(cue.cooldownTicks);
    return out.take();
}

Result<SoundCue> readCue(std::span<const std::byte> bytes) {
    BinaryReader in(bytes);
    const std::uint32_t magic = in.u32();
    if (magic != kCueMagic || in.u32() != kVersion) {
        return invalid("not a .kcue of this version (re-cook the source)");
    }
    SoundCue cue;
    readAll(in, cue.variants, [&in](SoundCue::Variant& variant) {
        read(in, variant.sound);
        variant.weight = in.f32();
    });
    cue.gain.low = in.f32();
    cue.gain.high = in.f32();
    cue.pitch.low = in.f32();
    cue.pitch.high = in.f32();
    const std::uint32_t bus = in.u32();
    cue.bus = static_cast<AudioBus>(bus);
    cue.minDistance = in.f32();
    cue.maxInstances = in.u32();
    cue.cooldownTicks = in.u32();
    if (!in.ok() || in.remaining() != 0 || bus > static_cast<std::uint32_t>(AudioBus::Ui)) {
        return invalid("corrupt .kcue");
    }
    return validateCue(cue).transform([&] { return std::move(cue); });
}

Result<void> validateMusicPiece(const MusicPiece& piece) {
    if (!within(piece.tempo, 20.0F, 400.0F) || piece.beatsPerBar == 0 || piece.beatsPerBar > 32) {
        return invalid("tempo is within 20 and 400 beats per minute, beatsPerBar within 1 and 32");
    }
    if (!within(piece.fade, 0.0F, kMaxFade)) {
        return invalid(std::format("fade is within 0 and {} s", kMaxFade));
    }
    if (piece.states.empty() || piece.states.size() > kMaxMusicStates) {
        return invalid(std::format("music has 1 to {} states", kMaxMusicStates));
    }
    for (const MusicPiece::State& state : piece.states) {
        if (!validMusicState(state.name) || state.name.empty() || state.sound.isNull() ||
            !within(state.gain, 0.0F, kMaxSoundGain)) {
            return invalid("a state has a name of 1 to 63 bytes, a sound and a gain within 0 and "
                           "16");
        }
        if (std::ranges::count(piece.states, state.name, &MusicPiece::State::name) != 1) {
            return invalid(std::format("two states are named '{}'", state.name));
        }
    }
    return {};
}

std::vector<std::byte> writeMusicPiece(const MusicPiece& piece) {
    BinaryWriter out;
    out.u32(kMusicMagic);
    out.u32(kVersion);
    out.f32(piece.tempo);
    out.u32(piece.beatsPerBar);
    out.f32(piece.fade);
    out.u32(static_cast<std::uint32_t>(piece.states.size()));
    for (const MusicPiece::State& state : piece.states) {
        out.string(state.name);
        write(out, state.sound);
        out.f32(state.gain);
    }
    return out.take();
}

Result<MusicPiece> readMusicPiece(std::span<const std::byte> bytes) {
    BinaryReader in(bytes);
    const std::uint32_t magic = in.u32();
    if (magic != kMusicMagic || in.u32() != kVersion) {
        return invalid("not a .kmusic of this version (re-cook the source)");
    }
    MusicPiece piece;
    piece.tempo = in.f32();
    piece.beatsPerBar = in.u32();
    piece.fade = in.f32();
    readAll(in, piece.states, [&in](MusicPiece::State& state) {
        state.name = in.string();
        read(in, state.sound);
        state.gain = in.f32();
    });
    if (!in.ok() || in.remaining() != 0) {
        return invalid("corrupt .kmusic");
    }
    return validateMusicPiece(piece).transform([&] { return std::move(piece); });
}

} // namespace kagami::runtime
