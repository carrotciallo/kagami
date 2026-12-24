// SPDX-License-Identifier: Apache-2.0
#include "physics_sync.hpp"

#include "animate.hpp"

#include <kagami/core/assert.hpp>

#include <algorithm>
#include <array>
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
/// Friction, damping (1/s) and gravity factors, and speeds of characters (m/s), beyond which the
/// arithmetic of a step might overflow.
constexpr float kMaxFactor = 1e3F;

[[nodiscard]] bool size(float value) noexcept {
    return value >= kMinSize && value <= kMaxSize; // False for NaN.
}

[[nodiscard]] bool factor(float value) noexcept {
    return value >= 0.0F && value <= kMaxFactor; // False for NaN.
}

[[nodiscard]] bool within(const Vec3& v, float limit) noexcept {
    return std::abs(v.x) <= limit && std::abs(v.y) <= limit && std::abs(v.z) <= limit;
}

/// A position in range and a normalized rotation. Commands and scene loading normalize
/// placements, so anything else is damaged input.
[[nodiscard]] bool placed(const Transform& transform) noexcept {
    const Vec3d& p = transform.position;
    const Quat& q = transform.rotation;
    const float lengthSq = (q.x * q.x) + (q.y * q.y) + (q.z * q.z) + (q.w * q.w);
    return inWorld(p) && std::abs(lengthSq - 1.0F) <= 1e-5F; // False for NaN.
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
    if (!factor(body.linearDamping) || !factor(body.angularDamping) ||
        !factor(std::abs(body.gravityFactor))) {
        return makeError(ErrorCode::InvalidArgument,
                         "rigid body needs damping in [0, 1000] and gravityFactor in "
                         "[-1000, 1000]");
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
    case ShapeKind::Collider:
        return physics::ShapeType::Collider;
    }
    KAGAMI_ASSERT(false, "invalid ShapeKind");
    return physics::ShapeType::Box;
}

[[nodiscard]] physics::ShapeDesc shapeOf(const RigidBody& body, const physics::Collider* collider) {
    return {.type = shape(body.shape),
            .halfExtents = body.halfExtents,
            .radius = body.radius,
            .halfHeight = body.halfHeight,
            .collider = collider,
            .scale = body.shapeScale,
            .offset = body.offset,
            .rotation = normalize(body.offsetRotation)};
}

/// RigidBody::shapeScale.
constexpr float kMinScale = 1e-3F;
constexpr float kMaxScale = 1e3F;

/// The limits of a body with the cooked shape `collider`.
[[nodiscard]] Result<void> validateCollider(const RigidBody& body,
                                            const physics::Collider& collider) {
    if (collider.isMesh() &&
        (body.motion == MotionType::Dynamic || body.role == BodyRole::Sensor)) {
        return makeError(ErrorCode::InvalidArgument,
                         "a mesh collider has no inside: it is for Static and Kinematic Solid "
                         "bodies (cook a hull or a compound instead)");
    }
    const Vec3 extent = collider.boundsMax() - collider.boundsMin();
    const Vec3& s = body.shapeScale;
    const std::array scaled{extent.x * s.x, extent.y * s.y, extent.z * s.z};
    const float smallest = collider.isMesh() ? 0.0F : kMinSize; // A flat mesh is fine.
    if (std::ranges::min(scaled) < smallest || std::ranges::max(scaled) > kMaxSize) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("a scaled collider must measure [{}, {}] m along each axis",
                                     kMinSize, kMaxSize));
    }
    return {};
}

/// The members that belong to shape Collider only.
[[nodiscard]] Result<void> validateColliderFields(const RigidBody& body) {
    const bool cooked = body.shape == ShapeKind::Collider;
    if (cooked == body.collider.isNull()) {
        return makeError(ErrorCode::InvalidArgument,
                         "shape Collider needs a collider, and only it takes one");
    }
    const Vec3& s = body.shapeScale;
    if (!cooked && s != Vec3{1.0F, 1.0F, 1.0F}) {
        return makeError(ErrorCode::InvalidArgument, "shapeScale needs shape Collider");
    }
    if (!(std::min({s.x, s.y, s.z}) >= kMinScale) || !(std::max({s.x, s.y, s.z}) <= kMaxScale) ||
        !finite(s)) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("shapeScale must be in [{}, {}]", kMinScale, kMaxScale));
    }
    return {};
}

} // namespace

Result<EntityPhysics> createPhysics(JobSystem* jobs, SimulationLibrary* library) {
    auto world =
        physics::World::create({.maxBodies = kMaxBodies, .maxCharacters = kMaxCharacters}, jobs);
    if (!world) {
        return std::unexpected(world.error());
    }
    return EntityPhysics{.world = std::move(*world),
                         .library = library,
                         .bodyOf = {},
                         .characterOf = {},
                         .ownerOf = {},
                         .staticEdits = 0};
}

Result<void> validateRigidBody(const RigidBody& body) {
    if (auto valid = validateColliderFields(body); !valid) {
        return valid;
    }
    const bool sized = [&body] {
        switch (body.shape) {
        case ShapeKind::Box:
            return size(body.halfExtents.x) && size(body.halfExtents.y) && size(body.halfExtents.z);
        case ShapeKind::Sphere:
            return size(body.radius);
        case ShapeKind::Capsule:
            return size(body.radius) && size(body.halfHeight);
        case ShapeKind::Collider:
            return true; // Measured by validateCollider().
        }
        return false;
    }();
    if (!sized) {
        return makeError(
            ErrorCode::InvalidArgument,
            std::format("rigid body shape sizes must be in [{}, {}] m", kMinSize, kMaxSize));
    }
    if (!factor(body.friction) || !(body.restitution >= 0.0F) || !(body.restitution <= 1.0F) ||
        !(body.density >= kMinDensity) || !(body.density <= kMaxDensity)) {
        return makeError(
            ErrorCode::InvalidArgument,
            std::format("rigid body needs friction in [0, 1000], restitution in [0, 1] and "
                        "density in [{}, {}] kg/m^3",
                        kMinDensity, kMaxDensity));
    }
    const Quat& q = body.offsetRotation;
    const float lengthSq = (q.x * q.x) + (q.y * q.y) + (q.z * q.z) + (q.w * q.w);
    if (!within(body.offset, kMaxSize) || !(std::abs(lengthSq - 1.0F) <= 1e-4F)) {
        return makeError(ErrorCode::InvalidArgument,
                         "rigid body needs an offset up to 10 km and a unit offsetRotation");
    }
    if (auto groups = validateGroups(body.groups, body.collidesWith); !groups) {
        return groups;
    }
    if (body.reportContacts > 1) {
        return makeError(ErrorCode::InvalidArgument, "reportContacts is 0 or 1");
    }
    return validateMotion(body);
}

Result<void> loadRigidBody(SimulationLibrary* library, const RigidBody& body) {
    if (auto valid = validateRigidBody(body); !valid) {
        return valid;
    }
    const bool cooked = body.shape == ShapeKind::Collider;
    if (!cooked && body.material.isNull()) {
        return {};
    }
    if (library == nullptr) {
        return makeError(ErrorCode::InvalidArgument,
                         "this world has no simulation library for colliders and materials");
    }
    if (!body.material.isNull()) {
        if (const auto material = library->material(body.material); !material) {
            return std::unexpected(material.error());
        }
    }
    if (!cooked) {
        return {};
    }
    const auto collider = library->collider(body.collider);
    return collider ? validateCollider(body, **collider) : std::unexpected(collider.error());
}

Result<void> validateCharacter(const Character& character) {
    if (!size(character.radius) || !size(character.halfHeight) || !positive(character.maxSlope) ||
        character.maxSlope >= std::numbers::pi_v<float> / 2.0F) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("character needs sizes in [{}, {}] m and 0 < maxSlope < pi/2",
                                     kMinSize, kMaxSize));
    }
    if (character.reportContacts > 1) {
        return makeError(ErrorCode::InvalidArgument, "reportContacts is 0 or 1");
    }
    return validateGroups(character.groups, character.collidesWith);
}

Result<void> validateCharacterInput(const CharacterInput& input) {
    if (!within(input.velocity, kMaxFactor) || !finite(input.facing) || !factor(input.jumpSpeed)) {
        return makeError(ErrorCode::InvalidArgument,
                         "character input needs a velocity up to 1000 m/s, a finite facing and "
                         "jumpSpeed in [0, 1000] m/s");
    }
    if (input.halfHeight != 0.0F && !size(input.halfHeight)) {
        return makeError(
            ErrorCode::InvalidArgument,
            std::format("character input needs halfHeight 0 or in [{}, {}] m", kMinSize, kMaxSize));
    }
    return {};
}

Result<void> validatePhysicsSize(std::size_t bodies, std::size_t characters) {
    if (bodies > kMaxBodies || characters > kMaxCharacters) {
        return makeError(ErrorCode::OutOfMemory,
                         std::format("the physics world holds at most {} bodies and {} characters",
                                     kMaxBodies, kMaxCharacters));
    }
    return {};
}

Result<void> validateRoom(const EntityPhysics& physics, std::size_t bodies,
                          std::size_t characters) {
    return validatePhysicsSize(physics.world.bodyCount() + bodies,
                               physics.world.characterCount() + characters);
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

Result<physics::ShapeDesc> queryShape(const RigidBody& body) {
    if (body.shape == ShapeKind::Collider) {
        return makeError(ErrorCode::InvalidArgument,
                         "queries take the shapes Box, Sphere and Capsule");
    }
    return validateRigidBody(body).transform([&] { return shapeOf(body, nullptr); });
}

physics::ShapeDesc shapeOf(const EntityPhysics& physics, const RigidBody& body) {
    return shapeOf(body, body.shape == ShapeKind::Collider
                             ? physics.library->findCollider(body.collider)
                             : nullptr);
}

namespace {

/// Maps the entity to its body and back.
void mapBody(EntityPhysics& physics, Entity entity, physics::BodyId body) {
    setEntry(physics.bodyOf, entity, body);
    if (physics.ownerOf.size() <= body.value) {
        physics.ownerOf.resize(std::size_t{body.value} + 1);
    }
    physics.ownerOf[body.value] = entity;
}

/// Adds a body under `id` (the lowest free one when invalid) and maps the entity to it. The
/// components are validated and the id is free.
void insertBody(EntityPhysics& physics, Entity entity, const RigidBody& body,
                const Transform& transform, const physics::BodyState& state, physics::BodyId id) {
    const auto surface = [&] -> physics::Surface {
        if (body.material.isNull()) {
            return {.friction = body.friction, .restitution = body.restitution};
        }
        const auto material = physics.library->material(body.material);
        KAGAMI_ASSERT(material.has_value(), "validated physics material is not resident");
        return {.friction = (*material)->friction,
                .restitution = (*material)->restitution,
                .material = body.material};
    }();
    const physics::BodyDesc desc{
        .shape = shapeOf(physics, body),
        .motion = motion(body.motion),
        .pose = pose(transform),
        .linearVelocity = state.linearVelocity,
        .angularVelocity = state.angularVelocity,
        .surface = surface,
        .density = body.density,
        .collision = {.groups = body.groups, .collidesWith = body.collidesWith},
        .role = body.role == BodyRole::Sensor ? physics::Role::Sensor : physics::Role::Solid,
        .sweep =
            body.sweep == SweepMode::Linear ? physics::Sweep::Linear : physics::Sweep::Discrete,
        .linearDamping = body.linearDamping,
        .angularDamping = body.angularDamping,
        .gravityFactor = body.gravityFactor,
        .lockedAxes = body.lockedAxes,
        .user = entity.packed(),
        .reportContacts = body.reportContacts != 0,
    };
    physics.staticEdits += body.motion == MotionType::Static ? 1 : 0;
    const auto added = physics.world.addBody(desc, id);
    KAGAMI_ASSERT(added.has_value(), "validated rigid body rejected by physics");
    mapBody(physics, entity, added.value_or(physics::BodyId{}));
}

[[nodiscard]] physics::CharacterDesc descOf(Entity entity, const Character& character) {
    return {.radius = character.radius,
            .halfHeight = character.halfHeight,
            .maxSlope = character.maxSlope,
            .collision = {.groups = character.groups, .collidesWith = character.collidesWith},
            .user = entity.packed(),
            .reportContacts = character.reportContacts != 0};
}

void insertCharacter(EntityPhysics& physics, Entity entity, const Character& character,
                     const Transform& transform, physics::CharacterId id, physics::BodyId body) {
    physics::CharacterDesc desc = descOf(entity, character);
    desc.pose = pose(transform);
    const auto added = physics.world.addCharacter(desc, id, body);
    KAGAMI_ASSERT(added.has_value(), "validated character rejected by physics");
    const physics::CharacterId characterId = added.value_or(physics::CharacterId{});
    setEntry(physics.characterOf, entity, characterId);
    mapBody(physics, entity, physics.world.characterBody(characterId));
}

void clearPhysics(EntityPhysics& physics) {
    ++physics.staticEdits;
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
    insertCharacter(physics, entity, character, transform, {}, {});
}

void removePhysics(EntityPhysics& physics, const Registry& registry, Entity entity) {
    if (registry.get<Joint>(entity) != nullptr) {
        physics.world.removeJoint(jointOf(entity));
    }
    const bool character = registry.get<Character>(entity) != nullptr;
    const auto* body = registry.get<RigidBody>(entity);
    if (!character && body == nullptr) {
        return;
    }
    physics.staticEdits += body != nullptr && body->motion == MotionType::Static ? 1 : 0;
    const physics::BodyId id = bodyOf(physics, entity);
    if (character) {
        physics.world.removeCharacter(characterOf(physics, entity));
        physics.characterOf[entity.index()] = {};
    } else {
        physics.world.removeBody(id);
    }
    physics.bodyOf[entity.index()] = {};
    physics.ownerOf[id.value] = {};
}

void teleportPhysics(EntityPhysics& physics, const Registry& registry, Entity entity,
                     const Transform& transform) {
    if (const auto* body = registry.get<RigidBody>(entity); body != nullptr) {
        physics.staticEdits += body->motion == MotionType::Static ? 1 : 0;
        physics.world.teleport(bodyOf(physics, entity), pose(transform));
    }
    if (registry.get<Character>(entity) != nullptr) {
        physics.world.teleportCharacter(characterOf(physics, entity), pose(transform));
    }
}

void replaceBody(EntityPhysics& physics, Entity entity, const RigidBody& body) {
    const physics::BodyId id = bodyOf(physics, entity);
    const physics::BodyState state = physics.world.bodyState(id);
    ++physics.staticEdits; // The old one may have been static.
    physics.world.removeBody(id);
    physics.ownerOf[id.value] = {};
    // The new body takes the lowest free id, which the removal just made room for.
    addBody(physics, entity, body,
            Transform{.position = state.pose.position, .rotation = state.pose.rotation}, state);
}

void replaceCharacter(EntityPhysics& physics, Entity entity, const Character& character) {
    const physics::CharacterId id = characterOf(physics, entity);
    physics.ownerOf[bodyOf(physics, entity).value] = {};
    physics.world.replaceCharacter(id, descOf(entity, character));
    mapBody(physics, entity, physics.world.characterBody(id));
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
    if (auto room = validateRoom(physics, 1, character != nullptr ? 1 : 0); !room) {
        return room;
    }
    return body != nullptr ? loadRigidBody(physics.library, *body) : validateCharacter(*character);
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
    syncJoints(physics, registry);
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

namespace {

/// Loads the materials of the last contacts, whose bodies may be gone: scripts read their surfaces.
[[nodiscard]] Result<void> loadSurfaces(const EntityPhysics& physics) {
    for (const physics::ContactEvent& event : physics.world.contacts()) {
        for (const Guid& material : {event.materialA, event.materialB}) {
            if (material.isNull()) {
                continue;
            }
            if (physics.library == nullptr) {
                return makeError(ErrorCode::InvalidArgument,
                                 "a contact names a physics material without a simulation library");
            }
            if (const auto loaded = physics.library->material(material); !loaded) {
                return std::unexpected(loaded.error());
            }
        }
    }
    return {};
}

} // namespace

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
    // In entity-index order, each physics entity takes the next saved body, and each character
    // also the next saved character id.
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
        if (nextBody == bodies.end() || nextBody->entity != entity.index()) {
            return malformed();
        }
        const physics::BodyId bodyId{.value = nextBody->id, .generation = nextBody->generation};
        ++nextBody;
        if (body != nullptr) {
            insertBody(physics, entity, *body, transform, {}, bodyId);
        } else {
            if (nextCharacter == characters.end() || nextCharacter->entity != entity.index()) {
                return malformed();
            }
            insertCharacter(physics, entity, *character, transform,
                            physics::CharacterId{nextCharacter->id}, bodyId);
            ++nextCharacter;
        }
    }
    if (nextBody != bodies.end() || nextCharacter != characters.end()) {
        return malformed();
    }
    syncJoints(physics, registry);
    if (auto restored = physics.world.restoreState(in.bytes(in.remaining())); !restored) {
        return restored;
    }
    return loadSurfaces(physics);
}

namespace {

/// Replaces the horizontal velocity of `move` by the root motion of the tick and adds its turn.
/// Both start from the facing of the input, if it has one, and from `rotation` otherwise.
void steer(physics::CharacterMove& move, const animation::GroundMotion& root, const Quat& rotation,
           float seconds) {
    const bool turned = move.facing.x != 0.0F || move.facing.z != 0.0F;
    const Vec3 toward = turned ? move.facing : rotate(rotation, {0.0F, 0.0F, -1.0F});
    // Scaled first, so that the squared length neither underflows nor overflows.
    const float scale = std::max(std::abs(toward.x), std::abs(toward.z));
    const Vec3 forward = scale > 0.0F ? normalize(Vec3{toward.x / scale, 0.0F, toward.z / scale})
                                      : Vec3{0.0F, 0.0F, -1.0F}; // Looks straight up or down.
    const Vec3 right{-forward.z, 0.0F, forward.x};
    const Vec3 step = right * static_cast<float>(root.x) - forward * static_cast<float>(root.z);
    move.velocity.x = step.x / seconds;
    move.velocity.z = step.z / seconds;
    if (root.yaw != 0.0) {
        move.facing =
            rotate(quatFromAxisAngle({0.0F, 1.0F, 0.0F}, static_cast<float>(root.yaw)), forward);
    }
}

} // namespace

Result<void> stepPhysics(EntityPhysics& physics, Registry& registry, float seconds,
                         std::vector<physics::CharacterMove>& moves) {
    registry.each<const Transform, const RigidBody>(
        [&](Entity entity, const Transform& transform, const RigidBody& body) {
            if (body.motion == MotionType::Kinematic) {
                physics.world.moveKinematic(bodyOf(physics, entity), pose(transform), seconds);
            }
        });
    moves.clear();
    registry.each<const Character>([&](Entity entity, const Character&) {
        physics::CharacterMove& move =
            moves.emplace_back(physics::CharacterMove{.id = characterOf(physics, entity)});
        if (auto* input = registry.get<CharacterInput>(entity); input != nullptr) {
            move.velocity = input->velocity;
            move.jumpSpeed = std::exchange(input->jumpSpeed, 0.0F);
            move.facing = input->facing;
            move.halfHeight = input->halfHeight;
        }
        if (const auto root = rootMotionOf(registry, physics.library, entity)) {
            steer(move, *root, registry.get<Transform>(entity)->rotation, seconds);
        }
    });

    if (auto stepped = physics.world.step(seconds, moves); !stepped) {
        return stepped;
    }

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
            const physics::Pose current = physics.world.characterPose(characterOf(physics, entity));
            transform.position = current.position;
            transform.rotation = current.rotation;
        });
    return {};
}

} // namespace kagami::runtime
