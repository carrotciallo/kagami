// SPDX-License-Identifier: Apache-2.0
#include "physics_sync.hpp"

#include <kagami/core/assert.hpp>

#include <cmath>
#include <format>
#include <numbers>
#include <string>

namespace kagami::runtime {
namespace {

[[nodiscard]] bool positive(float value) noexcept {
    return std::isfinite(value) && value > 0.0F;
}

/// Shape sizes (m) and densities (kg/m³) whose masses and inertias stay finite and non-zero.
constexpr float kMinSize = 1e-3F;
constexpr float kMaxSize = 1e4F;
constexpr float kMinDensity = 1e-2F;
constexpr float kMaxDensity = 1e5F;

[[nodiscard]] bool size(float value) noexcept {
    return value >= kMinSize && value <= kMaxSize; // False for NaN.
}

/// Finite position and a normalized rotation. Commands and scene loading normalize
/// placements, so anything else is damaged input.
[[nodiscard]] bool placed(const Transform& transform) noexcept {
    const Vec3d& p = transform.position;
    const Quat& q = transform.rotation;
    const float lengthSq = (q.x * q.x) + (q.y * q.y) + (q.z * q.z) + (q.w * q.w);
    return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z) &&
           std::abs(lengthSq - 1.0F) <= 1e-5F; // False for NaN.
}

[[nodiscard]] physics::BodyId bodyId(Entity entity) noexcept {
    return physics::BodyId{entity.index()};
}

[[nodiscard]] physics::CharacterId characterId(Entity entity) noexcept {
    return physics::CharacterId{entity.index()};
}

[[nodiscard]] physics::Pose pose(const Transform& transform) noexcept {
    return {.position = transform.position, .rotation = transform.rotation};
}

[[nodiscard]] physics::Motion motion(MotionType type) noexcept {
    switch (type) {
    case MotionType::Static:
        return physics::Motion::Static;
    case MotionType::Kinematic:
        return physics::Motion::Kinematic;
    case MotionType::Dynamic:
        return physics::Motion::Dynamic;
    }
    KAGAMI_ASSERT(false, "invalid MotionType");
    return physics::Motion::Static;
}

[[nodiscard]] physics::ShapeType shape(ShapeKind kind) noexcept {
    switch (kind) {
    case ShapeKind::Box:
        return physics::ShapeType::Box;
    case ShapeKind::Sphere:
        return physics::ShapeType::Sphere;
    case ShapeKind::Capsule:
        return physics::ShapeType::Capsule;
    }
    KAGAMI_ASSERT(false, "invalid ShapeKind");
    return physics::ShapeType::Box;
}

} // namespace

Result<physics::World> createPhysics(JobSystem* jobs) {
    return physics::World::create(
        {.maxBodies = kMaxPhysicsIndex, .maxCharacters = kMaxPhysicsIndex}, jobs);
}

Result<void> validateRigidBody(const RigidBody& body) {
    const bool sized = [&body] {
        switch (body.shape) {
        case ShapeKind::Box:
            return size(body.halfExtents.x) && size(body.halfExtents.y) && size(body.halfExtents.z);
        case ShapeKind::Sphere:
            return size(body.radius);
        case ShapeKind::Capsule:
            return size(body.radius) && size(body.halfHeight);
        }
        return false;
    }();
    if (!sized) {
        return makeError(
            ErrorCode::InvalidArgument,
            std::format("rigid body shape sizes must be in [{}, {}] m", kMinSize, kMaxSize));
    }
    if (!std::isfinite(body.friction) || body.friction < 0.0F || !std::isfinite(body.restitution) ||
        body.restitution < 0.0F || body.restitution > 1.0F || !(body.density >= kMinDensity) ||
        !(body.density <= kMaxDensity)) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("rigid body needs friction >= 0, restitution in [0, 1] and "
                                     "density in [{}, {}] kg/m^3",
                                     kMinDensity, kMaxDensity));
    }
    return {};
}

Result<void> validateCharacter(const Character& character) {
    if (!size(character.radius) || !size(character.halfHeight) || !positive(character.maxSlope) ||
        character.maxSlope >= std::numbers::pi_v<float> / 2.0F) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("character needs sizes in [{}, {}] m and 0 < maxSlope < pi/2",
                                     kMinSize, kMaxSize));
    }
    return {};
}

Result<void> validateCharacterInput(const CharacterInput& input) {
    const Vec3& v = input.velocity;
    if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z) ||
        !std::isfinite(input.jumpSpeed) || input.jumpSpeed < 0.0F) {
        return makeError(ErrorCode::InvalidArgument,
                         "character input needs a finite velocity and jumpSpeed >= 0");
    }
    return {};
}

Result<void> validatePhysicsIndex(std::uint32_t index) {
    if (index >= kMaxPhysicsIndex) {
        return makeError(
            ErrorCode::OutOfMemory,
            std::format("physics entities need an entity index below {}", kMaxPhysicsIndex));
    }
    return {};
}

physics::ShapeDesc shapeOf(const RigidBody& body) noexcept {
    return {.type = shape(body.shape),
            .halfExtents = body.halfExtents,
            .radius = body.radius,
            .halfHeight = body.halfHeight};
}

void addBody(physics::World& physics, Entity entity, const RigidBody& body,
             const Transform& transform, const physics::BodyState& state) {
    const physics::BodyDesc desc{
        .shape = shapeOf(body),
        .motion = motion(body.motion),
        .pose = pose(transform),
        .linearVelocity = state.linearVelocity,
        .angularVelocity = state.angularVelocity,
        .friction = body.friction,
        .restitution = body.restitution,
        .density = body.density,
    };
    // Components are validated at the command and scene boundaries.
    const bool added = physics.addBody(desc, bodyId(entity)).has_value();
    KAGAMI_ASSERT(added, "validated rigid body rejected by physics");
}

void addCharacter(physics::World& physics, Entity entity, const Character& character,
                  const Transform& transform) {
    const physics::CharacterDesc desc{.radius = character.radius,
                                      .halfHeight = character.halfHeight,
                                      .maxSlope = character.maxSlope,
                                      .pose = pose(transform)};
    const bool added = physics.addCharacter(desc, characterId(entity)).has_value();
    KAGAMI_ASSERT(added, "validated character rejected by physics");
}

void removePhysics(physics::World& physics, const Registry& registry, Entity entity) {
    if (registry.get<RigidBody>(entity) != nullptr) {
        physics.removeBody(bodyId(entity));
    }
    if (registry.get<Character>(entity) != nullptr) {
        physics.removeCharacter(characterId(entity));
    }
}

void teleportPhysics(physics::World& physics, const Registry& registry, Entity entity,
                     const Transform& transform) {
    if (registry.get<RigidBody>(entity) != nullptr) {
        physics.teleport(bodyId(entity), pose(transform));
    }
    if (registry.get<Character>(entity) != nullptr) {
        physics.teleportCharacter(characterId(entity), pose(transform));
    }
}

void replaceBody(physics::World& physics, Entity entity, const RigidBody& body) {
    const physics::BodyState state = physics.bodyState(bodyId(entity));
    physics.removeBody(bodyId(entity));
    addBody(physics, entity, body,
            Transform{.position = state.pose.position, .rotation = state.pose.rotation}, state);
}

namespace {

/// The components of a physics entity read from a scene or snapshot.
[[nodiscard]] Result<void> validateEntity(const Registry& registry, Entity entity) {
    const auto* body = registry.get<RigidBody>(entity);
    const auto* character = registry.get<Character>(entity);
    if (body != nullptr && character != nullptr) {
        return makeError(ErrorCode::InvalidArgument, std::string(kBodyOrCharacter));
    }
    const auto* transform = registry.get<Transform>(entity);
    if (transform == nullptr || !placed(*transform)) {
        return makeError(ErrorCode::InvalidArgument,
                         "physics entities need a Transform with a finite position and a unit "
                         "rotation");
    }
    if (const auto* input = registry.get<CharacterInput>(entity); input != nullptr) {
        if (auto valid = validateCharacterInput(*input); !valid) {
            return valid;
        }
    }
    if (auto valid = validatePhysicsIndex(entity.index()); !valid) {
        return valid;
    }
    return body != nullptr ? validateRigidBody(*body) : validateCharacter(*character);
}

} // namespace

Result<void> rebuildPhysics(physics::World& physics, const Registry& registry) {
    physics.clear();
    for (const Entity entity : registry.entities()) {
        const auto* body = registry.get<RigidBody>(entity);
        const auto* character = registry.get<Character>(entity);
        if (body == nullptr && character == nullptr) {
            continue;
        }
        if (auto valid = validateEntity(registry, entity); !valid) {
            return valid;
        }
        const Transform& transform = *registry.get<Transform>(entity);
        if (body != nullptr) {
            addBody(physics, entity, *body, transform);
        } else {
            addCharacter(physics, entity, *character, transform);
        }
    }
    return {};
}

void stepPhysics(physics::World& physics, Registry& registry, float seconds,
                 std::vector<physics::CharacterMove>& moves) {
    registry.each<const Transform, const RigidBody>(
        [&](Entity entity, const Transform& transform, const RigidBody& body) {
            if (body.motion == MotionType::Kinematic) {
                physics.moveKinematic(bodyId(entity), pose(transform), seconds);
            }
        });
    moves.clear();
    registry.each<const Character, CharacterInput>([&](Entity entity, const Character&,
                                                       CharacterInput& input) {
        moves.push_back(
            {.id = characterId(entity), .velocity = input.velocity, .jumpSpeed = input.jumpSpeed});
        input.jumpSpeed = 0.0F;
    });

    physics.step(seconds, moves);

    registry.each<Transform, const RigidBody>(
        [&](Entity entity, Transform& transform, const RigidBody& body) {
            if (body.motion == MotionType::Dynamic) {
                const physics::Pose current = physics.bodyState(bodyId(entity)).pose;
                transform.position = current.position;
                transform.rotation = current.rotation;
            }
        });
    registry.each<Transform, const Character>(
        [&](Entity entity, Transform& transform, const Character&) {
            transform.position = physics.characterPose(characterId(entity)).position;
        });
}

} // namespace kagami::runtime
