// SPDX-License-Identifier: Apache-2.0
#include "camera.hpp"
#include "physics_sync.hpp"
#include "validation.hpp"

#include <kagami/core/binary_io.hpp>
#include <kagami/runtime/timeline.hpp>
#include <kagami/runtime/world.hpp>

#include <algorithm>
#include <cmath>
#include <format>
#include <string_view>
#include <utility>

namespace kagami::runtime {
namespace {

constexpr std::uint32_t kMagic = 0x5145534B; // "KSEQ"
constexpr std::uint32_t kVersion = 2;
constexpr std::size_t kMaxName = 63;
constexpr float kMaxFade = 60.0F;
constexpr float kMaxSpeed = 100.0F;

[[nodiscard]] std::unexpected<Error> invalid(std::string message) {
    return makeError(ErrorCode::InvalidArgument, std::move(message));
}

[[nodiscard]] bool validName(std::string_view name, std::size_t limit = kMaxName) {
    return !name.empty() && name.size() <= limit && !name.contains('\0');
}

/// False for NaN.
[[nodiscard]] bool within(float v, float low, float high) noexcept {
    return v >= low && v <= high;
}

/// The checks that all lists share, then `valid(key)` for each.
template <typename Key, typename F>
[[nodiscard]] Result<void> validateList(const std::vector<Key>& keys, float duration,
                                        std::string_view what, const F& valid) {
    if (keys.size() > kMaxTimelineKeys) {
        return invalid(std::format("{}: at most {} keys", what, kMaxTimelineKeys));
    }
    float last = 0.0F;
    for (std::size_t i = 0; i < keys.size(); ++i) {
        const float time = keys[i].time;
        if (!within(time, last, duration)) {
            return invalid(std::format("{}[{}]: the times ascend from 0 to the duration", what, i));
        }
        last = time;
        if (!valid(keys[i])) {
            return invalid(std::format("{}[{}]: a value is out of range", what, i));
        }
    }
    return {};
}

[[nodiscard]] bool validPlacement(const Timeline::Placement& key,
                                  const Timeline::Placement& first) {
    return (key.position || key.rotation) &&
           key.position.has_value() == first.position.has_value() &&
           key.rotation.has_value() == first.rotation.has_value() &&
           validated(Transform{.position = key.position.value_or(Vec3d{}),
                               .rotation = key.rotation.value_or(Quat{})})
               .has_value();
}

[[nodiscard]] bool validLens(const Timeline::Lens& key, const Timeline::Lens& first) {
    const Camera defaults;
    return (key.verticalFov || key.focusDistance || key.ev100) &&
           key.verticalFov.has_value() == first.verticalFov.has_value() &&
           key.focusDistance.has_value() == first.focusDistance.has_value() &&
           key.ev100.has_value() == first.ev100.has_value() &&
           validateCamera(
               Camera{.verticalFov = key.verticalFov.value_or(defaults.verticalFov),
                      .ev100 = key.ev100.value_or(defaults.ev100),
                      .focusDistance = key.focusDistance.value_or(defaults.focusDistance)})
               .has_value();
}

struct ValidAction {
    [[nodiscard]] bool operator()(const TimelineClip& play) const {
        return validName(play.clip) && within(play.speed, -kMaxSpeed, kMaxSpeed);
    }
    [[nodiscard]] bool operator()(const TimelineState& enter) const {
        return validName(enter.state) && within(enter.fade, 0.0F, kMaxFade);
    }
};

[[nodiscard]] bool validSound(const Timeline::Sound& key) {
    return !key.sound.isNull() &&
           validateAudioSource(
               AudioSource{.gain = key.gain, .pitch = key.pitch, .minDistance = key.minDistance})
               .has_value();
}

[[nodiscard]] Result<void> validateTrack(const Timeline::Track& track, float duration) {
    const auto list = [&](const auto& keys, std::string_view what, const auto& valid) {
        return validateList(keys, duration, std::format("track '{}': {}", track.entity, what),
                            valid);
    };
    return list(track.placements, "transform",
                [&](const Timeline::Placement& key) {
                    return validPlacement(key, track.placements.front());
                })
        .and_then([&] {
            return list(track.lenses, "lens", [&](const Timeline::Lens& key) {
                return validLens(key, track.lenses.front());
            });
        })
        .and_then([&] {
            return list(track.animations, "animation", [](const Timeline::Animation& key) {
                return std::visit(ValidAction{}, key.action);
            });
        })
        .and_then([&] { return list(track.sounds, "sound", validSound); })
        .and_then([&] {
            return list(track.cues, "message", [](const Timeline::Cue& key) {
                return validName(key.name, kMaxMessageName) && std::isfinite(key.value);
            });
        });
}

/// A pair of keys around a time, and the way from the first to the second.
struct Segment {
    std::size_t from = 0;
    std::size_t to = 0;
    double t = 0.0;
};

template <typename Key>
[[nodiscard]] Segment segmentAt(std::span<const Key> keys, double time) {
    const auto after = std::ranges::upper_bound(
        keys, time, {}, [](const Key& key) { return static_cast<double>(key.time); });
    if (after == keys.begin()) {
        return {};
    }
    const auto from = static_cast<std::size_t>(after - keys.begin()) - 1;
    if (after == keys.end() || keys[from].ease == Timeline::Ease::Step) {
        return {.from = from, .to = from};
    }
    const auto start = static_cast<double>(keys[from].time);
    const double t = (time - start) / (static_cast<double>(after->time) - start);
    return {.from = from,
            .to = from + 1,
            .t = keys[from].ease == Timeline::Ease::Smooth ? smoothStep(t) : t};
}

[[nodiscard]] std::optional<float> mix(const std::optional<float>& a, const std::optional<float>& b,
                                       double t) {
    return a && b ? std::optional(std::lerp(*a, *b, static_cast<float>(t))) : std::nullopt;
}

// --- The .kseq stream --------------------------------------------------------------------------

template <typename T, typename F>
void write(BinaryWriter& out, const std::optional<T>& value, const F& put) {
    out.u32(value ? 1 : 0);
    if (value) {
        put(*value);
    }
}

template <typename T, typename F>
void read(BinaryReader& in, std::optional<T>& value, const F& get) {
    if (in.u32() != 0) {
        value = get();
    }
}

template <typename Key, typename F>
void writeAll(BinaryWriter& out, const std::vector<Key>& items, const F& put) {
    out.u32(static_cast<std::uint32_t>(items.size()));
    for (const Key& item : items) {
        put(item);
    }
}

template <typename Key, typename F>
void readAll(BinaryReader& in, std::vector<Key>& items, const F& get) {
    const std::uint32_t count = in.u32();
    for (std::uint32_t i = 0; in.ok() && i < count; ++i) {
        get(items.emplace_back());
    }
}

template <typename Enum>
[[nodiscard]] Enum readEnum(BinaryReader& in, Enum last) {
    const std::uint32_t value = in.u32();
    if (value > static_cast<std::uint32_t>(last)) {
        in.fail();
        return {};
    }
    return static_cast<Enum>(value);
}

void writeTrack(BinaryWriter& out, const Timeline::Track& track) {
    const auto f32 = [&out](float v) { out.f32(v); };
    out.string(track.entity);
    writeAll(out, track.placements, [&](const Timeline::Placement& key) {
        out.f32(key.time);
        write(out, key.position, [&out](const Vec3d& v) {
            out.f64(v.x);
            out.f64(v.y);
            out.f64(v.z);
        });
        write(out, key.rotation, [&out](const Quat& q) {
            out.f32(q.x);
            out.f32(q.y);
            out.f32(q.z);
            out.f32(q.w);
        });
        out.u32(static_cast<std::uint32_t>(key.ease));
    });
    writeAll(out, track.lenses, [&](const Timeline::Lens& key) {
        out.f32(key.time);
        write(out, key.verticalFov, f32);
        write(out, key.focusDistance, f32);
        write(out, key.ev100, f32);
        out.u32(static_cast<std::uint32_t>(key.ease));
    });
    writeAll(out, track.animations, [&](const Timeline::Animation& key) {
        out.f32(key.time);
        out.u32(static_cast<std::uint32_t>(key.action.index()));
        if (const auto* play = std::get_if<TimelineClip>(&key.action)) {
            out.string(play->clip);
            out.f32(play->speed);
            out.u32(play->loop ? 1 : 0);
        } else if (const auto* enter = std::get_if<TimelineState>(&key.action)) {
            out.string(enter->state);
            out.f32(enter->fade);
        }
    });
    writeAll(out, track.sounds, [&](const Timeline::Sound& key) {
        out.f32(key.time);
        out.u64(key.sound.high);
        out.u64(key.sound.low);
        out.f32(key.gain);
        out.f32(key.pitch);
        out.f32(key.minDistance);
        out.u32(static_cast<std::uint32_t>(key.bus));
        out.u32(key.spatial ? 1 : 0);
    });
    writeAll(out, track.cues, [&](const Timeline::Cue& key) {
        out.f32(key.time);
        out.string(key.name);
        out.f64(key.value);
    });
}

void readTrack(BinaryReader& in, Timeline::Track& track) {
    const auto f32 = [&in] { return in.f32(); };
    // In the order of the stream: that of arguments is not fixed.
    track.entity = in.string();
    readAll(in, track.placements, [&](Timeline::Placement& key) {
        key.time = in.f32();
        read(in, key.position, [&in] {
            Vec3d v;
            v.x = in.f64();
            v.y = in.f64();
            v.z = in.f64();
            return v;
        });
        read(in, key.rotation, [&in] {
            Quat q;
            q.x = in.f32();
            q.y = in.f32();
            q.z = in.f32();
            q.w = in.f32();
            return q;
        });
        key.ease = readEnum(in, Timeline::Ease::Smooth);
    });
    readAll(in, track.lenses, [&](Timeline::Lens& key) {
        key.time = in.f32();
        read(in, key.verticalFov, f32);
        read(in, key.focusDistance, f32);
        read(in, key.ev100, f32);
        key.ease = readEnum(in, Timeline::Ease::Smooth);
    });
    readAll(in, track.animations, [&](Timeline::Animation& key) {
        key.time = in.f32();
        const std::uint32_t action = in.u32();
        if (action == 0) {
            auto& play = key.action.emplace<TimelineClip>();
            play.clip = in.string();
            play.speed = in.f32();
            play.loop = in.u32() != 0;
        } else if (action == 1) {
            auto& enter = key.action.emplace<TimelineState>();
            enter.state = in.string();
            enter.fade = in.f32();
        } else {
            in.fail();
        }
    });
    readAll(in, track.sounds, [&](Timeline::Sound& key) {
        key.time = in.f32();
        key.sound.high = in.u64();
        key.sound.low = in.u64();
        key.gain = in.f32();
        key.pitch = in.f32();
        key.minDistance = in.f32();
        key.bus = readEnum(in, AudioBus::Ui);
        key.spatial = in.u32() != 0;
    });
    readAll(in, track.cues, [&](Timeline::Cue& key) {
        key.time = in.f32();
        key.name = in.string();
        key.value = in.f64();
    });
}

} // namespace

Result<void> validateTimeline(const Timeline& timeline) {
    if (!(timeline.duration > 0.0F) || timeline.duration > kMaxTimelineSeconds) {
        return invalid(
            std::format("the duration is above 0 and at most {} s", kMaxTimelineSeconds));
    }
    if (auto valid = validateList(timeline.shots, timeline.duration, "cameras",
                                  [](const Timeline::Shot& key) {
                                      return validName(key.camera) &&
                                             within(key.blend, 0.0F, kMaxFade);
                                  });
        !valid) {
        return valid;
    }
    if (timeline.tracks.size() > kMaxTimelineTracks) {
        return invalid(std::format("a sequence has at most {} tracks", kMaxTimelineTracks));
    }
    std::vector<std::string_view> entities;
    for (const Timeline::Track& track : timeline.tracks) {
        if (!validName(track.entity) || std::ranges::contains(entities, track.entity)) {
            return invalid(std::format("every track needs an entity of its own, by a name of 1 to "
                                       "{} bytes",
                                       kMaxName));
        }
        entities.emplace_back(track.entity);
        if (auto valid = validateTrack(track, timeline.duration); !valid) {
            return valid;
        }
    }
    return {};
}

std::vector<std::byte> writeTimeline(const Timeline& timeline) {
    BinaryWriter out;
    out.u32(kMagic);
    out.u32(kVersion);
    out.f32(timeline.duration);
    writeAll(out, timeline.shots, [&out](const Timeline::Shot& shot) {
        out.f32(shot.time);
        out.string(shot.camera);
        out.f32(shot.blend);
    });
    writeAll(out, timeline.tracks,
             [&out](const Timeline::Track& track) { writeTrack(out, track); });
    return out.take();
}

Result<Timeline> readTimeline(std::span<const std::byte> bytes) {
    BinaryReader in(bytes);
    const std::uint32_t magic = in.u32();
    if (magic != kMagic || in.u32() != kVersion) {
        return invalid("not a .kseq of this version (re-cook the source)");
    }
    Timeline timeline{.duration = in.f32()};
    readAll(in, timeline.shots, [&in](Timeline::Shot& shot) {
        shot.time = in.f32();
        shot.camera = in.string();
        shot.blend = in.f32();
    });
    readAll(in, timeline.tracks, [&in](Timeline::Track& track) { readTrack(in, track); });
    if (!in.ok() || in.remaining() != 0) {
        return invalid("corrupt .kseq");
    }
    return validateTimeline(timeline).transform([&] { return std::move(timeline); });
}

Timeline::Placement sample(std::span<const Timeline::Placement> keys, double time) {
    const Segment segment = segmentAt(keys, time);
    const Timeline::Placement& a = keys[segment.from];
    const Timeline::Placement& b = keys[segment.to];
    Timeline::Placement out = a;
    if (a.position && b.position) {
        out.position = lerp(*a.position, *b.position, segment.t);
    }
    if (a.rotation && b.rotation) {
        out.rotation = nlerp(*a.rotation, *b.rotation, static_cast<float>(segment.t));
    }
    return out;
}

Timeline::Lens sample(std::span<const Timeline::Lens> keys, double time) {
    const Segment segment = segmentAt(keys, time);
    const Timeline::Lens& a = keys[segment.from];
    const Timeline::Lens& b = keys[segment.to];
    return {.time = a.time,
            .verticalFov = mix(a.verticalFov, b.verticalFov, segment.t),
            .focusDistance = mix(a.focusDistance, b.focusDistance, segment.t),
            .ev100 = mix(a.ev100, b.ev100, segment.t),
            .ease = a.ease};
}

bool jumps(std::span<const Timeline::Placement> keys, double from, double to) {
    for (std::size_t i = 1; i < keys.size(); ++i) {
        const auto time = static_cast<double>(keys[i].time);
        // Two keys at one time are a jump too.
        if (time > from && time <= to &&
            (keys[i - 1].ease == Timeline::Ease::Step || keys[i - 1].time == keys[i].time)) {
            return true;
        }
    }
    return false;
}

} // namespace kagami::runtime
