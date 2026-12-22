// SPDX-License-Identifier: Apache-2.0
// Joint components <-> physics joints (docs/physics.md §6). The registry alone tells which joints
// exist: a rebuild after a rollback finds the same ones.
#include "physics_sync.hpp"

#include <kagami/core/assert.hpp>

#include <cmath>
#include <numbers>

namespace kagami::runtime {
namespace {

/// Anchors in an entity frame, m.
constexpr double kMaxAnchor = 1e4;
/// Lengths of axes and normals, Hz and damping ratios.
constexpr float kMinDirection = 1e-3F;
constexpr float kMaxFactor = 1e3F;
/// Limits (m) and targets (m, rad, or those per second), and N or N m.
constexpr double kMaxTravel = 1e6;
constexpr double kMaxEffort = 1e15;

[[nodiscard]] bool within(double value, double limit) noexcept {
    return std::abs(value) <= limit; // False for NaN.
}

[[nodiscard]] bool nearby(const Vec3d& v) noexcept {
    return within(v.x, kMaxAnchor) && within(v.y, kMaxAnchor) && within(v.z, kMaxAnchor);
}

[[nodiscard]] bool factor(float value) noexcept {
    return value >= 0.0F && value <= kMaxFactor;
}

/// Whether the two span a plane.
[[nodiscard]] bool frame(const Vec3& axis, const Vec3& normal) noexcept {
    const float a = length(axis);
    const float n = length(normal);
    return a >= kMinDirection && a <= kMaxFactor && n >= kMinDirection && n <= kMaxFactor &&
           length(cross(axis, normal)) >= kMinDirection * a * n;
}

[[nodiscard]] Result<void> validateLimits(const Joint& joint) {
    const float min = joint.limitMin;
    const float max = joint.limitMax;
    if (!within(min, kMaxTravel) || !within(max, kMaxTravel)) {
        return makeError(ErrorCode::InvalidArgument, "joint limits must be within 1e6");
    }
    switch (joint.kind) {
    case JointKind::Fixed:
        return {};
    case JointKind::Hinge:
    case JointKind::Slider:
        if (min > max) {
            return {};
        }
        if (min > 0.0F || max < 0.0F || min == max) {
            return makeError(ErrorCode::InvalidArgument,
                             "hinge and slider limits need limitMin <= 0 <= limitMax, not both 0; "
                             "limitMin > limitMax is free");
        }
        if (joint.kind == JointKind::Hinge &&
            (min < -std::numbers::pi_v<float> || max > std::numbers::pi_v<float>)) {
            return makeError(ErrorCode::InvalidArgument, "hinge limits must be in [-pi, pi]");
        }
        return {};
    case JointKind::Distance:
        if (min < 0.0F || min > max) {
            return makeError(ErrorCode::InvalidArgument,
                             "a distance joint needs 0 <= limitMin <= limitMax");
        }
        return {};
    }
    return makeError(ErrorCode::InvalidArgument, "invalid JointKind");
}

[[nodiscard]] Result<void> validateMotor(const Joint& joint) {
    if (!within(joint.motorTarget, kMaxTravel) || !(joint.motorLimit >= 0.0F) ||
        !within(joint.motorLimit, kMaxEffort) || !factor(joint.frequency) ||
        !factor(joint.damping)) {
        return makeError(
            ErrorCode::InvalidArgument,
            "joint needs a motorTarget within 1e6, motorLimit in [0, 1e15], and frequency and "
            "damping in [0, 1000]");
    }
    if (joint.motor == JointMotor::Off) {
        return {};
    }
    if (joint.kind != JointKind::Hinge && joint.kind != JointKind::Slider) {
        return makeError(ErrorCode::InvalidArgument, "only Hinge and Slider joints have a motor");
    }
    if (joint.motor == JointMotor::Position && joint.frequency == 0.0F) {
        return makeError(ErrorCode::InvalidArgument, "motor Position needs frequency > 0");
    }
    return {};
}

/// Why `joint` cannot act on the entities it names, or null when it can.
[[nodiscard]] const char* obstacle(const Registry& registry, const Joint& joint) {
    const auto* a = registry.get<RigidBody>(joint.a);
    const auto* b = registry.get<RigidBody>(joint.b);
    if (a == nullptr || (joint.b.isValid() && b == nullptr)) {
        return "a joint needs an entity `a` with a RigidBody, and a `b` with one or none";
    }
    if (joint.a == joint.b) {
        return "a joint cannot hold an entity to itself";
    }
    if (a->motion != MotionType::Dynamic && (b == nullptr || b->motion != MotionType::Dynamic)) {
        return "one body of a joint must be Dynamic";
    }
    return nullptr;
}

[[nodiscard]] physics::JointKind kindOf(JointKind kind) noexcept {
    switch (kind) {
    case JointKind::Fixed:
        return physics::JointKind::Fixed;
    case JointKind::Hinge:
        return physics::JointKind::Hinge;
    case JointKind::Slider:
        return physics::JointKind::Slider;
    case JointKind::Distance:
        return physics::JointKind::Distance;
    }
    KAGAMI_ASSERT(false, "invalid JointKind");
    return physics::JointKind::Fixed;
}

[[nodiscard]] physics::JointMotor motorOf(JointMotor motor) noexcept {
    switch (motor) {
    case JointMotor::Off:
        return physics::JointMotor::Off;
    case JointMotor::Velocity:
        return physics::JointMotor::Velocity;
    case JointMotor::Position:
        return physics::JointMotor::Position;
    }
    KAGAMI_ASSERT(false, "invalid JointMotor");
    return physics::JointMotor::Off;
}

/// Makes the physics joint of `entity` that of `joint`, or removes it while `joint` cannot act.
void syncJoint(EntityPhysics& physics, const Registry& registry, Entity entity,
               const Joint& joint) {
    if (obstacle(registry, joint) != nullptr) {
        physics.world.removeJoint(jointOf(entity));
        return;
    }
    physics.world.setJoint(
        jointOf(entity),
        {.kind = kindOf(joint.kind),
         .a = bodyOf(physics, joint.a),
         .b = joint.b.isValid() ? bodyOf(physics, joint.b) : physics::BodyId{},
         .frameA = {.anchor = joint.anchorA, .axis = joint.axisA, .normal = joint.normalA},
         .frameB = {.anchor = joint.anchorB, .axis = joint.axisB, .normal = joint.normalB},
         .limitMin = joint.limitMin,
         .limitMax = joint.limitMax,
         .motor = motorOf(joint.motor),
         .motorTarget = joint.motorTarget,
         .motorLimit = joint.motorLimit,
         .frequency = joint.frequency,
         .damping = joint.damping,
         .collideConnected = joint.collideConnected != 0});
}

} // namespace

Result<void> validateJoint(const Joint& joint) {
    if (!nearby(joint.anchorA) ||
        !(joint.b.isValid() ? nearby(joint.anchorB) : inWorld(joint.anchorB))) {
        return makeError(ErrorCode::InvalidArgument,
                         "joint anchors must be within 10 km of their entity, or within 1e9 m in "
                         "world space");
    }
    if (!frame(joint.axisA, joint.normalA) || !frame(joint.axisB, joint.normalB)) {
        return makeError(ErrorCode::InvalidArgument,
                         "joint axes and normals need lengths in [0.001, 1000] and must not be "
                         "parallel");
    }
    if (joint.collideConnected > 1) {
        return makeError(ErrorCode::InvalidArgument, "collideConnected is 0 or 1");
    }
    if (auto limits = validateLimits(joint); !limits) {
        return limits;
    }
    return validateMotor(joint);
}

Result<void> validateNewJoint(const Registry& registry, const Joint& joint) {
    if (auto valid = validateJoint(joint); !valid) {
        return valid;
    }
    if (const char* reason = obstacle(registry, joint); reason != nullptr) {
        return makeError(ErrorCode::InvalidArgument, reason);
    }
    return {};
}

void syncJoint(EntityPhysics& physics, const Registry& registry, Entity entity) {
    syncJoint(physics, registry, entity, *registry.get<Joint>(entity));
}

void syncJointsOf(EntityPhysics& physics, const Registry& registry, Entity body) {
    for (const Entity entity : registry.entities()) {
        const auto* joint = registry.get<Joint>(entity);
        if (joint != nullptr && (joint->a == body || joint->b == body)) {
            syncJoint(physics, registry, entity, *joint);
        }
    }
}

void syncJoints(EntityPhysics& physics, const Registry& registry) {
    for (const Entity entity : registry.entities()) {
        if (const auto* joint = registry.get<Joint>(entity); joint != nullptr) {
            syncJoint(physics, registry, entity, *joint);
        }
    }
}

void detachJoints(Registry& registry, Entity removed) {
    registry.each<Joint>([removed](Entity, Joint& joint) {
        if (joint.a == removed || joint.b == removed) {
            joint.a = {};
            joint.b = {};
        }
    });
}

} // namespace kagami::runtime
