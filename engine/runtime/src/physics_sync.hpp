// SPDX-License-Identifier: Apache-2.0
#pragma once

// ECS <-> Tier 1 physics (Charter §15, docs/data_model.md §6). RigidBody and Character
// components are the configuration truth; the physics world holds step state only. Physics ids
// are dense and independent of entity indices: a new body or character takes the lowest free
// id, and EntityPhysics maps entities to them. The mapping is saved with the step state, so a
// rollback rebuilds the world from the registry under the ids of the original run.

#include <kagami/core/binary_io.hpp>
#include <kagami/core/error.hpp>
#include <kagami/core/math.hpp>
#include <kagami/physics/world.hpp>
#include <kagami/runtime/ecs.hpp>
#include <kagami/runtime/simulation_library.hpp>
#include <kagami/runtime/world.hpp>

#include <cmath>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace kagami::runtime {

/// Whether physics can place something at `v`.
[[nodiscard]] inline bool inWorld(const Vec3d& v) noexcept {
    const auto within = [](double x) { return std::abs(x) <= physics::kMaxCoordinate; };
    return within(v.x) && within(v.y) && within(v.z); // False for NaN.
}

/// Capacity of the physics world: bodies, among them one per character, and characters, whatever
/// the entity indices.
inline constexpr std::uint32_t kMaxBodies = 16384;
inline constexpr std::uint32_t kMaxCharacters = 16384;
/// A character's capsule would collide with its own entity's body.
inline constexpr std::string_view kBodyOrCharacter =
    "an entity carries a RigidBody or a Character, not both";

[[nodiscard]] Result<EntityPhysics> createPhysics(JobSystem* jobs, SimulationLibrary* library);

[[nodiscard]] Result<void> validateRigidBody(const RigidBody& body);
/// Validates `body` and loads the collider and the material it names from `library`, or fails when
/// that is null.
[[nodiscard]] Result<void> loadRigidBody(SimulationLibrary* library, const RigidBody& body);
[[nodiscard]] Result<void> validateCharacter(const Character& character);
[[nodiscard]] Result<void> validateCharacterInput(const CharacterInput& input);
/// Fails when the world has no room for that many more bodies, those of characters included, and
/// characters.
[[nodiscard]] Result<void> validatePhysicsSize(std::size_t bodies, std::size_t characters);
[[nodiscard]] Result<void> validateRoom(const EntityPhysics& physics, std::size_t bodies,
                                        std::size_t characters);

/// The body of an entity with a RigidBody or a Character, and the character of the latter.
[[nodiscard]] physics::BodyId bodyOf(const EntityPhysics& physics, Entity entity);
[[nodiscard]] physics::CharacterId characterOf(const EntityPhysics& physics, Entity entity);

/// None when `entity` has no Character.
[[nodiscard]] std::optional<CharacterState>
characterStateOf(const EntityPhysics& physics, const Registry& registry, Entity entity);

/// The collision shape of a RigidBody that loadRigidBody() accepted.
[[nodiscard]] physics::ShapeDesc shapeOf(const EntityPhysics& physics, const RigidBody& body);
/// Adds the physics body of a RigidBody that loadRigidBody() accepted at `transform` under the
/// lowest free id, keeping `state`'s velocities. The world has room (validateRoom()).
void addBody(EntityPhysics& physics, Entity entity, const RigidBody& body,
             const Transform& transform, const physics::BodyState& state = {});
void addCharacter(EntityPhysics& physics, Entity entity, const Character& character,
                  const Transform& transform);

/// Removes the entity's body, character and joint, if any (call before destroying it).
void removePhysics(EntityPhysics& physics, const Registry& registry, Entity entity);
/// Places the entity's body and character, if any, at `transform` with zero velocity.
void teleportPhysics(EntityPhysics& physics, const Registry& registry, Entity entity,
                     const Transform& transform);
/// Replaces the entity's body with a validated `body`, keeping position and velocities.
void replaceBody(EntityPhysics& physics, Entity entity, const RigidBody& body);

/// Replaces the entity's character with a validated one, keeping position and velocity.
void replaceCharacter(EntityPhysics& physics, Entity entity, const Character& character);

// joint_sync.cpp

/// The physics joint of an entity with a Joint.
[[nodiscard]] constexpr physics::JointId jointOf(Entity entity) noexcept {
    return {entity.index()};
}
/// The ranges of a Joint, wherever it comes from.
[[nodiscard]] Result<void> validateJoint(const Joint& joint);
/// validateJoint(), and that it can act on the bodies of the entities it names.
[[nodiscard]] Result<void> validateNewJoint(const Registry& registry, const Joint& joint);
/// Brings the physics joint of `entity`, which has a Joint, up to date: it exists while both
/// entities have bodies and one of them is dynamic.
void syncJoint(EntityPhysics& physics, const Registry& registry, Entity entity);
/// The same for the joints that name `body`, after its body was replaced.
void syncJointsOf(EntityPhysics& physics, const Registry& registry, Entity body);
/// The same for every Joint, once all bodies exist.
void syncJoints(EntityPhysics& physics, const Registry& registry);
/// Clears both entities of the Joints that name `removed`: a dangling `b` must not turn into 0,
/// the world, in a saved scene.
void detachJoints(Registry& registry, Entity removed);

/// Clears `physics` and recreates every body, character and joint of `registry` at rest under fresh
/// ids in entity-index order, validating their components (scene input).
[[nodiscard]] Result<void> rebuildPhysics(EntityPhysics& physics, const Registry& registry);
/// The entity physics ids, then the physics step state (Snapshot::physics).
void savePhysics(const EntityPhysics& physics, BinaryWriter& out);
/// Clears `physics`, recreates every body, character and joint of `registry` at rest under the ids
/// saved in `saved` (savePhysics() output), in entity-index order, then restores the step
/// state. Fails when the components are invalid or the saved ids do not match `registry`.
[[nodiscard]] Result<void> restorePhysics(EntityPhysics& physics, const Registry& registry,
                                          std::span<const std::byte> saved);

/// One physics tick: kinematic bodies follow their Transform, characters take CharacterInput
/// (a jump is consumed), then dynamic bodies and characters write their Transform back.
/// `moves` is reusable scratch. Fails if physics overflows a preallocated contact or pair limit.
[[nodiscard]] Result<void> stepPhysics(EntityPhysics& physics, Registry& registry, float seconds,
                                       std::vector<physics::CharacterMove>& moves);

} // namespace kagami::runtime
