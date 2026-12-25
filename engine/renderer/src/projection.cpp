// SPDX-License-Identifier: Apache-2.0
// Projections of the camera, perspective and orthographic (docs/orthographic.md).

#include "renderer_impl.hpp"

#include <kagami/core/math.hpp>

#include <cmath>

namespace kagami::renderer {
namespace {

/// Meters; D32 resolves 0.06 mm over it.
constexpr float kOrthographicFar = 1000.0F;

} // namespace

Mat4 viewProjection(const CameraDesc& camera, const Vec3d& origin, float aspect) {
    const Mat4 view = makeViewMatrix(camera.rotation, toCameraRelative(camera.position, origin));
    if (camera.orthographicHeight > 0.0F) {
        return makeReverseZOrthographic(camera.orthographicHeight, aspect, camera.nearPlane,
                                        kOrthographicFar) *
               view;
    }
    return makeInfiniteReverseZPerspective(camera.verticalFov, aspect, camera.nearPlane) * view;
}

Mat4 inverseViewProjection(const CameraDesc& camera, float aspect) {
    if (camera.orthographicHeight > 0.0F) {
        const float h = 0.5F * camera.orthographicHeight;
        const Mat4 inverseProjection{{{
            {h * aspect, 0, 0, 0},
            {0, -h, 0, 0},
            {0, 0, kOrthographicFar - camera.nearPlane, -kOrthographicFar},
            {0, 0, 0, 1},
        }}};
        return makeRigidTransform(camera.rotation, {}) * inverseProjection;
    }
    const float f = 1.0F / std::tan(camera.verticalFov * 0.5F);
    const Mat4 inverseProjection{{{
        {aspect / f, 0, 0, 0},
        {0, -1.0F / f, 0, 0},
        {0, 0, 0, -1},
        {0, 0, 1.0F / camera.nearPlane, 0},
    }}};
    return makeRigidTransform(camera.rotation, {}) * inverseProjection;
}

float orthographicDistance(const CameraDesc& camera) {
    return camera.orthographicHeight / (2.0F * std::tan(0.5F * equivalentFov(camera)));
}

} // namespace kagami::renderer
