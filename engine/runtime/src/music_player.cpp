// SPDX-License-Identifier: Apache-2.0
#include "music_player.hpp"

#include <kagami/core/log.hpp>
#include <kagami/runtime/world.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <ranges>
#include <string_view>
#include <utility>
#include <variant>

namespace kagami::runtime {
namespace {

[[nodiscard]] double secondsBetween(std::uint64_t from, double to) noexcept {
    return std::max(to - static_cast<double>(from), 0.0) / World::kTicksPerSecond;
}

/// The part of a fade of `length` seconds that `seconds` cover, at most 1.
[[nodiscard]] float partOf(float length, float seconds) noexcept {
    return seconds < length ? seconds / length : 1.0F;
}

/// `value` moved towards `target` by `step` at most.
[[nodiscard]] float approach(float value, float target, float step) noexcept {
    return value + std::clamp(target - value, -step, step);
}

} // namespace

MusicPlayer::Piece MusicPlayer::load(SoundBank& bank, const AssetLibrary& assets,
                                     const Music& music) {
    Piece piece{.asset = music.asset, .startTick = music.startTick};
    const auto* content = std::get_if<MusicPiece>(&bank.get(assets, music.asset));
    if (content == nullptr) {
        logWarn("audio: {} is not music", toString(music.asset));
        return piece; // Silent, and not read again in every frame.
    }
    piece.barSeconds = content->barSeconds();
    piece.fade = content->fade;
    for (const MusicPiece::State& state : content->states) {
        if (auto sound = bank.sound(assets, state.sound); sound != nullptr) {
            piece.states.push_back({.name = state.name,
                                    .guid = state.sound,
                                    .sound = std::move(sound),
                                    .gain = state.gain});
        }
    }
    return piece;
}

void MusicPlayer::setLevels(Piece& piece, const Music& music, float elapsed) const {
    const auto indexOf = [&piece](std::string_view name) {
        return name.empty()
                   ? 0
                   : std::ranges::find(piece.states, name, &State::name) - piece.states.begin();
    };
    const auto selected = indexOf(textOf(music.state));
    if (std::string_view name = textOf(music.state); piece.selected != name) {
        piece.selected = name;
        if (std::cmp_equal(selected, piece.states.size())) {
            logWarn("audio: the music {} has no state '{}'", toString(music.asset), name);
        }
    }
    const double change =
        secondsBetween(music.startTick, static_cast<double>(music.changeTick)) / piece.barSeconds;
    // A change on a bar line does not wait for the next one.
    const double since = piece.time - (std::ceil(change - 1e-6) * piece.barSeconds);
    if (since < 0.0 && !fresh_) {
        return;
    }
    float step = partOf(piece.fade, elapsed);
    if (fresh_) { // As if the state before had been heard all the time.
        const auto previous = indexOf(textOf(music.previousState));
        for (std::size_t i = 0; i < piece.states.size(); ++i) {
            piece.states[i].level = std::cmp_equal(i, previous) ? 1.0F : 0.0F;
        }
        step = since < 0.0 ? 0.0F : partOf(piece.fade, static_cast<float>(since));
    }
    for (std::size_t i = 0; i < piece.states.size(); ++i) {
        float& level = piece.states[i].level;
        level = approach(level, std::cmp_equal(i, selected) ? 1.0F : 0.0F, step);
    }
}

void MusicPlayer::stop(audio::Mixer& mixer, Piece& piece) {
    for (const audio::VoiceId voice : std::exchange(piece.voices, {})) {
        mixer.stop(voice);
    }
}

void MusicPlayer::follow(audio::Mixer& mixer, Piece& piece, float gain) {
    if (piece.states.empty()) {
        return;
    }
    if (!piece.voices.empty()) {
        // They run in step, so the first one speaks for all: restarting some would break the phase.
        const audio::Sound& first = *piece.states.front().sound;
        const double length = static_cast<double>(first.frames) / audio::kSampleRate;
        const auto position = mixer.position(piece.voices.front());
        if (!position || std::abs(std::remainder(piece.time - *position, length)) > kMaxDrift) {
            stop(mixer, piece);
        }
    }
    const auto params = [gain](const State& state) {
        return audio::VoiceParams{.gain = state.gain * state.level * gain};
    };
    if (!piece.voices.empty()) {
        for (std::size_t i = 0; i < piece.states.size(); ++i) {
            mixer.set(piece.voices[i], params(piece.states[i]));
        }
        return;
    }
    std::vector<audio::VoiceStart> starts;
    starts.reserve(piece.states.size());
    for (const State& state : piece.states) {
        starts.push_back({.sound = state.sound,
                          .desc = {.startSeconds = piece.time < kMaxDrift ? 0.0 : piece.time,
                                   .loop = true,
                                   .spatial = false},
                          .params = params(state)});
    }
    if (auto voices = mixer.play(starts)) {
        piece.voices = std::move(*voices);
    }
    // Else voices are still fading out: again in the next frame.
}

void MusicPlayer::update(audio::Mixer& mixer, SoundBank& bank, const AssetLibrary& assets,
                         const Music& music, const Frame& frame) {
    if (fresh_ && leaving_) {
        stop(mixer, *leaving_);
        leaving_.reset();
    }
    if (current_ && (current_->asset != music.asset || current_->startTick != music.startTick)) {
        if (fresh_) {
            stop(mixer, *current_);
            current_.reset();
        } else {
            if (leaving_) {
                stop(mixer, *leaving_);
            }
            leaving_ = std::exchange(current_, std::nullopt);
        }
    }
    if (!current_ && !music.asset.isNull()) {
        current_ = load(bank, assets, music);
        fresh_ = true;
    }
    if (current_) {
        current_->time = secondsBetween(current_->startTick, frame.tick);
        setLevels(*current_, music, frame.elapsed);
        follow(mixer, *current_, frame.gain);
    }
    if (leaving_) {
        const float step = partOf(leaving_->fade, frame.elapsed);
        leaving_->time += static_cast<double>(frame.elapsed);
        for (State& state : leaving_->states) {
            state.level = approach(state.level, 0.0F, step);
        }
        if (std::ranges::all_of(leaving_->states,
                                [](const State& state) { return state.level == 0.0F; })) {
            stop(mixer, *leaving_);
            leaving_.reset();
        } else {
            follow(mixer, *leaving_, frame.gain);
        }
    }
    fresh_ = false;
}

void MusicPlayer::pause(audio::Mixer& mixer) {
    for (Piece* piece : {current_ ? &*current_ : nullptr, leaving_ ? &*leaving_ : nullptr}) {
        if (piece != nullptr) {
            stop(mixer, *piece);
        }
    }
}

std::size_t MusicPlayer::voiceCount() const noexcept {
    return (current_ ? current_->states.size() : 0) + (leaving_ ? leaving_->states.size() : 0);
}

void MusicPlayer::describe(std::vector<AudibleSound>& out, float gain) const {
    for (const Piece* piece : {current_ ? &*current_ : nullptr, leaving_ ? &*leaving_ : nullptr}) {
        if (piece == nullptr || piece->voices.empty()) {
            continue;
        }
        for (const State& state : piece->states) {
            const float loudness = state.gain * state.level * gain;
            if (loudness > 0.0F) {
                out.push_back({.sound = state.guid,
                               .time = piece->time,
                               .bus = AudioBus::Music,
                               .loudness = loudness,
                               .params = {.gain = loudness}});
            }
        }
    }
}

} // namespace kagami::runtime
