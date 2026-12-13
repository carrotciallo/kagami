// SPDX-License-Identifier: Apache-2.0
#include "validation.hpp"

#include <kagami/core/math.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <utility>

namespace kagami::runtime {
namespace {

[[nodiscard]] bool finite(double value) noexcept {
    return std::isfinite(value);
}

[[nodiscard]] bool positive(float value) noexcept {
    return std::isfinite(value) && value > 0.0F;
}

[[nodiscard]] Result<void> validateColor(const Vec3& color) {
    const std::array<float, 3> c{color.x, color.y, color.z};
    const bool valid =
        std::ranges::all_of(c, [](float v) { return std::isfinite(v) && v >= 0.0F; });
    const bool lit = std::ranges::any_of(c, [](float v) { return v > 0.0F; });
    if (!valid || !lit) {
        return makeError(ErrorCode::InvalidArgument,
                         "light color must be finite, non-negative and not black");
    }
    return {};
}

} // namespace

Result<Transform> validated(const Transform& transform) {
    const Vec3d& p = transform.position;
    const Quat& q = transform.rotation;
    const Vec3& s = transform.scale;
    if (!finite(p.x) || !finite(p.y) || !finite(p.z)) {
        return makeError(ErrorCode::InvalidArgument, "transform position must be finite");
    }
    const float qLength = std::sqrt((q.x * q.x) + (q.y * q.y) + (q.z * q.z) + (q.w * q.w));
    if (!std::isfinite(qLength) || std::abs(qLength - 1.0F) > 1e-2F) {
        return makeError(ErrorCode::InvalidArgument,
                         "transform rotation must be a unit quaternion");
    }
    if (!positive(s.x) || !positive(s.y) || !positive(s.z)) {
        return makeError(ErrorCode::InvalidArgument, "transform scale must be positive and finite");
    }
    return Transform{.position = p, .rotation = normalize(q), .scale = s};
}

Result<void> validateLight(const Light& light) {
    if (!std::isfinite(light.intensity) || light.intensity < 0.0F) {
        return makeError(ErrorCode::InvalidArgument, "light intensity must be finite and >= 0");
    }
    if (!std::isfinite(light.outerCone) || !std::isfinite(light.innerCone) ||
        light.innerCone < 0.0F || light.innerCone > light.outerCone) {
        return makeError(ErrorCode::InvalidArgument, "spot cones need 0 <= inner <= outer");
    }
    if (!positive(light.size.x) || !positive(light.size.y)) {
        return makeError(ErrorCode::InvalidArgument, "rect light size must be positive");
    }
    if (!std::isfinite(light.radius) || light.radius < 0.0F) {
        return makeError(ErrorCode::InvalidArgument, "light radius must be finite and >= 0");
    }
    if (!std::isfinite(light.angularRadius) || light.angularRadius < 0.0F ||
        light.angularRadius >= 0.5F * kPi) {
        return makeError(ErrorCode::InvalidArgument,
                         "light angularRadius must be in [0, pi/2) radians");
    }
    if ((!light.ies.isNull() || !light.gobo.isNull()) && light.kind != LightKind::Spot) {
        return makeError(ErrorCode::InvalidArgument, "IES profiles and gobos need a Spot light");
    }
    if (!light.gobo.isNull() && !(light.outerCone < 0.5F * kPi)) {
        return makeError(ErrorCode::InvalidArgument, "a gobo needs an outerCone below pi/2");
    }
    return validateColor(light.color);
}

Result<void> validateSun(const Registry& registry, Entity self, const Light& light) {
    if (light.kind != LightKind::Sun) {
        return {};
    }
    for (const Entity e : registry.entities()) {
        const auto* other = registry.get<Light>(e);
        if (e != self && other != nullptr && other->kind == LightKind::Sun) {
            return makeError(ErrorCode::InvalidArgument, "a world holds at most one Sun light");
        }
    }
    return {};
}

Result<void> validateLoaded(const Registry& registry) {
    bool sun = false;
    for (const Entity e : registry.entities()) {
        if (registry.get<Spin>(e) != nullptr) {
            if (auto valid =
                    validateSpinBody(registry.get<RigidBody>(e), registry.get<Character>(e));
                !valid) {
                return valid;
            }
        }
        const auto* light = registry.get<Light>(e);
        if (light == nullptr) {
            continue;
        }
        if (auto valid = validateLight(*light); !valid) {
            return valid;
        }
        if (light->kind == LightKind::Sun && std::exchange(sun, true)) {
            return makeError(ErrorCode::InvalidArgument, "a world holds at most one Sun light");
        }
    }
    return {};
}

Result<void> validateSpinBody(const RigidBody* body, const Character* character) {
    if ((body != nullptr && body->motion != MotionType::Kinematic) || character != nullptr) {
        return makeError(ErrorCode::InvalidArgument,
                         "Spin needs an entity without physics or a kinematic rigid body");
    }
    return {};
}

Result<void> validateParticleEmitter(const ParticleEmitter& emitter) {
    const auto unit = [](float v) { return std::isfinite(v) && v >= 0.0F && v <= 1.0F; };
    const auto unitColor = [&unit](const Vec3& c) { return unit(c.x) && unit(c.y) && unit(c.z); };
    const Vec3& a = emitter.acceleration;
    const Vec3& e = emitter.emission;
    const bool valid =
        std::isfinite(emitter.rate) && emitter.rate >= 0.0F && positive(emitter.lifetime) &&
        emitter.rate * emitter.lifetime <= kMaxParticlesPerEmitter &&
        std::isfinite(emitter.speed) && emitter.speed >= 0.0F && std::isfinite(emitter.coneAngle) &&
        emitter.coneAngle >= 0.0F && emitter.coneAngle <= kPi && std::isfinite(a.x) &&
        std::isfinite(a.y) && std::isfinite(a.z) && positive(emitter.sizeStart) &&
        positive(emitter.sizeEnd) && unitColor(emitter.colorStart) && unitColor(emitter.colorEnd) &&
        unit(emitter.opacityStart) && unit(emitter.opacityEnd) && std::isfinite(e.x) &&
        std::isfinite(e.y) && std::isfinite(e.z) && e.x >= 0.0F && e.y >= 0.0F && e.z >= 0.0F;
    if (!valid) {
        return makeError(ErrorCode::InvalidArgument,
                         "particle emitter needs rate >= 0, lifetime > 0, rate * lifetime <= "
                         "4096, speed >= 0, coneAngle in [0, pi], finite acceleration, positive "
                         "sizes, colors and opacities in [0, 1] and non-negative emission");
    }
    return {};
}

Result<void> validateFog(const Fog& fog) {
    const auto unit = [](float v) { return std::isfinite(v) && v >= 0.0F && v <= 1.0F; };
    const Vec3& a = fog.albedo;
    const bool valid = std::isfinite(fog.density) && fog.density >= 0.0F &&
                       std::isfinite(fog.heightFalloff) && fog.heightFalloff >= 0.0F && unit(a.x) &&
                       unit(a.y) && unit(a.z) && std::isfinite(fog.g) && std::abs(fog.g) < 1.0F;
    if (!valid) {
        return makeError(
            ErrorCode::InvalidArgument,
            "fog needs density >= 0, heightFalloff >= 0, albedo in [0, 1] and |g| < 1");
    }
    return {};
}

Result<void> validateCamera(const Camera& camera) {
    constexpr float kMaxEv100 = 30.0F;
    constexpr std::uint32_t kMaxBlades = 16;
    const auto finite = [](float v) { return std::isfinite(v); };
    const auto tilt = [](float v) { return std::isfinite(v) && std::abs(v) < 0.5F * kPi; };
    const bool view = finite(camera.verticalFov) && camera.verticalFov > 0.0F &&
                      camera.verticalFov < kPi && finite(camera.ev100) &&
                      std::abs(camera.ev100) <= kMaxEv100;
    const bool lens =
        finite(camera.focalLength) && camera.focalLength > 0.0F && finite(camera.fNumber) &&
        (camera.fNumber == 0.0F || camera.fNumber >= 0.5F) && finite(camera.focusDistance) &&
        camera.focusDistance > 0.0F && finite(camera.shutterAngle) && camera.shutterAngle >= 0.0F &&
        camera.shutterAngle <= 2.0F * kPi &&
        (camera.bladeCount == 0 || (camera.bladeCount >= 3 && camera.bladeCount <= kMaxBlades)) &&
        tilt(camera.tiltShift.x) && tilt(camera.tiltShift.y);
    if (!view || !lens) {
        return makeError(
            ErrorCode::InvalidArgument,
            "camera needs 0 < fov < pi, EV100 in [-30, 30], focalLength > 0, fNumber 0 "
            "or >= 0.5, focusDistance > 0, shutterAngle in [0, 2pi], bladeCount 0 or "
            "3..16 and |tiltShift| < pi/2");
    }
    return {};
}

Result<void> validateSpin(const Spin& spin) {
    const float axisLength = length(spin.axis);
    if (!std::isfinite(axisLength) || std::abs(axisLength - 1.0F) > 1e-3F ||
        !std::isfinite(spin.radiansPerSecond)) {
        return makeError(ErrorCode::InvalidArgument, "spin needs a unit axis and a finite rate");
    }
    return {};
}

} // namespace kagami::runtime
