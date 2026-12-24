// SPDX-License-Identifier: Apache-2.0
// The surfaces of bodies as triangles, for navigation meshes.
#include "world_impl.hpp"

#include <Jolt/Geometry/AABox.h>
#include <Jolt/Physics/Collision/Shape/ConvexHullShape.h>
#include <Jolt/Physics/Collision/TransformedShape.h>

#include <array>

namespace kagami::physics {

Bounds World::bodyBounds(BodyId id) const {
    const JPH::AABox box = impl_->bounds(impl_->bodyId(id));
    return {.min = fromJolt(JPH::RVec3(box.mMin)), .max = fromJolt(JPH::RVec3(box.mMax))};
}

void World::appendTriangles(BodyId id, const Bounds& box, const Vec3d& origin,
                            Triangles& out) const {
    const JPH::AABox reach(toJolt(box.min).ToVec3RoundDown(), toJolt(box.max).ToVec3RoundUp());
    JPH::AllHitCollisionCollector<JPH::TransformedShapeCollector> leaves;
    impl_->system.GetBodyInterfaceNoLock()
        .GetTransformedShape(impl_->bodyId(id))
        .CollectTransformedShapes(reach, leaves);
    // A face of a hull comes whole or not at all.
    constexpr int kTriangles = JPH::ConvexHullShape::cMaxPointsInHull;
    static_assert(kTriangles >= JPH::Shape::cGetTrianglesMinTrianglesRequested);
    std::array<JPH::Float3, std::size_t{kTriangles} * 3> vertices{};
    for (const JPH::TransformedShape& leaf : leaves.mHits) {
        const auto first = static_cast<std::uint32_t>(out.vertices.size());
        JPH::TransformedShape::GetTrianglesContext context;
        leaf.GetTrianglesStart(context, reach, toJolt(origin));
        while (const int count = leaf.GetTrianglesNext(context, kTriangles, vertices.data())) {
            for (const JPH::Float3& v :
                 std::span(vertices).first(static_cast<std::size_t>(count) * 3)) {
                out.vertices.push_back({v.x, v.y, v.z});
            }
        }
        const auto size = static_cast<std::uint32_t>(out.vertices.size()) - first;
        if (size != 0) {
            out.parts.push_back({.firstVertex = first,
                                 .vertexCount = size,
                                 .convex = leaf.mShape->GetType() == JPH::EShapeType::Convex});
        }
    }
}

} // namespace kagami::physics
