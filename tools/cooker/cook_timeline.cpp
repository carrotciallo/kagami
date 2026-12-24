// SPDX-License-Identifier: Apache-2.0
#include "cook_timeline.hpp"

#include "cook_sound_assets.hpp"
#include "json_members.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace kagami::cooker {
namespace {

using runtime::Timeline;

/// Every key says when it is.
[[nodiscard]] float timeOf(Members& m) {
    if (yyjson_obj_get(m.object, "time") == nullptr && !m.error) {
        m.error = std::format(R"({}: needs a "time")", m.path);
    }
    return m.number("time", 0.0F);
}

[[nodiscard]] Timeline::Ease easeOf(Members& m) {
    const std::string_view ease = m.text("ease");
    if (ease == "step") {
        return Timeline::Ease::Step;
    }
    if (ease == "smooth") {
        return Timeline::Ease::Smooth;
    }
    if (!ease.empty() && ease != "linear" && !m.error) {
        m.error = std::format(R"({}.ease: expected "step", "linear" or "smooth")", m.path);
    }
    return Timeline::Ease::Linear;
}

[[nodiscard]] std::optional<float> numberIn(Members& m, const char* key) {
    return yyjson_obj_get(m.object, key) != nullptr ? std::optional(m.number(key, 0.0F))
                                                    : std::nullopt;
}

[[nodiscard]] Result<Timeline::Shot> parseShot(const yyjson_val* json, const std::string& path) {
    Members m(json, path, {"time", "camera", "blend"});
    Timeline::Shot shot{.time = timeOf(m),
                        .camera = std::string(m.text("camera")),
                        .blend = m.number("blend", 0.0F)};
    return m.result().transform([&] { return std::move(shot); });
}

[[nodiscard]] Result<Timeline::Placement> parsePlacement(const yyjson_val* json,
                                                         const std::string& path) {
    Members m(json, path, {"time", "position", "rotation", "ease"});
    Timeline::Placement key{.time = timeOf(m), .ease = easeOf(m)};
    if (yyjson_obj_get(json, "position") != nullptr) {
        const auto v = m.numbers<3, double>("position", {});
        key.position = Vec3d{v[0], v[1], v[2]};
    }
    if (yyjson_obj_get(json, "rotation") != nullptr) {
        const auto q = m.numbers<4>("rotation", {0.0F, 0.0F, 0.0F, 1.0F});
        if (!((q[0] * q[0]) + (q[1] * q[1]) + (q[2] * q[2]) + (q[3] * q[3]) > 0.0F)) {
            return invalid(path + ".rotation", "expected a quaternion that is not 0");
        }
        key.rotation = normalize(Quat{q[0], q[1], q[2], q[3]});
    }
    return m.result().transform([&] { return key; });
}

[[nodiscard]] Result<Timeline::Lens> parseLens(const yyjson_val* json, const std::string& path) {
    Members m(json, path, {"time", "verticalFov", "focusDistance", "ev100", "ease"});
    const Timeline::Lens key{.time = timeOf(m),
                             .verticalFov = numberIn(m, "verticalFov"),
                             .focusDistance = numberIn(m, "focusDistance"),
                             .ev100 = numberIn(m, "ev100"),
                             .ease = easeOf(m)};
    return m.result().transform([&] { return key; });
}

/// {"clip": …, "speed": 1, "loop": true} or {"state": …, "fade": 0}
[[nodiscard]] Result<Timeline::Animation> parseAnimation(const yyjson_val* json,
                                                         const std::string& path) {
    const bool state = yyjson_obj_get(json, "state") != nullptr;
    Members m = state ? Members(json, path, {"time", "state", "fade"})
                      : Members(json, path, {"time", "clip", "speed", "loop"});
    Timeline::Animation key{.time = timeOf(m), .action = {}};
    if (state) {
        key.action = runtime::TimelineState{.state = std::string(m.text("state")),
                                            .fade = m.number("fade", 0.0F)};
    } else {
        key.action = runtime::TimelineClip{.clip = std::string(m.text("clip")),
                                           .speed = m.number("speed", 1.0F),
                                           .loop = m.flag("loop", true)};
    }
    return m.result().transform([&] { return std::move(key); });
}

[[nodiscard]] Result<Timeline::Sound> parseSound(const yyjson_val* json, const std::string& path) {
    Members m(json, path, {"time", "sound", "gain", "pitch", "minDistance", "bus", "spatial"});
    const std::optional<Guid> sound = parseGuid(m.text("sound"));
    const Timeline::Sound key{.time = timeOf(m),
                              .sound = sound.value_or(Guid{}),
                              .gain = m.number("gain", 1.0F),
                              .pitch = m.number("pitch", 1.0F),
                              .minDistance = m.number("minDistance", 1.0F),
                              .bus = busOf(m),
                              .spatial = m.flag("spatial", true)};
    if (auto valid = m.result(); !valid) {
        return std::unexpected(valid.error());
    }
    return sound ? Result<Timeline::Sound>(key) : invalid(path + ".sound", "expected a GUID");
}

[[nodiscard]] Result<Timeline::Cue> parseCue(const yyjson_val* json, const std::string& path) {
    Members m(json, path, {"time", "name", "value"});
    Timeline::Cue key{.time = timeOf(m),
                      .name = std::string(m.text("name")),
                      .value = m.numbers<1, double>("value", {0.0})[0]};
    return m.result().transform([&] { return std::move(key); });
}

/// Reads every element of the list `name` of `json` into `keys`.
template <typename Key>
[[nodiscard]] Result<void> parseKeys(const yyjson_val* json, const char* name,
                                     const std::string& where, std::vector<Key>& keys,
                                     Result<Key> (*parse)(const yyjson_val*, const std::string&)) {
    return eachOf(json, name, where, [&](const yyjson_val* item, const std::string& path) {
        return parse(item, path).transform([&](Key&& key) { keys.push_back(std::move(key)); });
    });
}

[[nodiscard]] Result<Timeline::Track> parseTrack(const yyjson_val* json, const std::string& path) {
    Members m(json, path, {"entity", "transform", "lens", "animation", "sound", "message"});
    Timeline::Track track{.entity = std::string(m.text("entity"))};
    return m.result()
        .and_then(
            [&] { return parseKeys(json, "transform", path, track.placements, parsePlacement); })
        .and_then([&] { return parseKeys(json, "lens", path, track.lenses, parseLens); })
        .and_then(
            [&] { return parseKeys(json, "animation", path, track.animations, parseAnimation); })
        .and_then([&] { return parseKeys(json, "sound", path, track.sounds, parseSound); })
        .and_then([&] { return parseKeys(json, "message", path, track.cues, parseCue); })
        .transform([&] { return std::move(track); });
}

} // namespace

Result<Timeline> parseTimeline(const yyjson_val* json) {
    Members m(json, "sequence", {"duration", "cameras", "tracks"});
    Timeline timeline{.duration = m.number("duration", 0.0F)};
    return m.result()
        .and_then([&] { return parseKeys(json, "cameras", "", timeline.shots, parseShot); })
        .and_then([&] { return parseKeys(json, "tracks", "", timeline.tracks, parseTrack); })
        .and_then([&] { return runtime::validateTimeline(timeline); })
        .transform([&] { return std::move(timeline); });
}

std::vector<Guid> timelineDependencies(const Timeline& timeline) {
    std::vector<Guid> out;
    for (const Timeline::Track& track : timeline.tracks) {
        for (const Timeline::Sound& sound : track.sounds) {
            out.push_back(sound.sound);
        }
    }
    std::ranges::sort(out);
    out.erase(std::ranges::unique(out).begin(), out.end());
    return out;
}

} // namespace kagami::cooker
