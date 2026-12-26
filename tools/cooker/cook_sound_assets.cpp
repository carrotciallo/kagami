// SPDX-License-Identifier: Apache-2.0
#include "cook_sound_assets.hpp"

#include <kagami/runtime/world.hpp>

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace kagami::cooker {
namespace {

using runtime::MusicPiece;
using runtime::SoundCue;

[[nodiscard]] SoundCue::Range rangeOf(Members& m, const char* key) {
    const auto [low, high] = m.numbers<2>(key, {1.0F, 1.0F});
    return {.low = low, .high = high};
}

/// The member "sound", or an error.
[[nodiscard]] Guid soundOf(Members& m) {
    const std::optional<Guid> guid = parseGuid(m.text("sound"));
    if (!guid && !m.error) {
        m.error = std::format("{}.sound: expected a GUID", m.path);
    }
    return guid.value_or(Guid{});
}

/// A count or a duration, in whole units; what does not fit becomes the largest value, which the
/// validation refuses.
[[nodiscard]] std::uint32_t whole(float value) {
    return value >= 0.0F && value < 4.0e9F ? static_cast<std::uint32_t>(std::llround(value))
                                           : ~std::uint32_t{0};
}

template <typename T>
[[nodiscard]] std::vector<Guid> soundsOf(const std::vector<T>& items) {
    std::vector<Guid> out;
    out.reserve(items.size());
    for (const T& item : items) {
        out.push_back(item.sound);
    }
    std::ranges::sort(out);
    out.erase(std::ranges::unique(out).begin(), out.end());
    return out;
}

} // namespace

runtime::AudioBus busOf(Members& m) {
    const std::string_view name = m.text("bus");
    if (name.empty()) {
        return runtime::AudioBus::Effects;
    }
    const auto values = runtime::reflection::kAudioBusEnum.values;
    const auto found = std::ranges::find(values, name, &reflect::EnumValue::name);
    if (found == values.end()) {
        if (!m.error) {
            m.error = std::format("{}.bus: no bus '{}'", m.path, name);
        }
        return runtime::AudioBus::Effects;
    }
    return static_cast<runtime::AudioBus>(found->value);
}

Result<SoundCue> parseCue(const yyjson_val* json) {
    Members m(json, "sound",
              {"variants", "gain", "pitch", "bus", "minDistance", "maxInstances", "cooldown"});
    SoundCue cue{.gain = rangeOf(m, "gain"),
                 .pitch = rangeOf(m, "pitch"),
                 .bus = busOf(m),
                 .minDistance = m.number("minDistance", 1.0F),
                 .maxInstances = whole(m.number("maxInstances", 0.0F)),
                 .cooldownTicks = whole(m.number("cooldown", 0.0F) *
                                        static_cast<float>(runtime::World::kTicksPerSecond))};
    return m.result()
        .and_then([&] {
            return eachOf(json, "variants", "", [&](const yyjson_val* item, std::string path) {
                Members v(item, std::move(path), {"sound", "weight"});
                cue.variants.push_back({.sound = soundOf(v), .weight = v.number("weight", 1.0F)});
                return v.result();
            });
        })
        .and_then([&] { return runtime::validateCue(cue); })
        .transform([&] { return std::move(cue); });
}

Result<MusicPiece> parseMusicPiece(const yyjson_val* json) {
    Members m(json, "music", {"tempo", "beatsPerBar", "fade", "states"});
    MusicPiece piece{.tempo = m.number("tempo", 120.0F),
                     .beatsPerBar = whole(m.number("beatsPerBar", 4.0F)),
                     .fade = m.number("fade", 1.0F)};
    return m.result()
        .and_then([&] {
            return eachOf(json, "states", "", [&](const yyjson_val* item, std::string path) {
                Members s(item, std::move(path), {"name", "sound", "gain"});
                piece.states.push_back({.name = std::string(s.text("name")),
                                        .sound = soundOf(s),
                                        .gain = s.number("gain", 1.0F)});
                return s.result();
            });
        })
        .and_then([&] { return runtime::validateMusicPiece(piece); })
        .transform([&] { return std::move(piece); });
}

std::vector<Guid> dependenciesOf(const SoundCue& cue) {
    return soundsOf(cue.variants);
}

std::vector<Guid> dependenciesOf(const MusicPiece& piece) {
    return soundsOf(piece.states);
}

} // namespace kagami::cooker
