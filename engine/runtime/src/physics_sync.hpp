// SPDX-License-Identifier: Apache-2.0
#pragma once

// ECS <-> Tier 1 physics (Charter §15, docs/data_model.md §2). RigidBody and Character
// components are the configuration truth; the physics world holds step state only. A body's or
// character's physics id is its entity index, so a registry snapshot fully determines the
// physics topology: rollback rebuilds it from the registry and restores the step state.

#include <kagami/core/error.hpp>
#include <kagami/physics/world.hpp>
#include <kagami/runtime/ecs.hpp>

#include <cstdint>
#include <string_view>
#include <vector>

namespace kagami::runtime {

/// Entity indices at or above this cannot carry RigidBody or Character.
inline constexpr std::uint32_t kMaxPhysicsIndex = 16384;
/// A character's capsule would collide with its own entity's body.
inline constexpr std::string_view kBodyOrCharacter =
    "an entity carries a RigidBody or a Character, not both";

[[nodiscard]] Result<physics::World> createPhysics(JobSystem* jobs);

[[nodiscard]] Result<void> validateRigidBody(const RigidBody& body);
[[nodiscard]] Result<void> validateCharacter(const Character& character);
[[nodiscard]] Result<void> validateCharacterInput(const CharacterInput& input);
[[nodiscard]] Result<void> validatePhysicsIndex(std::uint32_t index);

/// The collision shape of a RigidBody.
[[nodiscard]] physics::ShapeDesc shapeOf(const RigidBody& body) noexcept;
/// Adds the physics body of a validated RigidBody at `transform`, keeping `state`'s velocities.
void addBody(physics::World& physics, Entity entity, const RigidBody& body,
             const Transform& transform, const physics::BodyState& state = {});
void addCharacter(physics::World& physics, Entity entity, const Character& character,
                  const Transform& transform);

/// Removes the entity's body and character, if any (call before destroying it).
void removePhysics(physics::World& physics, const Registry& registry, Entity entity);
/// Places the entity's body and character, if any, at `transform` with zero velocity.
void teleportPhysics(physics::World& physics, const Registry& registry, Entity entity,
                     const Transform& transform);
/// Replaces the entity's body with a validated `body`, keeping position and velocities.
void replaceBody(physics::World& physics, Entity entity, const RigidBody& body);

/// Clears `physics` and recreates every body and character of `registry` at rest, validating
/// their components (scene and snapshot input).
[[nodiscard]] Result<void> rebuildPhysics(physics::World& physics, const Registry& registry);

/// One physics tick: kinematic bodies follow their Transform, characters take CharacterInput
/// (a jump is consumed), then dynamic bodies and characters write their Transform back.
/// `moves` is reusable scratch.
void stepPhysics(physics::World& physics, Registry& registry, float seconds,
                 std::vector<physics::CharacterMove>& moves);

} // namespace kagami::runtime
