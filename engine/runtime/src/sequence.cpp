// SPDX-License-Identifier: Apache-2.0
#include "sequence.hpp"

#include "camera.hpp"
#include "structure.hpp"
#include "validation.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/runtime/motion_graph.hpp>
#include <kagami/runtime/timeline.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace kagami::runtime {
namespace {

constexpr float kMaxSpeed = 100.0F;

[[nodiscard]] const Timeline& timelineOf(const SimulationLibrary* library,
                                         const Sequence& sequence) {
    const Timeline* timeline = library != nullptr ? library->findTimeline(sequence.asset) : nullptr;
    KAGAMI_ASSERT(timeline != nullptr, "loadSequence() ran for every Sequence");
    return *timeline;
}

/// The entity that `name` stands for in the tracks and shots of a sequence, or an invalid one.
[[nodiscard]] Entity entityNamed(const Registry& registry, std::string_view name) {
    for (const Entity entity : registry.entities()) {
        if (nameOf(registry, entity) == name) {
            return entity;
        }
    }
    return {};
}

using NamedEntity = std::pair<std::string_view, Entity>;

/// Resolve tracks in registry order, stopping when each has its first match.
void resolveTracks(const Registry& registry, const Timeline& timeline,
                   std::span<NamedEntity> names) {
    for (std::size_t i = 0; i < names.size(); ++i) {
        names[i].first = timeline.tracks[i].entity;
    }
    std::ranges::sort(names, {}, &NamedEntity::first);
    std::size_t missing = names.size();
    for (const Entity entity : registry.entities()) {
        const auto name = nameOf(registry, entity);
        const auto found = std::ranges::lower_bound(names, name, {}, &NamedEntity::first);
        if (found != names.end() && found->first == name && !found->second.isValid()) {
            found->second = entity;
            if (--missing == 0) {
                break;
            }
        }
    }
}

/// The world of a tick, and the Sequence that plays in it.
struct Stage {
    const ScriptWorld* world = nullptr;
    std::vector<ScriptError>* errors = nullptr;
    Entity self;
    std::span<const NamedEntity> names;

    [[nodiscard]] Registry& registry() const { return *world->registry; }
    [[nodiscard]] const SimulationLibrary& library() const { return *world->physics->library; }
    [[nodiscard]] Entity named(std::string_view name) const {
        if (names.empty()) {
            return entityNamed(registry(), name);
        }
        const auto found = std::ranges::lower_bound(names, name, {}, &NamedEntity::first);
        KAGAMI_ASSERT(found != names.end() && found->first == name, "track names resolved");
        return found->second;
    }
    void complain(std::string message) const {
        pushError(*errors, {.tick = world->tick, .entity = self, .message = std::move(message)});
    }
};

[[nodiscard]] bool isCamera(const Registry& registry, Entity entity) {
    return registry.get<VirtualCamera>(entity) != nullptr &&
           registry.get<Transform>(entity) != nullptr;
}

/// The state that `action` enters, when it can.
[[nodiscard]] std::optional<std::uint32_t> stateOf(const Registry& registry,
                                                   const SimulationLibrary& library, Entity entity,
                                                   const TimelineState& action) {
    const auto* component = registry.get<AnimationGraph>(entity);
    return component != nullptr ? library.findMotionGraph(component->graph)->findState(action.state)
                                : std::nullopt;
}

/// What `entity` lacks for `track`, or an empty text.
[[nodiscard]] std::string missing(const Registry& registry, const SimulationLibrary& library,
                                  Entity entity, const Timeline::Track& track) {
    if (!entity.isValid()) {
        return "does not exist";
    }
    if (!track.placements.empty() && !placeable(registry, entity)) {
        return "needs a Transform, and no physics or a kinematic body, to be placed";
    }
    if (!track.lenses.empty() && registry.get<VirtualCamera>(entity) == nullptr) {
        return "needs a VirtualCamera for its lens";
    }
    for (const Timeline::Animation& key : track.animations) {
        if (std::holds_alternative<TimelineClip>(key.action) &&
            registry.get<Animator>(entity) == nullptr) {
            return "needs an Animator for its clips";
        }
        const auto* enter = std::get_if<TimelineState>(&key.action);
        if (enter != nullptr && !stateOf(registry, library, entity, *enter)) {
            return std::format("has no AnimationGraph with the state '{}'", enter->state);
        }
    }
    if (!track.cues.empty() && registry.get<Script>(entity) == nullptr) {
        return "needs a Script for its messages";
    }
    return {};
}

/// Reports what the timeline cannot do in this world. It plays the rest.
void report(const Stage& stage, const Timeline& timeline) {
    const Registry& registry = stage.registry();
    for (const Timeline::Shot& shot : timeline.shots) {
        if (!isCamera(registry, entityNamed(registry, shot.camera))) {
            stage.complain(std::format(
                "sequence: '{}' is no entity with a VirtualCamera and a Transform", shot.camera));
        }
    }
    for (const Timeline::Track& track : timeline.tracks) {
        const std::string problem =
            missing(registry, stage.library(), stage.named(track.entity), track);
        if (!problem.empty()) {
            stage.complain(std::format("sequence: '{}' {}", track.entity, problem));
        }
    }
}

/// The time that a tick passes: with its start and, at the end of the sequence only, its end.
struct Interval {
    double from = 0.0;
    double to = 0.0;
    bool last = false;

    /// The keys that fire in it.
    template <typename Key>
    [[nodiscard]] auto of(const std::vector<Key>& keys) const {
        return keys | std::views::filter([this](const Key& key) {
                   const auto time = static_cast<double>(key.time);
                   return time >= from && (time < to || last);
               });
    }
};

void place(const Stage& stage, Entity entity, const Timeline::Track& track,
           const Interval& interval, bool seek) {
    const Timeline::Placement now = sample(track.placements, interval.to);
    Transform transform = *stage.registry().get<Transform>(entity);
    transform.position = now.position.value_or(transform.position);
    transform.rotation = now.rotation.value_or(transform.rotation);
    if (seek || jumps(track.placements, interval.from, interval.to)) {
        teleportEntity(stage.registry(), *stage.world->physics, entity, transform);
    } else {
        *stage.registry().get<Transform>(entity) = transform;
    }
}

void setLens(VirtualCamera& camera, const Timeline::Lens& now) {
    camera.verticalFov = now.verticalFov.value_or(camera.verticalFov);
    // The keys were checked without this camera's focal length.
    camera.focusDistance = focusInReach(now.focusDistance.value_or(camera.focusDistance),
                                        camera.focalLength, camera.fNumber);
    camera.ev100 = now.ev100.value_or(camera.ev100);
}

/// Starts what `key` asks for, as if it had begun at its time in the tick.
void animate(const Stage& stage, Entity entity, const Timeline::Animation& key, double late) {
    if (const auto* play = std::get_if<TimelineClip>(&key.action)) {
        if (auto* animator = stage.registry().get<Animator>(entity); animator != nullptr) {
            animator->clip = {};
            std::ranges::copy(play->clip, animator->clip.begin());
            animator->previousTime = 0.0;
            animator->time = late * static_cast<double>(play->speed);
            animator->speed = play->speed;
            animator->playback = play->loop ? Playback::Loop : Playback::Once;
        }
        return;
    }
    const auto& enter = std::get<TimelineState>(key.action);
    if (const auto state = stateOf(stage.registry(), stage.library(), entity, enter)) {
        auto& component = *stage.registry().get<AnimationGraph>(entity);
        enterState(component, *stage.library().findMotionGraph(component.graph), *state,
                   enter.fade);
    }
}

void send(const Stage& stage, Entity to, std::string name, double value) {
    std::vector<Message>& messages = *stage.world->messages;
    if (messages.size() >= kMaxMessages) {
        stage.complain("sequence: the world is full of messages");
        return;
    }
    queueMessage(messages, {.tick = stage.world->tick,
                            .to = to,
                            .from = stage.self,
                            .name = std::move(name),
                            .value = value});
}

void playTrack(const Stage& stage, const Timeline::Track& track, const Interval& interval,
               bool seek) {
    const Entity entity = stage.named(track.entity);
    if (!entity.isValid()) {
        return;
    }
    if (!track.placements.empty() && placeable(stage.registry(), entity)) {
        place(stage, entity, track, interval, seek);
    }
    if (auto* camera = stage.registry().get<VirtualCamera>(entity);
        camera != nullptr && !track.lenses.empty()) {
        setLens(*camera, sample(track.lenses, interval.to));
    }
    for (const Timeline::Animation& key : interval.of(track.animations)) {
        animate(stage, entity, key, interval.to - static_cast<double>(key.time));
    }
    const auto* transform = stage.registry().get<Transform>(entity);
    for (const Timeline::Sound& key : interval.of(track.sounds)) {
        pushSound(*stage.world->sounds, {.tick = stage.world->tick,
                                         .sound = key.sound,
                                         .gain = key.gain,
                                         .pitch = key.pitch,
                                         .minDistance = key.minDistance,
                                         .bus = key.bus,
                                         .position = key.spatial && transform != nullptr
                                                         ? std::optional(transform->position)
                                                         : std::nullopt});
    }
    if (stage.registry().get<Script>(entity) != nullptr) {
        for (const Timeline::Cue& key : interval.of(track.cues)) {
            send(stage, entity, key.name, key.value);
        }
    }
}

} // namespace

Result<void> validateSequence(const Sequence& sequence) {
    const bool speed = sequence.speed >= 0.0F && sequence.speed <= kMaxSpeed; // False for NaN.
    if (sequence.playing > 1 || !speed || !std::isfinite(sequence.time) || sequence.time < 0.0 ||
        !std::isfinite(sequence.reached)) {
        return makeError(ErrorCode::InvalidArgument,
                         "a Sequence needs a time from 0, a speed in [0, 100] and playing 0 or 1");
    }
    return {};
}

Result<void> loadSequence(SimulationLibrary* library, const Sequence& sequence) {
    if (library == nullptr) {
        return makeError(ErrorCode::InvalidArgument,
                         "this world has no simulation library for sequences");
    }
    return validateSequence(sequence).and_then(
        [&] { return library->timeline(sequence.asset).transform([](const Timeline*) {}); });
}

void stepSequences(const ScriptWorld& world, std::vector<ScriptError>& errors) {
    constexpr double kTickSeconds = 1.0 / World::kTicksPerSecond;
    Registry& registry = *world.registry;
    for (const Entity self : registry.entities()) {
        auto* sequence = registry.get<Sequence>(self);
        if (sequence == nullptr || sequence->playing == 0) {
            continue;
        }
        const Timeline& timeline = timelineOf(world.physics->library, *sequence);
        const auto duration = static_cast<double>(timeline.duration);
        const bool seek = sequence->time != sequence->reached;
        // A few tracks are cheaper to resolve directly. Larger batches share one ordered scan.
        std::array<NamedEntity, kMaxTimelineTracks> storage{};
        std::span<NamedEntity> names;
        if (timeline.tracks.size() >= 4) {
            names = std::span(storage).first(timeline.tracks.size());
            resolveTracks(registry, timeline, names);
        }
        const Stage stage{.world = &world, .errors = &errors, .self = self, .names = names};
        Interval interval{.from = std::min(sequence->time, duration)};
        interval.to = std::min(
            interval.from + (static_cast<double>(sequence->speed) * kTickSeconds), duration);
        interval.last = interval.to == duration;
        sequence->time = interval.to;
        sequence->reached = interval.to;
        sequence->playing = interval.last ? 0 : 1;
        if (seek) {
            report(stage, timeline);
            auto& view = registry.resource<CameraView>();
            view.jump = view.sequence == self ? 1 : view.jump;
        }
        for (const Timeline::Track& track : timeline.tracks) {
            playTrack(stage, track, interval, seek);
        }
        if (interval.last && registry.get<Script>(self) != nullptr) {
            send(stage, self, "ended", 0.0);
        }
    }
}

std::optional<SequenceShot> sequenceShot(const Registry& registry,
                                         const SimulationLibrary* library) {
    for (const Entity self : registry.entities()) {
        const auto* sequence = registry.get<Sequence>(self);
        if (sequence == nullptr || sequence->playing == 0) {
            continue;
        }
        const std::vector<Timeline::Shot>& shots = timelineOf(library, *sequence).shots;
        const auto next =
            std::ranges::upper_bound(shots, sequence->time, {}, [](const Timeline::Shot& shot) {
                return static_cast<double>(shot.time);
            });
        if (next == shots.begin()) {
            continue;
        }
        const auto shot = std::ranges::prev(next);
        const Entity camera = entityNamed(registry, shot->camera);
        if (!isCamera(registry, camera)) {
            continue;
        }
        SequenceShot out{.sequence = self,
                         .camera = camera,
                         .before = {},
                         .blend = shot->blend,
                         .elapsed =
                             static_cast<float>(sequence->time - static_cast<double>(shot->time))};
        if (shot != shots.begin()) {
            const Entity before = entityNamed(registry, std::ranges::prev(shot)->camera);
            out.before = isCamera(registry, before) ? before : Entity{};
        }
        return out;
    }
    return std::nullopt;
}

} // namespace kagami::runtime
