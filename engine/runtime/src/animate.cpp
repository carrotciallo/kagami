// SPDX-License-Identifier: Apache-2.0
#include "animate.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/math.hpp>
#include <kagami/runtime/world.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <iterator>
#include <span>

namespace kagami::runtime {
namespace {

using animation::AnimationSet;
using animation::GroundMotion;

constexpr std::size_t kLayers = std::tuple_size_v<decltype(AnimationGraph::states)>;
constexpr float kTickSeconds = 1.0F / static_cast<float>(World::kTicksPerSecond);
/// Of a state whose clips the model lacks.
constexpr double kUnknownDuration = 1.0;

/// The two clips around a place in a state.
struct Mix {
    std::array<std::optional<std::uint32_t>, 2> clips; ///< None: unknown to the model.
    std::array<double, 2> seconds{kUnknownDuration, kUnknownDuration}; ///< Their durations.
    std::array<std::string_view, 2> names;
    float t = 0.0F; ///< Weight of the second.

    /// Of a pass through the state.
    [[nodiscard]] double duration() const {
        return std::lerp(seconds[0], seconds[1], static_cast<double>(t));
    }
};

[[nodiscard]] Mix mixOf(const MotionGraph::State& state, float place, const AnimationSet* set) {
    const std::span<const MotionGraph::Clip> clips = state.clips;
    const auto above = std::ranges::upper_bound(clips, place, {}, &MotionGraph::Clip::at);
    const auto after = static_cast<std::size_t>(above - clips.begin());
    const std::array<std::size_t, 2> ends{after > 0 ? after - 1 : 0,
                                          std::min(after, clips.size() - 1)};
    Mix mix;
    if (ends[0] != ends[1]) {
        const float low = clips[ends[0]].at;
        mix.t = (place - low) / (clips[ends[1]].at - low);
    }
    for (std::size_t i = 0; i < ends.size(); ++i) {
        mix.names.at(i) = clips[ends.at(i)].name;
        if (set != nullptr) {
            mix.clips.at(i) = set->findClip(mix.names.at(i));
        }
        if (const auto clip = mix.clips.at(i)) {
            mix.seconds.at(i) = static_cast<double>(set->clipDuration(*clip));
        }
    }
    return mix;
}

[[nodiscard]] float placeIn(const MotionGraph::State& state, const AnimationGraph& component) {
    return state.clips.size() > 1 ? component.parameters.at(state.parameter)
                                  : state.clips.front().at;
}

/// Drops the lowest `count` layers.
void drop(AnimationGraph& component, std::uint32_t count) {
    const auto shift = [count](auto& values) {
        std::ranges::rotate(values, std::ranges::next(values.begin(), count));
    };
    shift(component.states);
    shift(component.phases);
    shift(component.previousPhases);
    shift(component.places);
    shift(component.previousPlaces);
    shift(component.weights);
    shift(component.previousWeights);
    shift(component.fades);
    component.layers -= count;
    // The state hash covers unused entries too.
    for (std::size_t i = component.layers; i < kLayers; ++i) {
        component.states.at(i) = 0;
        component.phases.at(i) = 0.0;
        component.previousPhases.at(i) = 0.0;
        component.places.at(i) = 0.0F;
        component.previousPlaces.at(i) = 0.0F;
        component.weights.at(i) = 0.0F;
        component.previousWeights.at(i) = 0.0F;
        component.fades.at(i) = 0.0F;
    }
}

[[nodiscard]] bool holds(const MotionGraph::Condition& condition, const AnimationGraph& component) {
    switch (condition.test) {
    case MotionGraph::Test::Above:
        return component.parameters.at(condition.parameter) > condition.value;
    case MotionGraph::Test::Below:
        return component.parameters.at(condition.parameter) < condition.value;
    case MotionGraph::Test::Ended:
        return component.phases.at(component.layers - 1) >= 1.0;
    }
    KAGAMI_ASSERT(false, "invalid MotionGraph::Test");
    return false;
}

void advance(AnimationGraph& component, const MotionGraph& graph, const AnimationSet* set) {
    if (component.layers == 0) {
        enterState(component, graph, 0, 0.0F);
    }
    // A layer that covered the others in the last tick now covers them in both of its ticks.
    for (std::uint32_t i = component.layers - 1; i > 0; --i) {
        if (component.weights.at(i) >= 1.0F) {
            drop(component, i);
            break;
        }
    }
    settle(component);
    const std::uint32_t current = component.states.at(component.layers - 1);
    for (const MotionGraph::Transition& transition : graph.transitions) {
        if (transition.from.value_or(current) == current &&
            (transition.from || transition.to != current) &&
            std::ranges::all_of(transition.when, [&component](const auto& condition) {
                return holds(condition, component);
            })) {
            enterState(component, graph, transition.to, transition.seconds);
            break;
        }
    }
    for (std::size_t i = 0; i < component.layers; ++i) {
        const MotionGraph::State& state = graph.states[component.states.at(i)];
        const float place = placeIn(state, component);
        component.places.at(i) = place;
        component.phases.at(i) += static_cast<double>(state.speed) / World::kTicksPerSecond /
                                  mixOf(state, place, set).duration();
        if (component.weights.at(i) < 1.0F) {
            component.weights.at(i) =
                std::min(component.weights.at(i) + (kTickSeconds / component.fades.at(i)), 1.0F);
        }
    }
}

[[nodiscard]] GroundMotion mix(const GroundMotion& a, const GroundMotion& b, float t) {
    const auto weight = static_cast<double>(t);
    return {.x = std::lerp(a.x, b.x, weight),
            .z = std::lerp(a.z, b.z, weight),
            .yaw = std::lerp(a.yaw, b.yaw, weight)};
}

[[nodiscard]] GroundMotion graphMotion(const AnimationGraph& component, const MotionGraph& graph,
                                       const AnimationSet& set) {
    GroundMotion out;
    for (std::size_t i = 0; i < component.layers; ++i) {
        const MotionGraph::State& state = graph.states[component.states.at(i)];
        const Mix clips = mixOf(state, component.places.at(i), &set);
        std::array<GroundMotion, 2> motions;
        for (std::size_t k = 0; k < motions.size(); ++k) {
            if (const auto clip = clips.clips.at(k)) {
                motions.at(k) =
                    set.rootMotion(*clip, component.previousPhases.at(i) * clips.seconds.at(k),
                                   component.phases.at(i) * clips.seconds.at(k), state.loop);
            }
        }
        out =
            mix(out, mix(motions[0], motions[1], clips.t), i > 0 ? component.weights.at(i) : 1.0F);
    }
    return out;
}

[[nodiscard]] std::optional<std::uint32_t> clipOf(const AnimationSet& set,
                                                  const Animator& animator) {
    return set.findClip(animator.clip.data()); // validated() checks the terminator.
}

[[nodiscard]] Result<void> validateGraph(const AnimationGraph& component,
                                         const MotionGraph& graph) {
    const auto finite = [](const auto& values) {
        return std::ranges::all_of(values, [](auto v) { return std::isfinite(v); });
    };
    const auto positive = [](float v) { return v >= 0.0F && std::isfinite(v); };
    const auto share = [](float v) { return v >= 0.0F && v <= 1.0F; }; // False for NaN.
    if (!finite(component.parameters) || component.rootMotion > 1) {
        return makeError(ErrorCode::InvalidArgument,
                         "AnimationGraph needs finite parameters and a rootMotion of 0 or 1");
    }
    if (component.layers > kLayers ||
        !std::ranges::all_of(std::span(component.states).first(component.layers),
                             [&graph](std::uint32_t s) { return s < graph.states.size(); }) ||
        !finite(component.phases) || !finite(component.previousPhases) ||
        !finite(component.places) || !finite(component.previousPlaces) ||
        !std::ranges::all_of(component.fades, positive) ||
        !std::ranges::all_of(component.weights, share) ||
        !std::ranges::all_of(component.previousWeights, share)) {
        return makeError(ErrorCode::InvalidArgument,
                         "the layers of the AnimationGraph do not fit its graph");
    }
    return {};
}

} // namespace

MotionParts MotionParts::of(const Registry& registry, Entity entity) {
    return {.model = registry.get<Model>(entity),
            .animator = registry.get<Animator>(entity),
            .graph = registry.get<AnimationGraph>(entity)};
}

Result<void> loadMotion(SimulationLibrary* library, const MotionParts& parts) {
    if (parts.animator != nullptr && parts.graph != nullptr) {
        return makeError(ErrorCode::InvalidArgument,
                         "an entity has an Animator or an AnimationGraph, not both");
    }
    if (parts.graph != nullptr) {
        if (library == nullptr) {
            return makeError(ErrorCode::InvalidArgument,
                             "this world has no simulation library for animation graphs");
        }
        const auto graph = library->motionGraph(parts.graph->graph);
        if (!graph) {
            return std::unexpected(graph.error());
        }
        if (auto valid = validateGraph(*parts.graph, **graph); !valid) {
            return valid;
        }
    }
    if (parts.model == nullptr || library == nullptr ||
        (parts.animator == nullptr && parts.graph == nullptr)) {
        return {};
    }
    return library->animation(parts.model->asset).transform([](const AnimationSet*) {});
}

void enterState(AnimationGraph& component, const MotionGraph& graph, std::uint32_t state,
                float fade) {
    if (!(fade > 0.0F)) {
        drop(component, component.layers);
    } else if (component.layers == kLayers) {
        drop(component, 1);
    }
    const std::size_t top = component.layers++;
    const float weight = top == 0 ? 1.0F : 0.0F;
    component.states.at(top) = state;
    component.phases.at(top) = 0.0;
    component.places.at(top) = placeIn(graph.states[state], component);
    component.weights.at(top) = weight;
    component.fades.at(top) = fade;
    component.previousPhases.at(top) = 0.0;
    component.previousPlaces.at(top) = component.places.at(top);
    component.previousWeights.at(top) = weight;
}

void settle(AnimationGraph& component) noexcept {
    component.previousPhases = component.phases;
    component.previousPlaces = component.places;
    component.previousWeights = component.weights;
}

void settlePlayback(Registry& registry, Entity entity) noexcept {
    if (auto* animator = registry.get<Animator>(entity); animator != nullptr) {
        animator->previousTime = animator->time;
    }
    if (auto* graph = registry.get<AnimationGraph>(entity); graph != nullptr) {
        settle(*graph);
    }
    if (auto* rig = registry.get<CameraRig>(entity); rig != nullptr) {
        rig->settled = 0;
    }
}

void advanceGraphs(Registry& registry, const SimulationLibrary* library) {
    registry.each<AnimationGraph>([&](Entity entity, AnimationGraph& component) {
        const MotionGraph* graph = library->findMotionGraph(component.graph);
        KAGAMI_ASSERT(graph != nullptr, "loadMotion() ran for every AnimationGraph");
        const auto* model = registry.get<Model>(entity);
        advance(component, *graph,
                model != nullptr ? library->findAnimation(model->asset) : nullptr);
    });
}

void passedEvents(const Registry& registry, const SimulationLibrary* library, Entity entity,
                  std::vector<std::string_view>& out) {
    const MotionParts parts = MotionParts::of(registry, entity);
    if (library == nullptr || parts.model == nullptr ||
        (parts.animator == nullptr && parts.graph == nullptr)) {
        return;
    }
    const AnimationSet* set = library->findAnimation(parts.model->asset);
    if (set == nullptr) {
        return;
    }
    if (parts.animator != nullptr) {
        if (const auto clip = clipOf(*set, *parts.animator)) {
            set->passedEvents(*clip, parts.animator->previousTime, parts.animator->time,
                              parts.animator->playback == Playback::Loop, out);
        }
        return;
    }
    if (parts.graph->layers == 0) {
        return;
    }
    const std::size_t top = parts.graph->layers - 1;
    const MotionGraph::State& state =
        library->findMotionGraph(parts.graph->graph)->states[parts.graph->states.at(top)];
    const Mix clips = mixOf(state, parts.graph->places.at(top), set);
    const std::size_t heavier = clips.t > 0.5F ? 1 : 0;
    if (const auto clip = clips.clips.at(heavier)) {
        set->passedEvents(*clip, parts.graph->previousPhases.at(top) * clips.seconds.at(heavier),
                          parts.graph->phases.at(top) * clips.seconds.at(heavier), state.loop, out);
    }
}

std::optional<GroundMotion> rootMotionOf(const Registry& registry, const SimulationLibrary* library,
                                         Entity entity) {
    const MotionParts parts = MotionParts::of(registry, entity);
    const bool asked = (parts.animator != nullptr && parts.animator->rootMotion != 0) ||
                       (parts.graph != nullptr && parts.graph->rootMotion != 0);
    const auto* transform = registry.get<Transform>(entity);
    if (!asked || library == nullptr || parts.model == nullptr || transform == nullptr) {
        return std::nullopt;
    }
    const AnimationSet* set = library->findAnimation(parts.model->asset);
    GroundMotion out;
    if (set == nullptr) {
        return out;
    }
    if (parts.graph != nullptr) {
        out = graphMotion(*parts.graph, *library->findMotionGraph(parts.graph->graph), *set);
    } else if (const auto clip = clipOf(*set, *parts.animator)) {
        out = set->rootMotion(*clip, parts.animator->previousTime, parts.animator->time,
                              parts.animator->playback == Playback::Loop);
    }
    out.x *= static_cast<double>(transform->scale.x);
    out.z *= static_cast<double>(transform->scale.z);
    return out;
}

void moveByRoot(Registry& registry, const SimulationLibrary* library) {
    if (library == nullptr) {
        return;
    }
    registry.each<Transform, const Model>([&](Entity entity, Transform& transform, const Model&) {
        const auto* body = registry.get<RigidBody>(entity);
        if (registry.get<Character>(entity) != nullptr ||
            (body != nullptr && body->motion != MotionType::Kinematic)) {
            return;
        }
        const auto motion = rootMotionOf(registry, library, entity);
        if (!motion) {
            return;
        }
        const Vec3 step = rotate(transform.rotation, Vec3{static_cast<float>(motion->x), 0.0F,
                                                          static_cast<float>(motion->z)});
        transform.position = transform.position + Vec3d{step.x, step.y, step.z};
        transform.rotation =
            normalize(transform.rotation *
                      quatFromAxisAngle({0.0F, 1.0F, 0.0F}, static_cast<float>(motion->yaw)));
    });
}

std::optional<std::string_view> graphSamples(const MotionGraph& graph,
                                             const AnimationGraph& component,
                                             const AnimationSet& set, double alpha,
                                             std::vector<animation::ClipSample>& out) {
    std::optional<std::string_view> unknown;
    const auto between = static_cast<float>(alpha);
    for (std::size_t i = 0; i < component.layers; ++i) {
        const MotionGraph::State& state = graph.states[component.states.at(i)];
        const float cover =
            i > 0 ? std::lerp(component.previousWeights.at(i), component.weights.at(i), between)
                  : 1.0F;
        if (cover >= 1.0F) {
            out.clear();
        }
        for (animation::ClipSample& below : out) {
            below.weight *= 1.0F - cover;
        }
        const Mix clips =
            mixOf(state, std::lerp(component.previousPlaces.at(i), component.places.at(i), between),
                  &set);
        const double phase =
            std::lerp(component.previousPhases.at(i), component.phases.at(i), alpha);
        for (std::size_t k = 0; k < clips.clips.size(); ++k) {
            const float weight = cover * (k == 0 ? 1.0F - clips.t : clips.t);
            if (weight > 0.0F) {
                unknown = clips.clips.at(k) ? unknown : std::optional(clips.names.at(k));
                out.push_back({.clip = clips.clips.at(k),
                               .seconds = phase * clips.seconds.at(k),
                               .loop = state.loop,
                               .weight = weight});
            }
        }
    }
    return unknown;
}

} // namespace kagami::runtime
