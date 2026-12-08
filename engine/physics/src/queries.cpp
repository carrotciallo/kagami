// SPDX-License-Identifier: Apache-2.0
// Spatial queries against the bodies (Charter §21.2 semantic layout validation, MCP geometric
// queries).
#include "world_impl.hpp"

#include <Jolt/Physics/Body/BodyFilter.h>
#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/CollideShape.h>
#include <Jolt/Physics/Collision/RayCast.h>

#include <algorithm>

namespace kagami::physics {

namespace {

/// Jolt's filter for "every body but `ignore`" (none ignored when it is invalid).
[[nodiscard]] JPH::IgnoreSingleBodyFilter skipping(BodyId ignore) {
    return JPH::IgnoreSingleBodyFilter(ignore.isValid() ? JPH::BodyID(ignore.value, 0)
                                                        : JPH::BodyID());
}

} // namespace

std::optional<RayHit> World::castRay(const Vec3d& origin, const Vec3& direction, double maxDistance,
                                     BodyId ignore) const {
    const JPH::PhysicsSystem& system = impl_->system;
    const JPH::RRayCast ray(toJolt(origin), toJolt(direction) * static_cast<float>(maxDistance));
    JPH::RayCastResult hit;
    if (!system.GetNarrowPhaseQueryNoLock().CastRay(ray, hit, {}, {}, skipping(ignore))) {
        return std::nullopt;
    }
    const JPH::RVec3 point = ray.GetPointOnRay(hit.mFraction);
    const JPH::Vec3 normal = system.GetBodyInterfaceNoLock()
                                 .GetTransformedShape(hit.mBodyID)
                                 .GetWorldSpaceSurfaceNormal(hit.mSubShapeID2, point);
    return RayHit{.body = BodyId{hit.mBodyID.GetIndex()},
                  .position = fromJolt(point),
                  .normal = fromJolt(normal),
                  .distance = static_cast<double>(hit.mFraction) * maxDistance};
}

Result<std::vector<BodyId>> World::overlaps(const ShapeDesc& shape, const Pose& pose,
                                            float tolerance, BodyId ignore) const {
    auto created = createShape(shape, 1000.0F);
    if (!created) {
        return std::unexpected(created.error());
    }
    // RMat44 is double precision (JPH_DOUBLE_PRECISION); the base offset only shifts the
    // reported contact points.
    const JPH::RMat44 transform =
        JPH::RMat44::sRotationTranslation(toJolt(pose.rotation), toJolt(pose.position));
    JPH::AllHitCollisionCollector<JPH::CollideShapeCollector> hits;
    impl_->system.GetNarrowPhaseQueryNoLock().CollideShape(
        created->GetPtr(), JPH::Vec3::sOne(), transform, JPH::CollideShapeSettings{},
        toJolt(pose.position), hits, {}, {}, skipping(ignore));
    std::vector<BodyId> bodies;
    for (const JPH::CollideShapeResult& hit : hits.mHits) {
        if (hit.mPenetrationDepth > tolerance) {
            bodies.push_back(BodyId{hit.mBodyID2.GetIndex()});
        }
    }
    std::ranges::sort(bodies);
    const auto [first, last] = std::ranges::unique(bodies);
    bodies.erase(first, last);
    return bodies;
}

} // namespace kagami::physics
