// SPDX-License-Identifier: Apache-2.0
#include "component_rules.hpp"

#include <kagami/core/math.hpp>
#include <kagami/runtime/components.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>

namespace kagami::editor {
namespace {

using namespace runtime; // NOLINT(google-build-using-namespace): the rules name many of its types.

void settle(Light& light, std::string_view field) {
    if (field == "innerCone") {
        light.outerCone = std::max(light.outerCone, light.innerCone);
    } else {
        light.innerCone = std::min(light.innerCone, light.outerCone);
    }
    if (light.kind != LightKind::Spot) {
        light.ies = {};
        light.gobo = {};
    }
    if (light.kind == LightKind::Rect) {
        light.response = LightResponse::Physical;
    }
    constexpr float kWidestGobo = 1.5F;
    if (!light.gobo.isNull() && light.outerCone > kWidestGobo) {
        if (field == "gobo") {
            light.outerCone = kWidestGobo;
            light.innerCone = std::min(light.innerCone, light.outerCone);
        } else {
            light.gobo = {};
        }
    }
}

void settle(RigidBody& body, std::string_view field) {
    if (field == "collider") {
        if (!body.collider.isNull()) {
            body.shape = ShapeKind::Collider;
        } else if (body.shape == ShapeKind::Collider) {
            body.shape = ShapeKind::Box;
        }
    }
    if (body.shape != ShapeKind::Collider) {
        body.collider = {};
        body.shapeScale = {1.0F, 1.0F, 1.0F};
    }
    if (body.motion != MotionType::Dynamic) {
        body.lockedAxes = 0;
        body.sweep = SweepMode::Discrete;
    } else if (body.role == BodyRole::Sensor) {
        if (field == "role") {
            body.motion = MotionType::Kinematic;
            body.lockedAxes = 0;
            body.sweep = SweepMode::Discrete;
        } else {
            body.role = BodyRole::Solid;
        }
    }
}

void settle(Spin& spin, std::string_view /*field*/) {
    const float size = length(spin.axis);
    spin.axis = size > 1e-6F ? spin.axis * (1.0F / size) : Vec3{0.0F, 1.0F, 0.0F};
}

void settle(Flurry& flurry, std::string_view field) {
    if (field == "scaleMin") {
        flurry.scaleMax = std::max(flurry.scaleMax, flurry.scaleMin);
    } else {
        flurry.scaleMin = std::min(flurry.scaleMin, flurry.scaleMax);
    }
}

void settle(ParticleEmitter& emitter, std::string_view field) {
    constexpr float kMostParticles = 4096.0F;
    if (emitter.rate * emitter.lifetime > kMostParticles) {
        float& other = field == "rate" ? emitter.lifetime : emitter.rate;
        const float changed = field == "rate" ? emitter.rate : emitter.lifetime;
        other = std::nextafter(kMostParticles / changed, 0.0F);
    }
}

void settle(Mirror& mirror, std::string_view field) {
    Vec3& other = field == "halfU" ? mirror.halfV : mirror.halfU;
    const Vec3& changed = field == "halfU" ? mirror.halfU : mirror.halfV;
    if (const float square = dot(changed, changed); square > 0.0F) {
        other = other - (changed * (dot(other, changed) / square));
    }
}

/// The normal of a joint is not along its axis; the one that did not change makes way.
void settle(Vec3& axis, Vec3& normal, bool axisChanged) {
    const Vec3 changed = axisChanged ? axis : normal;
    if (length(cross(axis, normal)) > 1e-3F * length(axis) * length(normal)) {
        return;
    }
    const Vec3 across = cross(changed, Vec3{1.0F, 0.0F, 0.0F});
    const Vec3 other = dot(across, across) > 0.01F * dot(changed, changed)
                           ? across
                           : cross(changed, Vec3{0.0F, 1.0F, 0.0F});
    if (const float size = length(other); size > 0.0F) {
        (axisChanged ? normal : axis) = other * (1.0F / size);
    }
}

void settleLimits(Joint& joint, std::string_view field) {
    float& least = joint.limitMin;
    float& most = joint.limitMax;
    if (joint.kind == JointKind::Distance) {
        least = std::max(least, 0.0F);
        most = std::max(most, 0.0F);
        if (field == "limitMax") {
            least = std::min(least, most);
        } else {
            most = std::max(most, least);
        }
        return;
    }
    if (joint.kind == JointKind::Hinge) {
        constexpr float kHalfTurn = std::numbers::pi_v<float>;
        least = std::clamp(least, -kHalfTurn, kHalfTurn);
        most = std::clamp(most, -kHalfTurn, kHalfTurn);
    }
    if (least > most) {
        return; // Free.
    }
    least = std::min(least, 0.0F);
    most = std::max(most, 0.0F);
    if (field == "kind" && least == most) {
        least = 1.0F; // Free.
    }
}

void settle(Joint& joint, std::string_view field) {
    if (field == "kind" || field == "limitMin" || field == "limitMax") {
        settleLimits(joint, field);
    }
    settle(joint.axisA, joint.normalA, field != "normalA");
    settle(joint.axisB, joint.normalB, field != "normalB");
    if (joint.kind != JointKind::Hinge && joint.kind != JointKind::Slider) {
        joint.motor = JointMotor::Off;
    }
    if (field == "motor" && joint.motor == JointMotor::Position && joint.frequency == 0.0F) {
        joint.frequency = 2.0F; // The spring of the motor needs one.
    }
}

/// `least` stays below `most` along each axis; the one that did not change makes way.
void settle(Vec3d& least, Vec3d& most, bool leastChanged) {
    const auto along = [&](double& a, double& b) {
        if (a > b) {
            (leastChanged ? b : a) = leastChanged ? a : b;
        }
    };
    along(least.x, most.x);
    along(least.y, most.y);
    along(least.z, most.z);
}

void settle(CameraRig& rig, std::string_view field) {
    settle(rig.boundsMin, rig.boundsMax, field == "boundsMin");
}

void settle(Environment& environment, std::string_view field) {
    if (field == "map") {
        if (!environment.map.isNull()) {
            environment.mode = EnvironmentMode::Map;
        } else if (environment.mode == EnvironmentMode::Map) {
            environment.mode = EnvironmentMode::Atmosphere;
        }
    }
}

template <typename T>
void as(std::span<std::byte> value, std::string_view field) {
    T typed;
    std::memcpy(&typed, value.data(), sizeof(T));
    settle(typed, field);
    std::memcpy(value.data(), &typed, sizeof(T));
}

template <typename... T>
void settleOneOf(std::uint32_t id, std::span<std::byte> value, std::string_view field) {
    ((kComponentId<T> == id ? as<T>(value, field) : void()), ...);
}

} // namespace

void settleComponent(std::uint32_t component, std::span<std::byte> value, std::string_view field) {
    settleOneOf<Light, RigidBody, Spin, Flurry, ParticleEmitter, Mirror, CameraRig, Joint>(
        component, value, field);
}

void settleResource(std::uint32_t resource, std::span<std::byte> value, std::string_view field) {
    if (resource == kResourceId<Environment>) {
        as<Environment>(value, field);
    }
}

} // namespace kagami::editor
