// SPDX-License-Identifier: Apache-2.0
// Characters (docs/physics.md §5): Jolt's CharacterVirtual with an inner body in a slot of ours.
#include "world_impl.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/physics/world.hpp>

#include <algorithm>
#include <cfloat>
#include <cmath>

namespace kagami::physics {
namespace {

/// A capsule that stands on the origin. The sizes are positive.
[[nodiscard]] Result<JPH::RefConst<JPH::Shape>> capsuleOnFeet(float radius, float halfHeight) {
    return createShape({.type = ShapeType::Capsule,
                        .radius = radius,
                        .halfHeight = halfHeight,
                        .offset = {0.0F, halfHeight + radius, 0.0F}},
                       kColliderDensity);
}

/// The upright rotation whose -Z looks along the horizontal part of `direction`, which is not
/// zero. Only square roots: their results do not depend on the platform.
[[nodiscard]] JPH::Quat facingRotation(const Vec3& direction) {
    const double x = direction.x;
    const double z = direction.z;
    const double length = std::sqrt((x * x) + (z * z));
    const double cosine = -z / length;
    const double sine = -x / length;
    // Half-angle formulas, from the larger half for precision.
    if (cosine >= 0.0) {
        const double w = std::sqrt((1.0 + cosine) * 0.5);
        return {0.0F, static_cast<float>(sine / (2.0 * w)), 0.0F, static_cast<float>(w)};
    }
    const double y = std::sqrt((1.0 - cosine) * 0.5);
    return {0.0F, static_cast<float>(y), 0.0F, static_cast<float>(sine / (2.0 * y))};
}

[[nodiscard]] GroundState fromJolt(JPH::CharacterVirtual::EGroundState state) {
    switch (state) {
    case JPH::CharacterVirtual::EGroundState::OnGround:
        return GroundState::OnGround;
    case JPH::CharacterVirtual::EGroundState::OnSteepGround:
        return GroundState::OnSteepGround;
    case JPH::CharacterVirtual::EGroundState::NotSupported:
        return GroundState::NotSupported;
    case JPH::CharacterVirtual::EGroundState::InAir:
        return GroundState::InAir;
    }
    KAGAMI_ASSERT(false, "invalid EGroundState");
    return GroundState::InAir;
}

} // namespace

Character& World::Impl::character(CharacterId id) {
    KAGAMI_ASSERT(id.value < characters.size() && characters[id.value].controller != nullptr,
                  "unknown character id");
    return characters[id.value];
}

void World::Impl::createController(Character& character, CharacterId id, float halfHeight,
                                   const Pose& pose) {
    const auto shape = capsuleOnFeet(character.desc.radius, halfHeight);
    KAGAMI_ASSERT(shape.has_value(), "invalid character size");
    const JPH::Ref<JPH::CharacterVirtualSettings> settings = new JPH::CharacterVirtualSettings();
    settings->mShape = *shape;
    settings->mMaxSlopeAngle = character.desc.maxSlope;
    // Deterministic id: Jolt's default draws from a process-global counter.
    settings->mID = JPH::CharacterID(id.value);
    settings->mInnerBodyShape = *shape;
    settings->mInnerBodyIDOverride = JPH::BodyID(character.body.value, character.body.generation);
    settings->mInnerBodyLayer = character.layer();
    character.controller = nullptr; // Frees the inner body's id.
    const JPH::RVec3 position = toJolt(pose.position);
    const JPH::Quat rotation = toJolt(pose.rotation);
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): the intrusive Ref owns it.
    character.controller = new JPH::CharacterVirtual(settings, position, rotation, &system);
    character.controller->SetListener(&headLoad);
    KAGAMI_ASSERT(!character.controller->GetInnerBodyID().IsInvalid(),
                  "Jolt rejected a free body id");
    character.halfHeight = halfHeight;
}

void World::Impl::releaseCharacter(Character& character) {
    character.controller = nullptr; // Also destroys the inner body.
    freeSlot(character.body);
    --characterCount;
}

void World::Impl::refreshStaleCharacters() {
    const auto stale = [this](const JPH::BodyID& body) {
        return !body.IsInvalid() && (!live(body) || (body.GetIndex() < freshBodies.size() &&
                                                     freshBodies[body.GetIndex()]));
    };
    for (Character& character : characters) {
        const JPH::CharacterVirtual* controller = character.controller;
        if (controller != nullptr &&
            (stale(controller->GetGroundBodyID()) ||
             // Contacts without a collision are not part of the saved state.
             std::ranges::any_of(controller->GetActiveContacts(), [&stale](const auto& contact) {
                 return contact.mHadCollision && stale(contact.mBodyB);
             }))) {
            refreshContacts(character);
        }
    }
}

void World::Impl::refreshContacts(Character& character) {
    const JPH::ObjectLayer layer = character.layer();
    character.controller->RefreshContacts(system.GetDefaultBroadPhaseLayerFilter(layer),
                                          system.GetDefaultLayerFilter(layer), {}, {}, temp);
}

void World::Impl::resizeCharacter(Character& character, float halfHeight) {
    if (character.halfHeight == halfHeight) {
        return;
    }
    const auto shape = capsuleOnFeet(character.desc.radius, halfHeight);
    KAGAMI_ASSERT(shape.has_value(), "invalid character size");
    JPH::CharacterVirtual& controller = *character.controller;
    // A smaller capsule lies inside the present one. A larger one must fit; contact distances are
    // to the padding around the capsule.
    const float allowed =
        halfHeight < character.halfHeight ? FLT_MAX : controller.GetCharacterPadding();
    const JPH::ObjectLayer layer = character.layer();
    if (!controller.SetShape(*shape, allowed, system.GetDefaultBroadPhaseLayerFilter(layer),
                             system.GetDefaultLayerFilter(layer), {}, {}, temp)) {
        return;
    }
    controller.SetInnerBodyShape(*shape);
    character.halfHeight = halfHeight;
}

void World::Impl::moveCharacter(Character& character, const CharacterMove& move, float dt) {
    JPH::CharacterVirtual& controller = *character.controller;
    const JPH::BodyID body = controller.GetInnerBodyID();
    const JPH::AABox before = bounds(body);
    resizeCharacter(character,
                    move.halfHeight > 0.0F ? move.halfHeight : character.desc.halfHeight);
    if (move.facing.x != 0.0F || move.facing.z != 0.0F) {
        controller.SetRotation(facingRotation(move.facing));
    }
    // Jolt's CharacterVirtual sample controller: ground velocity on ground, jump when
    // grounded, gravity always, input velocity added on top.
    controller.UpdateGroundVelocity();
    const JPH::Vec3 up = controller.GetUp();
    const JPH::Vec3 vertical = controller.GetLinearVelocity().Dot(up) * up;
    const JPH::Vec3 ground = controller.GetGroundVelocity();
    JPH::Vec3 velocity = vertical;
    const bool towardsGround = (vertical.GetY() - ground.GetY()) < 0.1F;
    if (controller.GetGroundState() == JPH::CharacterVirtual::EGroundState::OnGround &&
        !controller.IsSlopeTooSteep(controller.GetGroundNormal())) {
        velocity = ground;
        if (move.jumpSpeed > 0.0F && towardsGround) {
            velocity += move.jumpSpeed * up;
        }
    }
    velocity += system.GetGravity() * dt;
    velocity += toJolt(move.velocity);
    controller.SetLinearVelocity(velocity);
    const JPH::CharacterVirtual::ExtendedUpdateSettings settings;
    const JPH::ObjectLayer layer = character.layer();
    controller.ExtendedUpdate(dt, system.GetGravity(), settings,
                              system.GetDefaultBroadPhaseLayerFilter(layer),
                              system.GetDefaultLayerFilter(layer), {}, {}, temp);
    contacts.recordCharacter(system, controller, velocity);
    // Jolt places the inner body without a velocity, so a crate can fall asleep on it.
    const JPH::AABox after = bounds(body);
    if (before.mMin != after.mMin || before.mMax != after.mMax) {
        wakeAround(before);
    }
}

void World::Impl::writeCharacters(BinaryWriter& out) const {
    writeIds(out, characterSlots());
    for (const Character& character : characters) {
        if (character.controller != nullptr) {
            out.f32(character.halfHeight);
        }
    }
}

std::vector<float> World::Impl::readHalfHeights(BinaryReader& in, std::size_t count) {
    std::vector<float> halfHeights;
    for (; count > 0 && in.ok(); --count) {
        const float halfHeight = in.f32();
        if (!std::isfinite(halfHeight) || !(halfHeight > 0.0F)) {
            in.fail();
        }
        halfHeights.push_back(halfHeight);
    }
    return halfHeights;
}

void World::Impl::restoreSizes(std::span<const float> halfHeights) {
    auto next = halfHeights.begin();
    for (std::uint32_t slot = 0; slot < characters.size(); ++slot) {
        Character& character = characters[slot];
        if (character.controller == nullptr) {
            continue;
        }
        const float halfHeight = *next++;
        // Recreating the body leaves no trace, unlike BodyInterface::SetShape, which marks its
        // contact cache invalid for the next step.
        if (character.halfHeight != halfHeight) {
            createController(character, CharacterId{slot}, halfHeight,
                             {.position = fromJolt(character.controller->GetPosition()),
                              .rotation = fromJolt(character.controller->GetRotation())});
        }
    }
}

bool World::Impl::restoreCharacters(JPH::StateRecorderImpl& recorder) {
    for (std::uint32_t slot = 0; slot < characters.size(); ++slot) {
        if (characters[slot].controller == nullptr) {
            continue;
        }
        std::uint32_t recorded = kInvalidId;
        recorder.Read(recorded);
        if (recorder.IsFailed() || recorded != slot) {
            return false;
        }
        characters[slot].controller->RestoreState(recorder);
    }
    return !recorder.IsFailed();
}

Result<CharacterId> World::addCharacter(const CharacterDesc& desc, CharacterId id, BodyId body) {
    Impl& w = *impl_;
    if (!id.isValid()) {
        id.value = lowestFree(w.characterSlots(), w.desc.maxCharacters);
        if (!id.isValid()) {
            return makeError(ErrorCode::OutOfMemory, "physics character limit reached");
        }
    }
    if (!body.isValid()) {
        body = w.freeBody();
        if (!body.isValid()) {
            return makeError(ErrorCode::OutOfMemory, "physics body limit reached");
        }
    }
    KAGAMI_ASSERT(id.value < w.desc.maxCharacters && (id.value >= w.characters.size() ||
                                                      w.characters[id.value].controller == nullptr),
                  "character id is out of range or in use");
    KAGAMI_ASSERT(body.value < w.desc.maxBodies &&
                      (body.value >= w.bodyUsed.size() || !w.bodyUsed[body.value]),
                  "body id is out of range or in use");
    if (const auto shape = capsuleOnFeet(desc.radius, desc.halfHeight); !shape) {
        return std::unexpected(shape.error());
    }
    if (w.characters.size() <= id.value) {
        w.characters.resize(std::size_t{id.value} + 1);
    }
    Character& character = w.characters[id.value];
    character = {.desc = desc, .body = body};
    w.createController(character, id, desc.halfHeight, desc.pose);
    w.takeSlot(
        body,
        {.user = desc.user, .material = {}, .reports = desc.reportContacts, .character = true});
    ++w.characterCount;
    return id;
}

void World::replaceCharacter(CharacterId id, const CharacterDesc& desc) {
    Impl& w = *impl_;
    const Character& old = w.character(id);
    const float halfHeight =
        old.halfHeight == old.desc.halfHeight ? desc.halfHeight : old.halfHeight;
    const JPH::Vec3 velocity = old.controller->GetLinearVelocity();
    CharacterDesc placed = desc;
    placed.pose = characterPose(id);
    removeCharacter(id);
    const bool added = addCharacter(placed, id).has_value();
    KAGAMI_ASSERT(added, "invalid character");
    Character& character = w.character(id);
    if (halfHeight != desc.halfHeight) {
        w.createController(character, id, halfHeight, placed.pose);
    }
    character.controller->SetLinearVelocity(velocity);
    w.wakeAround(w.bounds(w.bodyId(character.body)));
    w.refreshContacts(character);
}

void World::removeCharacter(CharacterId id) {
    Impl& w = *impl_;
    Character& character = w.character(id);
    const JPH::AABox bounds = w.bounds(w.bodyId(character.body));
    w.releaseCharacter(character);
    w.wakeAround(bounds);
}

Pose World::characterPose(CharacterId id) const {
    const JPH::CharacterVirtual& controller = *impl_->character(id).controller;
    return Pose{.position = fromJolt(controller.GetPosition()),
                .rotation = fromJolt(controller.GetRotation())};
}

BodyId World::characterBody(CharacterId id) const {
    return impl_->character(id).body;
}

CharacterState World::characterState(CharacterId id) const {
    Impl& w = *impl_;
    const Character& character = w.character(id);
    const JPH::CharacterVirtual& controller = *character.controller;
    CharacterState state{.velocity = fromJolt(controller.GetLinearVelocity()),
                         .halfHeight = character.halfHeight,
                         .ground = fromJolt(controller.GetGroundState()),
                         .groundNormal = fromJolt(controller.GetGroundNormal())};
    const JPH::BodyID ground = controller.GetGroundBodyID();
    if (!ground.IsInvalid() && w.live(ground)) {
        state.groundBody = fromJolt(ground);
        // Not GetGroundMaterial(), which does not survive a rollback.
        state.groundMaterial =
            w.contacts.materialAt(*w.system.GetBodyLockInterfaceNoLock().TryGetBody(ground),
                                  controller.GetGroundSubShapeID());
    }
    return state;
}

void World::teleportCharacter(CharacterId id, const Pose& pose) {
    Impl& w = *impl_;
    Character& character = w.character(id);
    const JPH::BodyID body = w.bodyId(character.body);
    const JPH::AABox before = w.bounds(body);
    character.controller->SetPosition(toJolt(pose.position));
    character.controller->SetRotation(toJolt(pose.rotation));
    character.controller->SetLinearVelocity(JPH::Vec3::sZero());
    w.wakeAround(before);
    w.wakeAround(w.bounds(body));
    markUsed(w.freshBodies, character.body.value, true);
    // Contacts and ground state of the old place would carry over (ground velocity, jumps).
    w.refreshContacts(character);
}

} // namespace kagami::physics
