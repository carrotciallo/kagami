// SPDX-License-Identifier: Apache-2.0
#pragma once

// The commands that edit components: each validates everything before the registry changes, so that
// a failed command leaves no trace. World::execute() runs the others.

#include <kagami/core/error.hpp>
#include <kagami/runtime/world.hpp>

namespace kagami::runtime {

[[nodiscard]] Result<CommandResult> runCommand(Registry& registry, EntityPhysics& physics,
                                               const SpawnEntity& c);
[[nodiscard]] Result<CommandResult> runCommand(Registry& registry, EntityPhysics& physics,
                                               const SetTransform& c);
[[nodiscard]] Result<CommandResult> runCommand(Registry& registry, EntityPhysics& physics,
                                               const SetLight& c);
[[nodiscard]] Result<CommandResult> runCommand(Registry& registry, EntityPhysics& physics,
                                               const SetCamera& c);
[[nodiscard]] Result<CommandResult> runCommand(Registry& registry, EntityPhysics& physics,
                                               const SetRigidBody& c);
[[nodiscard]] Result<CommandResult> runCommand(Registry& registry, EntityPhysics& physics,
                                               const SetCharacterInput& c);
[[nodiscard]] Result<CommandResult> runCommand(Registry& registry, EntityPhysics& physics,
                                               const SetJoint& c);
[[nodiscard]] Result<CommandResult> runCommand(Registry& registry, EntityPhysics& physics,
                                               const SetCharacter& c);
[[nodiscard]] Result<CommandResult> runCommand(Registry& registry, const EntityPhysics& physics,
                                               const SetAnimator& c);
[[nodiscard]] Result<CommandResult> runCommand(Registry& registry, const EntityPhysics& physics,
                                               const SetAnimationGraph& c);
[[nodiscard]] Result<CommandResult> runCommand(Registry& registry, EntityPhysics& physics,
                                               const SetAudioSource& c);
[[nodiscard]] Result<CommandResult> runCommand(Registry& registry, EntityPhysics& physics,
                                               const SetAudioMix& c);
[[nodiscard]] Result<CommandResult> runCommand(Registry& registry, EntityPhysics& physics,
                                               const SetIkTarget& c);
[[nodiscard]] Result<CommandResult> runCommand(Registry& registry, EntityPhysics& physics,
                                               const SetFootIk& c);
[[nodiscard]] Result<CommandResult> runCommand(Registry& registry, EntityPhysics& physics,
                                               const SetVirtualCamera& c);
[[nodiscard]] Result<CommandResult> runCommand(Registry& registry, EntityPhysics& physics,
                                               const SetCameraRig& c);
[[nodiscard]] Result<CommandResult> runCommand(Registry& registry, const EntityPhysics& physics,
                                               const SetSequence& c);
[[nodiscard]] Result<CommandResult> runCommand(Registry& registry, EntityPhysics& physics,
                                               const SetNavBlocker& c);
[[nodiscard]] Result<CommandResult> runCommand(Registry& registry, EntityPhysics& physics,
                                               const SetNavAgent& c);
[[nodiscard]] Result<CommandResult> runCommand(Registry& registry, EntityPhysics& physics,
                                               const SetNavigation& c);

} // namespace kagami::runtime
