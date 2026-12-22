// SPDX-License-Identifier: Apache-2.0
// Jolt shapes from ShapeDesc.
#include "world_impl.hpp"

#include <kagami/core/assert.hpp>

#include <algorithm>

namespace kagami::physics {
namespace {

[[nodiscard]] Result<JPH::RefConst<JPH::Shape>> createCentered(const ShapeDesc& desc,
                                                               float density) {
    switch (desc.type) {
    case ShapeType::Collider: {
        KAGAMI_ASSERT(desc.collider != nullptr, "a Collider shape needs a collider");
        const JPH::RefConst<JPH::Shape>& shape = desc.collider->impl().shape;
        const JPH::Vec3 scale = toJolt(desc.scale);
        if (scale == JPH::Vec3::sOne()) {
            return shape;
        }
        if (!shape->IsValidScale(scale)) {
            return makeError(ErrorCode::InvalidArgument, "the collider does not support its scale");
        }
        return shapeOrError(JPH::ScaledShapeSettings(shape, scale).Create());
    }
    case ShapeType::Box: {
        const float smallest =
            std::min({desc.halfExtents.x, desc.halfExtents.y, desc.halfExtents.z});
        JPH::BoxShapeSettings box(toJolt(desc.halfExtents),
                                  std::min(JPH::cDefaultConvexRadius, smallest * 0.5F));
        box.SetDensity(density);
        return shapeOrError(box.Create());
    }
    case ShapeType::Sphere: {
        JPH::SphereShapeSettings sphere(desc.radius);
        sphere.SetDensity(density);
        return shapeOrError(sphere.Create());
    }
    case ShapeType::Capsule: {
        JPH::CapsuleShapeSettings capsule(desc.halfHeight, desc.radius);
        capsule.SetDensity(density);
        return shapeOrError(capsule.Create());
    }
    }
    KAGAMI_ASSERT(false, "invalid ShapeType");
    return makeError(ErrorCode::InvalidArgument, "invalid ShapeType");
}

} // namespace

Result<JPH::RefConst<JPH::Shape>> createShape(const ShapeDesc& desc, float density) {
    auto shape = createCentered(desc, density);
    const JPH::Vec3 offset = toJolt(desc.offset);
    const JPH::Quat rotation = toJolt(desc.rotation);
    if (!shape || (offset == JPH::Vec3::sZero() && rotation == JPH::Quat::sIdentity())) {
        return shape;
    }
    return shapeOrError(
        JPH::RotatedTranslatedShapeSettings(offset, rotation, shape->GetPtr()).Create());
}

} // namespace kagami::physics
