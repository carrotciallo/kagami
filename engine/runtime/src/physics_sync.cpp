// SPDX-License-Identifier: Apache-2.0
#include "physics_sync.hpp"

#include <kagami/core/assert.hpp>

#include <algorithm>
#include <cmath>
#include <format>
#include <numbers>
#include <string>
#include <utility>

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

[[nodiscard]] bool finite(const Vec3& v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

/// Bits of RigidBody::lockedAxes.
constexpr std::uint32_t kAllAxes = 0x3FU;

[[nodiscard]] Result<void> validateGroups(std::uint32_t groups, std::uint32_t collidesWith) {
    if (((groups | collidesWith) & ~physics::kAllGroups) != 0) {
        return makeError(ErrorCode::InvalidArgument,
                         "collision groups and masks use bits 0 to 14 only");
    }
    return {};
}

/// The settings that only some motion types can use.
[[nodiscard]] Result<void> validateMotion(const RigidBody& body) {
    const bool dynamic = body.motion == MotionType::Dynamic;
    const bool sensor = body.role == BodyRole::Sensor;
    if (sensor && dynamic) {
        return makeError(ErrorCode::InvalidArgument, "a sensor must be Static or Kinematic");
    }
    if (body.sweep == SweepMode::Linear && !dynamic) {
        return makeError(ErrorCode::InvalidArgument, "sweep Linear needs a Dynamic body");
    }
    if (body.lockedAxes != 0 && (!dynamic || body.lockedAxes >= kAllAxes)) {
        return makeError(ErrorCode::InvalidArgument,
                         "lockedAxes needs a Dynamic body and leaves one of bits 0 to 5 free");
    }
    if (!(body.linearDamping >= 0.0F) || !std::isfinite(body.linearDamping) ||
        !(body.angularDamping >= 0.0F) || !std::isfinite(body.angularDamping) ||
        !std::isfinite(body.gravityFactor)) {
        return makeError(ErrorCode::InvalidArgument,
                         "rigid body needs damping >= 0 and a finite gravityFactor");
    }
    return {};
}

/// Sets the entry of `entity` in a by-entity-index table.
template <typename Id>
void setEntry(std::vector<Id>& table, Entity entity, Id id) {
    if (table.size() <= entity.index()) {
        table.resize(std::size_t{entity.index()} + 1);
    }
    table[entity.index()] = id;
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

Result<EntityPhysics> createPhysics(JobSystem* jobs) {
    auto world =
        physics::World::create({.maxBodies = kMaxBodies, .maxCharacters = kMaxCharacters}, jobs);
    if (!world) {
        return std::unexpected(world.error());
    }
    return EntityPhysics{
        .world = std::move(*world), .bodyOf = {}, .characterOf = {}, .ownerOf = {}};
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
    const Quat& q = body.offsetRotation;
    const float lengthSq = (q.x * q.x) + (q.y * q.y) + (q.z * q.z) + (q.w * q.w);
    if (!finite(body.offset) || !(std::abs(lengthSq - 1.0F) <= 1e-4F)) {
        return makeError(ErrorCode::InvalidArgument,
                         "rigid body needs a finite offset and a unit offsetRotation");
    }
    if (auto groups = validateGroups(body.groups, body.collidesWith); !groups) {
        return groups;
    }
    return validateMotion(body);
}

Result<void> validateCharacter(const Character& character) {
    if (!size(character.radius) || !size(character.halfHeight) || !positive(character.maxSlope) ||
        character.maxSlope >= std::numbers::pi_v<float> / 2.0F) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("character needs sizes in [{}, {}] m and 0 < maxSlope < pi/2",
                                     kMinSize, kMaxSize));
    }
    return validateGroups(character.groups, character.collidesWith);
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

Result<void> validateRoom(const EntityPhysics& physics, bool character) {
    if (character ? physics.world.characterCount() >= kMaxCharacters
                  : physics.world.bodyCount() >= kMaxBodies) {
        return makeError(ErrorCode::OutOfMemory,
                         std::format("the physics world holds at most {} bodies and {} characters",
                                     kMaxBodies, kMaxCharacters));
    }
    return {};
}

physics::BodyId bodyOf(const EntityPhysics& physics, Entity entity) {
    KAGAMI_ASSERT(entity.index() < physics.bodyOf.size() &&
                      physics.bodyOf[entity.index()].isValid(),
                  "entity has no physics body");
    return physics.bodyOf[entity.index()];
}

physics::CharacterId characterOf(const EntityPhysics& physics, Entity entity) {
    KAGAMI_ASSERT(entity.index() < physics.characterOf.size() &&
                      physics.characterOf[entity.index()].isValid(),
                  "entity has no physics character");
    return physics.characterOf[entity.index()];
}

physics::ShapeDesc shapeOf(const RigidBody& body) noexcept {
    return {.type = shape(body.shape),
            .halfExtents = body.halfExtents,
            .radius = body.radius,
            .halfHeight = body.halfHeight,
            .offset = body.offset,
            .rotation = normalize(body.offsetRotation)};
}

namespace {

/// Adds a body under `id` (the lowest free one when invalid) and maps the entity to it. The
/// components are validated and the id is free.
void insertBody(EntityPhysics& physics, Entity entity, const RigidBody& body,
                const Transform& transform, const physics::BodyState& state, physics::BodyId id) {
    const physics::BodyDesc desc{
        .shape = shapeOf(body),
        .motion = motion(body.motion),
        .pose = pose(transform),
        .linearVelocity = state.linearVelocity,
        .angularVelocity = state.angularVelocity,
        .friction = body.friction,
        .restitution = body.restitution,
        .density = body.density,
        .collision = {.groups = body.groups, .collidesWith = body.collidesWith},
        .role = body.role == BodyRole::Sensor ? physics::Role::Sensor : physics::Role::Solid,
        .sweep =
            body.sweep == SweepMode::Linear ? physics::Sweep::Linear : physics::Sweep::Discrete,
        .linearDamping = body.linearDamping,
        .angularDamping = body.angularDamping,
        .gravityFactor = body.gravityFactor,
        .lockedAxes = body.lockedAxes,
    };
    const auto added = physics.world.addBody(desc, id);
    KAGAMI_ASSERT(added.has_value(), "validated rigid body rejected by physics");
    const physics::BodyId slot = added.value_or(physics::BodyId{});
    setEntry(physics.bodyOf, entity, slot);
    if (physics.ownerOf.size() <= slot.value) {
        physics.ownerOf.resize(std::size_t{slot.value} + 1);
    }
    physics.ownerOf[slot.value] = entity;
}

void insertCharacter(EntityPhysics& physics, Entity entity, const Character& character,
                     const Transform& transform, physics::CharacterId id) {
    const physics::CharacterDesc desc{
        .radius = character.radius,
        .halfHeight = character.halfHeight,
        .maxSlope = character.maxSlope,
        .collision = {.groups = character.groups, .collidesWith = character.collidesWith},
        .pose = pose(transform)};
    const auto added = physics.world.addCharacter(desc, id);
    KAGAMI_ASSERT(added.has_value(), "validated character rejected by physics");
    setEntry(physics.characterOf, entity, added.value_or(physics::CharacterId{}));
}

void clearPhysics(EntityPhysics& physics) {
    physics.world.clear();
    physics.bodyOf.clear();
    physics.characterOf.clear();
    physics.ownerOf.clear();
}

} // namespace

void addBody(EntityPhysics& physics, Entity entity, const RigidBody& body,
             const Transform& transform, const physics::BodyState& state) {
    insertBody(physics, entity, body, transform, state, {});
}

void addCharacter(EntityPhysics& physics, Entity entity, const Character& character,
                  const Transform& transform) {
    insertCharacter(physics, entity, character, transform, {});
}

void removePhysics(EntityPhysics& physics, const Registry& registry, Entity entity) {
    if (registry.get<RigidBody>(entity) != nullptr) {
        const physics::BodyId id = bodyOf(physics, entity);
        physics.world.removeBody(id);
        physics.bodyOf[entity.index()] = {};
        physics.ownerOf[id.value] = {};
    }
    if (registry.get<Character>(entity) != nullptr) {
        physics.world.removeCharacter(characterOf(physics, entity));
        physics.characterOf[entity.index()] = {};
    }
}

void teleportPhysics(EntityPhysics& physics, const Registry& registry, Entity entity,
                     const Transform& transform) {
    if (registry.get<RigidBody>(entity) != nullptr) {
        physics.world.teleport(bodyOf(physics, entity), pose(transform));
    }
    if (registry.get<Character>(entity) != nullptr) {
        physics.world.teleportCharacter(characterOf(physics, entity), pose(transform));
    }
}

void replaceBody(EntityPhysics& physics, Entity entity, const RigidBody& body) {
    const physics::BodyId id = bodyOf(physics, entity);
    const physics::BodyState state = physics.world.bodyState(id);
    physics.world.removeBody(id);
    physics.ownerOf[id.value] = {};
    // The new body takes the lowest free id, which the removal just made room for.
    addBody(physics, entity, body,
            Transform{.position = state.pose.position, .rotation = state.pose.rotation}, state);
}

namespace {

/// The components of a physics entity read from a scene or snapshot.
[[nodiscard]] Result<void> validateEntity(const EntityPhysics& physics, const Registry& registry,
                                          Entity entity) {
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
    if (auto room = validateRoom(physics, character != nullptr); !room) {
        return room;
    }
    return body != nullptr ? validateRigidBody(*body) : validateCharacter(*character);
}

/// An entity's id as saved by savePhysics().
struct SavedId {
    std::uint32_t entity = 0;
    std::uint32_t id = 0;
    std::uint8_t generation = 0; ///< Bodies only.
};

/// Reads savePhysics() id entries; fails `in` unless entity indices ascend and the ids are
/// distinct and below `capacity`.
[[nodiscard]] std::vector<SavedId> readIds(BinaryReader& in, bool bodies, std::uint32_t capacity) {
    std::vector<SavedId> ids;
    std::vector<bool> taken;
    const std::uint32_t count = in.u32();
    for (std::uint32_t i = 0; i < count && in.ok(); ++i) {
        SavedId saved{.entity = in.u32(), .id = in.u32()};
        if (bodies) {
            saved.generation = in.u8();
        }
        if (!in.ok() || (!ids.empty() && saved.entity <= ids.back().entity) ||
            saved.id >= capacity || (saved.id < taken.size() && taken[saved.id])) {
            in.fail();
            break;
        }
        if (taken.size() <= saved.id) {
            taken.resize(std::size_t{saved.id} + 1, false);
        }
        taken[saved.id] = true;
        ids.push_back(saved);
    }
    return ids;
}

} // namespace

Result<void> rebuildPhysics(EntityPhysics& physics, const Registry& registry) {
    clearPhysics(physics);
    for (const Entity entity : registry.entities()) {
        const auto* body = registry.get<RigidBody>(entity);
        const auto* character = registry.get<Character>(entity);
        if (body == nullptr && character == nullptr) {
            continue;
        }
        if (auto valid = validateEntity(physics, registry, entity); !valid) {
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

void savePhysics(const EntityPhysics& physics, BinaryWriter& out) {
    out.u32(physics.world.bodyCount());
    for (std::uint32_t index = 0; index < physics.bodyOf.size(); ++index) {
        if (const physics::BodyId id = physics.bodyOf[index]; id.isValid()) {
            out.u32(index);
            out.u32(id.value);
            out.u8(id.generation);
        }
    }
    out.u32(physics.world.characterCount());
    for (std::uint32_t index = 0; index < physics.characterOf.size(); ++index) {
        if (const physics::CharacterId id = physics.characterOf[index]; id.isValid()) {
            out.u32(index);
            out.u32(id.value);
        }
    }
    physics.world.saveState(out);
}

Result<void> restorePhysics(EntityPhysics& physics, const Registry& registry,
                            std::span<const std::byte> saved) {
    const auto malformed = [] {
        return makeError(ErrorCode::InvalidArgument,
                         "physics ids of the snapshot do not match its registry");
    };
    BinaryReader in(saved);
    const std::vector<SavedId> bodies = readIds(in, true, kMaxBodies);
    const std::vector<SavedId> characters = readIds(in, false, kMaxCharacters);
    if (!in.ok()) {
        return malformed();
    }
    clearPhysics(physics);
    // In entity-index order, each physics entity takes the next saved id of its kind.
    auto nextBody = bodies.begin();
    auto nextCharacter = characters.begin();
    for (const Entity entity : registry.entities()) {
        const auto* body = registry.get<RigidBody>(entity);
        const auto* character = registry.get<Character>(entity);
        if (body == nullptr && character == nullptr) {
            continue;
        }
        if (auto valid = validateEntity(physics, registry, entity); !valid) {
            return valid;
        }
        const Transform& transform = *registry.get<Transform>(entity);
        if (body != nullptr) {
            if (nextBody == bodies.end() || nextBody->entity != entity.index()) {
                return malformed();
            }
            insertBody(physics, entity, *body, transform, {},
                       {.value = nextBody->id, .generation = nextBody->generation});
            ++nextBody;
        } else {
            if (nextCharacter == characters.end() || nextCharacter->entity != entity.index()) {
                return malformed();
            }
            insertCharacter(physics, entity, *character, transform,
                            physics::CharacterId{nextCharacter->id});
            ++nextCharacter;
        }
    }
    if (nextBody != bodies.end() || nextCharacter != characters.end()) {
        return malformed();
    }
    return physics.world.restoreState(in.bytes(in.remaining()));
}

void stepPhysics(EntityPhysics& physics, Registry& registry, float seconds,
                 std::vector<physics::CharacterMove>& moves) {
    registry.each<const Transform, const RigidBody>(
        [&](Entity entity, const Transform& transform, const RigidBody& body) {
            if (body.motion == MotionType::Kinematic) {
                physics.world.moveKinematic(bodyOf(physics, entity), pose(transform), seconds);
            }
        });
    moves.clear();
    registry.each<const Character, CharacterInput>(
        [&](Entity entity, const Character&, CharacterInput& input) {
            moves.push_back({.id = characterOf(physics, entity),
                             .velocity = input.velocity,
                             .jumpSpeed = input.jumpSpeed});
            input.jumpSpeed = 0.0F;
        });

    physics.world.step(seconds, moves);

    registry.each<Transform, const RigidBody>(
        [&](Entity entity, Transform& transform, const RigidBody& body) {
            if (body.motion == MotionType::Dynamic) {
                const physics::Pose current = physics.world.bodyState(bodyOf(physics, entity)).pose;
                transform.position = current.position;
                transform.rotation = current.rotation;
            }
        });
    registry.each<Transform, const Character>(
        [&](Entity entity, Transform& transform, const Character&) {
            transform.position = physics.world.characterPose(characterOf(physics, entity)).position;
        });
}

} // namespace kagami::runtime
