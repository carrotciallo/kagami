// SPDX-License-Identifier: Apache-2.0
// World spatial queries: physics bodies are addressed by entity index (physics_sync.hpp).
#include "physics_sync.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/runtime/world.hpp>

#include <utility>

namespace kagami::runtime {
namespace {

[[nodiscard]] std::vector<Entity> entitiesOf(const Registry& registry,
                                             const std::vector<physics::BodyId>& bodies) {
    std::vector<Entity> out;
    out.reserve(bodies.size());
    for (const physics::BodyId body : bodies) {
        out.push_back(registry.entityAt(body.value));
    }
    return out;
}

/// The body of `entity`, or an invalid id when it has no RigidBody.
[[nodiscard]] physics::BodyId bodyOf(const Registry& registry, Entity entity) {
    return registry.get<RigidBody>(entity) != nullptr ? physics::BodyId{entity.index()}
                                                      : physics::BodyId{};
}

} // namespace

std::optional<RayHit> World::castRay(const Vec3d& origin, const Vec3& direction, double maxDistance,
                                     Entity ignore) const {
    const auto hit = physics_.castRay(origin, direction, maxDistance, bodyOf(registry_, ignore));
    if (!hit) {
        return std::nullopt;
    }
    return RayHit{.entity = registry_.entityAt(hit->body.value),
                  .position = hit->position,
                  .normal = hit->normal,
                  .distance = hit->distance};
}

Result<std::vector<Entity>> World::overlapBox(const Vec3d& center, const Quat& rotation,
                                              const Vec3& halfExtents, float tolerance,
                                              Entity ignore) const {
    auto bodies = physics_.overlaps({.type = physics::ShapeType::Box, .halfExtents = halfExtents},
                                    {.position = center, .rotation = rotation}, tolerance,
                                    bodyOf(registry_, ignore));
    if (!bodies) {
        return std::unexpected(std::move(bodies.error()));
    }
    return entitiesOf(registry_, *bodies);
}

std::vector<Entity> World::overlaps(Entity entity, float tolerance) const {
    const auto* body = registry_.get<RigidBody>(entity);
    const auto* transform = registry_.get<Transform>(entity);
    if (body == nullptr || transform == nullptr) {
        return {};
    }
    // The shape of a stored RigidBody was validated when it was applied.
    const auto bodies = physics_.overlaps(
        shapeOf(*body), {.position = transform->position, .rotation = transform->rotation},
        tolerance, physics::BodyId{entity.index()});
    KAGAMI_ASSERT(bodies.has_value(), "validated rigid body shape rejected by physics");
    return entitiesOf(registry_, bodies.value_or(std::vector<physics::BodyId>{}));
}

} // namespace kagami::runtime
