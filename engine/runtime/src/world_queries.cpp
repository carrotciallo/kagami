// SPDX-License-Identifier: Apache-2.0
// World spatial queries: physics bodies carry their packed entity (physics_sync.hpp).
#include "navigate.hpp"
#include "physics_sync.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/runtime/world.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <iterator>
#include <string_view>
#include <utility>
#include <vector>

namespace kagami::runtime {

std::string_view nameOf(physics::ContactPhase phase) noexcept {
    switch (phase) {
    case physics::ContactPhase::Enter:
        return "Enter";
    case physics::ContactPhase::Stay:
        return "Stay";
    case physics::ContactPhase::Exit:
        return "Exit";
    }
    return {};
}

std::string_view nameOf(physics::GroundState ground) noexcept {
    switch (ground) {
    case physics::GroundState::OnGround:
        return "OnGround";
    case physics::GroundState::OnSteepGround:
        return "OnSteepGround";
    case physics::GroundState::NotSupported:
        return "NotSupported";
    case physics::GroundState::InAir:
        return "InAir";
    }
    return {};
}

Result<std::vector<Entity>> World::overlapShape(const physics::ShapeDesc& shape,
                                                const physics::Pose& pose, float tolerance,
                                                const physics::QueryFilter& filter) const {
    std::vector<std::uint64_t> users(64);
    auto total = physics_.world.overlapShape(shape, pose, tolerance, filter, users);
    if (total && *total > users.size()) {
        users.resize(*total);
        total = physics_.world.overlapShape(shape, pose, tolerance, filter, users);
    }
    if (!total) {
        return std::unexpected(std::move(total.error()));
    }
    users.resize(*total);
    std::vector<Entity> out;
    out.reserve(users.size());
    std::ranges::transform(users, std::back_inserter(out), entityFromPacked);
    return out;
}

std::vector<Entity> World::overlaps(Entity entity, float tolerance) const {
    const auto* body = registry_.get<RigidBody>(entity);
    const auto* transform = registry_.get<Transform>(entity);
    if (body == nullptr || transform == nullptr) {
        return {};
    }
    // The shape of a stored RigidBody was validated when it was applied.
    const auto found =
        overlapShape(shapeOf(physics_, *body),
                     {.position = transform->position, .rotation = transform->rotation}, tolerance,
                     {.ignore = std::array{entity.packed()}});
    KAGAMI_ASSERT(found.has_value(), "validated rigid body shape rejected by physics");
    return found.value_or(std::vector<Entity>{});
}

std::optional<navigation::Path> World::findPath(const Vec3d& from, const Vec3d& to) const {
    return navigator_->findPath(registry_, physics_, from, to);
}

NavTiles World::navTiles() const {
    return navigator_->tiles(registry_, physics_);
}

std::vector<std::array<Vec3d, 2>> World::navigationEdges() const {
    return navigator_->edges(registry_, physics_);
}

std::optional<CharacterState> characterStateOf(const EntityPhysics& physics,
                                               const Registry& registry, Entity entity) {
    if (registry.get<Character>(entity) == nullptr) {
        return std::nullopt;
    }
    const physics::CharacterState state =
        physics.world.characterState(characterOf(physics, entity));
    return CharacterState{.velocity = state.velocity,
                          .halfHeight = state.halfHeight,
                          .ground = state.ground,
                          .groundEntity = state.groundBody.isValid()
                                              ? physics.ownerOf[state.groundBody.value]
                                              : Entity{},
                          .groundNormal = state.groundNormal,
                          .groundMaterial = state.groundMaterial};
}

std::optional<CharacterState> World::characterState(Entity entity) const {
    return characterStateOf(physics_, registry_, entity);
}

} // namespace kagami::runtime
