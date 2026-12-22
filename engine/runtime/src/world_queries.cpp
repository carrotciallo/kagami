// SPDX-License-Identifier: Apache-2.0
// World spatial queries: physics bodies map to entities through EntityPhysics (physics_sync.hpp).
#include "physics_sync.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/runtime/world.hpp>

#include <algorithm>
#include <array>
#include <span>
#include <utility>
#include <vector>

namespace kagami::runtime {
namespace {

/// The entities of `bodies`, in index order.
[[nodiscard]] std::vector<Entity> entitiesOf(const EntityPhysics& physics,
                                             const std::vector<physics::BodyId>& bodies) {
    std::vector<Entity> out;
    out.reserve(bodies.size());
    for (const physics::BodyId body : bodies) {
        out.push_back(physics.ownerOf[body.value]);
    }
    std::ranges::sort(out, {}, &Entity::index);
    return out;
}

/// The bodies of those `entities` that have a RigidBody or a Character.
[[nodiscard]] std::vector<physics::BodyId>
bodiesOf(const Registry& registry, const EntityPhysics& physics, std::span<const Entity> entities) {
    std::vector<physics::BodyId> bodies;
    for (const Entity entity : entities) {
        if (registry.get<RigidBody>(entity) != nullptr ||
            registry.get<Character>(entity) != nullptr) {
            bodies.push_back(runtime::bodyOf(physics, entity));
        }
    }
    return bodies;
}

} // namespace

Result<std::optional<RayHit>> World::castRay(const Vec3d& origin, const Vec3& direction,
                                             double maxDistance,
                                             std::span<const Entity> ignore) const {
    const auto hit = physics_.world.castRay(origin, direction, maxDistance,
                                            bodiesOf(registry_, physics_, ignore));
    if (!hit) {
        return std::unexpected(hit.error());
    }
    if (!*hit) {
        return std::optional<RayHit>{};
    }
    return RayHit{.entity = physics_.ownerOf[(*hit)->body.value],
                  .position = (*hit)->position,
                  .normal = (*hit)->normal,
                  .distance = (*hit)->distance};
}

Result<std::vector<Entity>> World::overlapBox(const Vec3d& center, const Quat& rotation,
                                              const Vec3& halfExtents, float tolerance,
                                              std::span<const Entity> ignore) const {
    auto bodies =
        physics_.world.overlaps({.type = physics::ShapeType::Box, .halfExtents = halfExtents},
                                {.position = center, .rotation = rotation}, tolerance,
                                bodiesOf(registry_, physics_, ignore));
    if (!bodies) {
        return std::unexpected(std::move(bodies.error()));
    }
    return entitiesOf(physics_, *bodies);
}

std::optional<CharacterState> World::characterState(Entity entity) const {
    if (registry_.get<Character>(entity) == nullptr) {
        return std::nullopt;
    }
    const physics::CharacterState state =
        physics_.world.characterState(characterOf(physics_, entity));
    return CharacterState{.velocity = state.velocity,
                          .halfHeight = state.halfHeight,
                          .ground = state.ground,
                          .groundEntity = state.groundBody.isValid()
                                              ? physics_.ownerOf[state.groundBody.value]
                                              : Entity{},
                          .groundNormal = state.groundNormal,
                          .groundMaterial = state.groundMaterial};
}

std::vector<Entity> World::overlaps(Entity entity, float tolerance) const {
    const auto* body = registry_.get<RigidBody>(entity);
    const auto* transform = registry_.get<Transform>(entity);
    if (body == nullptr || transform == nullptr) {
        return {};
    }
    // The shape of a stored RigidBody was validated when it was applied.
    const auto bodies =
        physics_.world.overlaps(shapeOf(physics_, *body),
                                {.position = transform->position, .rotation = transform->rotation},
                                tolerance, std::array{bodyOf(physics_, entity)});
    KAGAMI_ASSERT(bodies.has_value(), "validated rigid body shape rejected by physics");
    return entitiesOf(physics_, bodies.value_or(std::vector<physics::BodyId>{}));
}

} // namespace kagami::runtime
