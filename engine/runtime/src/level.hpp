// SPDX-License-Identifier: Apache-2.0
#pragma once

// Levels and saved games (docs/gameplay.md §5).

#include <kagami/core/error.hpp>
#include <kagami/runtime/world.hpp>

#include <vector>

namespace kagami::runtime {

/// Whether `scene` (SimulationLibrary::prefab()) and the entities to keep make a valid world.
[[nodiscard]] Result<void> validateLevel(const Registry& registry, const Registry& scene,
                                         const LoadLevel& command);
/// Replaces the world before `tick` and returns the first entity of the scene. The command is
/// valid.
Entity loadLevel(Registry& registry, EntityPhysics& physics, std::vector<Message>& messages,
                 const Registry& scene, const LoadLevel& command, std::uint64_t tick);

/// The saved game of a world whose level is `scene`.
[[nodiscard]] SavedState saveState(const Registry& registry, const Registry& scene);
/// RestoreState; a failure changes nothing.
[[nodiscard]] Result<void> restoreState(Registry& registry, EntityPhysics& physics,
                                        std::vector<Message>& messages, const SavedState& state);

} // namespace kagami::runtime
