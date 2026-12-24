// SPDX-License-Identifier: Apache-2.0
#pragma once

// What clips do in a tick besides being drawn (docs/gameplay.md §6): animation graphs, clip events
// and root motion.

#include <kagami/animation/animation_set.hpp>
#include <kagami/core/error.hpp>
#include <kagami/runtime/components.hpp>
#include <kagami/runtime/ecs.hpp>
#include <kagami/runtime/simulation_library.hpp>

#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace kagami::runtime {

/// The components that say what an entity plays; null when it has none.
struct MotionParts {
    const Model* model = nullptr;
    const Animator* animator = nullptr;
    const AnimationGraph* graph = nullptr;
    [[nodiscard]] static MotionParts of(const Registry& registry, Entity entity);
};
/// Loads the clips and the graph that ticks need for `parts` and checks the graph component
/// against its asset. Without a library, an Animator only counts time and a graph is an error.
[[nodiscard]] Result<void> loadMotion(SimulationLibrary* library, const MotionParts& parts);

/// The latest tick becomes the previous one too: nothing to interpolate.
void settle(AnimationGraph& component) noexcept;
/// Starts the playback of a new `entity` with no history: its animator, graph and camera rig.
void settlePlayback(Registry& registry, Entity entity) noexcept;
/// Transitions, fades and phases of every AnimationGraph, for one tick.
void advanceGraphs(Registry& registry, const SimulationLibrary* library);

/// Appends the names of the clip events that `entity` passed in this tick.
void passedEvents(const Registry& registry, const SimulationLibrary* library, Entity entity,
                  std::vector<std::string_view>& out);

/// How the root of its clips moves `entity` in this tick, in the frame of the entity, scaled like
/// it; none when it does not ask for root motion.
[[nodiscard]] std::optional<animation::GroundMotion>
rootMotionOf(const Registry& registry, const SimulationLibrary* library, Entity entity);
/// Moves the entities with root motion that are not characters. stepPhysics() moves those.
void moveByRoot(Registry& registry, const SimulationLibrary* library);

/// Puts into `out`, which is empty, what `component` shows at `alpha` between its last two ticks;
/// `set` holds the clips that are drawn. Returns a clip that `set` lacks, if any.
std::optional<std::string_view> graphSamples(const MotionGraph& graph,
                                             const AnimationGraph& component,
                                             const animation::AnimationSet& set, double alpha,
                                             std::vector<animation::ClipSample>& out);

} // namespace kagami::runtime
