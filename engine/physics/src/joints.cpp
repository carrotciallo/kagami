// SPDX-License-Identifier: Apache-2.0
// Joints (docs/physics.md §6). Jolt solves constraints by priority, which is the joint's id here,
// so neither the order of additions and removals nor a rebuild changes the result.
#include "world_impl.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/physics/world.hpp>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <numbers>

namespace kagami::physics {
namespace {

constexpr float kPi = std::numbers::pi_v<float>;
/// A position motor this close to its target (rad or m) lets its bodies fall asleep.
constexpr float kArrived = 1e-3F;

/// A JointFrame about the center of mass, with a unit axis and a unit normal perpendicular to it.
struct LocalFrame {
    JPH::RVec3 point;
    JPH::Vec3 axis;
    JPH::Vec3 normal;
};

[[nodiscard]] LocalFrame localFrame(const JointFrame& frame, const JPH::Body& body) {
    const JPH::Vec3 axis = toJolt(frame.axis).Normalized();
    const JPH::Vec3 normal = toJolt(frame.normal);
    return {.point = toJolt(frame.anchor) - body.GetShape()->GetCenterOfMass(),
            .axis = axis,
            .normal = (normal - (axis * axis.Dot(normal))).Normalized()};
}

[[nodiscard]] bool holds(const Joint& joint, BodyId body) {
    return joint.desc.a == body || joint.desc.b == body;
}

[[nodiscard]] bool limited(const JointDesc& desc) {
    return desc.limitMin <= desc.limitMax;
}

[[nodiscard]] JPH::EMotorState toJolt(JointMotor motor) {
    switch (motor) {
    case JointMotor::Off:
        return JPH::EMotorState::Off;
    case JointMotor::Velocity:
        return JPH::EMotorState::Velocity;
    case JointMotor::Position:
        return JPH::EMotorState::Position;
    }
    KAGAMI_ASSERT(false, "invalid JointMotor");
    return JPH::EMotorState::Off;
}

[[nodiscard]] JPH::MotorSettings motorSettings(const JointDesc& desc) {
    return {desc.frequency, desc.damping, desc.motorLimit, desc.motorLimit};
}

void setMotor(JPH::HingeConstraint& hinge, const JointDesc& desc) {
    hinge.GetMotorSettings() = motorSettings(desc);
    hinge.SetTargetAngularVelocity(desc.motor == JointMotor::Velocity ? desc.motorTarget : 0.0F);
    hinge.SetTargetAngle(desc.motor == JointMotor::Position ? desc.motorTarget : 0.0F);
    hinge.SetMotorState(toJolt(desc.motor));
}

void setMotor(JPH::SliderConstraint& slider, const JointDesc& desc) {
    slider.GetMotorSettings() = motorSettings(desc);
    slider.SetTargetVelocity(desc.motor == JointMotor::Velocity ? desc.motorTarget : 0.0F);
    slider.SetTargetPosition(desc.motor == JointMotor::Position ? desc.motorTarget : 0.0F);
    slider.SetMotorState(toJolt(desc.motor));
}

// The kind of a joint tells the class of its constraint (createConstraint()), so the casts below
// are safe; engine code has no RTTI.

[[nodiscard]] JPH::HingeConstraint& hingeOf(const Joint& joint) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast): see above.
    return static_cast<JPH::HingeConstraint&>(*joint.constraint);
}

[[nodiscard]] JPH::SliderConstraint& sliderOf(const Joint& joint) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast): see above.
    return static_cast<JPH::SliderConstraint&>(*joint.constraint);
}

void setMotor(const Joint& joint) {
    switch (joint.desc.kind) {
    case JointKind::Hinge:
        setMotor(hingeOf(joint), joint.desc);
        return;
    case JointKind::Slider:
        setMotor(sliderOf(joint), joint.desc);
        return;
    case JointKind::Fixed:
    case JointKind::Distance:
        return;
    }
}

/// Whether setMotor() is all it takes to turn a joint of `from` into one of `to`.
[[nodiscard]] bool sameButMotor(JointDesc from, const JointDesc& to) {
    from.motor = to.motor;
    from.motorTarget = to.motorTarget;
    from.motorLimit = to.motorLimit;
    if (to.kind != JointKind::Distance) { // There it is the spring of the limits.
        from.frequency = to.frequency;
        from.damping = to.damping;
    }
    return from == to;
}

/// How far a position motor is from its target.
[[nodiscard]] float distanceToTarget(const Joint& joint) {
    if (joint.desc.kind == JointKind::Slider) {
        const JPH::SliderConstraint& slider = sliderOf(joint);
        return std::abs(slider.GetCurrentPosition() - slider.GetTargetPosition());
    }
    const JPH::HingeConstraint& hinge = hingeOf(joint);
    return std::abs(std::remainder(hinge.GetCurrentAngle() - hinge.GetTargetAngle(), 2.0F * kPi));
}

/// Whether the motor of `joint` has work to do.
[[nodiscard]] bool driven(const Joint& joint) {
    if (joint.desc.kind != JointKind::Hinge && joint.desc.kind != JointKind::Slider) {
        return false;
    }
    switch (joint.desc.motor) {
    case JointMotor::Off:
        return false;
    case JointMotor::Velocity:
        return joint.desc.motorTarget != 0.0F;
    case JointMotor::Position:
        return distanceToTarget(joint) > kArrived;
    }
    KAGAMI_ASSERT(false, "invalid JointMotor");
    return false;
}

[[nodiscard]] JPH::Ref<JPH::TwoBodyConstraint> createConstraint(const JointDesc& desc,
                                                                const JointFrame& frameB,
                                                                JPH::Body& bodyB,
                                                                JPH::Body& bodyA) {
    const LocalFrame from = localFrame(frameB, bodyB);
    const LocalFrame to = localFrame(desc.frameA, bodyA);
    switch (desc.kind) {
    case JointKind::Fixed: {
        JPH::FixedConstraintSettings settings;
        settings.mSpace = JPH::EConstraintSpace::LocalToBodyCOM;
        settings.mPoint1 = from.point;
        settings.mAxisX1 = from.axis;
        settings.mAxisY1 = from.normal;
        settings.mPoint2 = to.point;
        settings.mAxisX2 = to.axis;
        settings.mAxisY2 = to.normal;
        return settings.Create(bodyB, bodyA);
    }
    case JointKind::Hinge: {
        JPH::HingeConstraintSettings settings;
        settings.mSpace = JPH::EConstraintSpace::LocalToBodyCOM;
        settings.mPoint1 = from.point;
        settings.mHingeAxis1 = from.axis;
        settings.mNormalAxis1 = from.normal;
        settings.mPoint2 = to.point;
        settings.mHingeAxis2 = to.axis;
        settings.mNormalAxis2 = to.normal;
        settings.mLimitsMin = limited(desc) ? desc.limitMin : -kPi;
        settings.mLimitsMax = limited(desc) ? desc.limitMax : kPi;
        return settings.Create(bodyB, bodyA);
    }
    case JointKind::Slider: {
        JPH::SliderConstraintSettings settings;
        settings.mSpace = JPH::EConstraintSpace::LocalToBodyCOM;
        settings.mPoint1 = from.point;
        settings.mSliderAxis1 = from.axis;
        settings.mNormalAxis1 = from.normal;
        settings.mPoint2 = to.point;
        settings.mSliderAxis2 = to.axis;
        settings.mNormalAxis2 = to.normal;
        settings.mLimitsMin = limited(desc) ? desc.limitMin : -FLT_MAX;
        settings.mLimitsMax = limited(desc) ? desc.limitMax : FLT_MAX;
        return settings.Create(bodyB, bodyA);
    }
    case JointKind::Distance: {
        JPH::DistanceConstraintSettings settings;
        settings.mSpace = JPH::EConstraintSpace::LocalToBodyCOM;
        settings.mPoint1 = from.point;
        settings.mPoint2 = to.point;
        settings.mMinDistance = desc.limitMin;
        settings.mMaxDistance = desc.limitMax;
        settings.mLimitsSpringSettings = JPH::SpringSettings(JPH::ESpringMode::FrequencyAndDamping,
                                                             desc.frequency, desc.damping);
        return settings.Create(bodyB, bodyA);
    }
    }
    KAGAMI_ASSERT(false, "invalid JointKind");
    return nullptr;
}

} // namespace

std::vector<Joint>::iterator World::Impl::findJoint(JointId id) {
    const auto it = std::ranges::lower_bound(joints, id, {}, &Joint::id);
    return it != joints.end() && it->id == id ? it : joints.end();
}

void World::Impl::createJoint(const JointDesc& jointDesc, JointId id) {
    const JPH::BodyLockInterfaceNoLock& bodies = system.GetBodyLockInterfaceNoLock();
    JPH::Body* bodyA = bodies.TryGetBody(bodyId(jointDesc.a));
    Joint joint{.id = id, .desc = jointDesc, .constraint = nullptr, .anchor = nullptr};
    JPH::Body* bodyB = nullptr;
    JointFrame frameB = jointDesc.frameB;
    if (jointDesc.b.isValid()) {
        bodyB = bodies.TryGetBody(bodyId(jointDesc.b));
    } else {
        // Not Body::sFixedToWorld at the origin: Jolt's local anchors are floats, which are 8 mm
        // apart at 100 km.
        const auto empty = JPH::EmptyShapeSettings().Create();
        joint.anchor =
            system.GetBodyInterfaceNoLock().CreateBodyWithoutID(JPH::BodyCreationSettings(
                empty.Get(), toJolt(jointDesc.frameB.anchor), JPH::Quat::sIdentity(),
                JPH::EMotionType::Static, layers::make({}, false)));
        frameB.anchor = {};
        bodyB = joint.anchor;
    }
    KAGAMI_ASSERT(bodyA != bodyB && (bodyA->IsDynamic() || bodyB->IsDynamic()),
                  "a joint needs two bodies, one of them dynamic");
    joint.constraint = createConstraint(jointDesc, frameB, *bodyB, *bodyA);
    joint.constraint->SetConstraintPriority(id.value);
    setMotor(joint);
    system.AddConstraint(joint.constraint);
    if (jointDesc.b.isValid() && !jointDesc.collideConnected) {
        contacts.forbid(jointDesc.a.value, jointDesc.b.value);
        // Jolt remembers which pairs may collide with the contacts.
        markUsed(freshBodies, jointDesc.a.value, true);
        markUsed(freshBodies, jointDesc.b.value, true);
    }
    wakeJoint(joint);
    joints.insert(std::ranges::lower_bound(joints, id, {}, &Joint::id), std::move(joint));
}

void World::Impl::releaseJoint(Joint& joint) {
    system.RemoveConstraint(joint.constraint);
    joint.constraint = nullptr;
    if (joint.anchor != nullptr) {
        system.GetBodyInterfaceNoLock().DestroyBodyWithoutID(joint.anchor);
        joint.anchor = nullptr;
    } else if (!joint.desc.collideConnected) {
        contacts.allow(joint.desc.a.value, joint.desc.b.value);
        markUsed(freshBodies, joint.desc.a.value, true);
        markUsed(freshBodies, joint.desc.b.value, true);
    }
}

std::vector<Joint>::iterator World::Impl::eraseJoint(std::vector<Joint>::iterator joint) {
    wakeJoint(*joint);
    releaseJoint(*joint);
    return joints.erase(joint);
}

void World::Impl::removeJointsOf(BodyId body) {
    for (auto joint = joints.begin(); joint != joints.end();) {
        joint = holds(*joint, body) ? eraseJoint(joint) : joint + 1;
    }
}

void World::Impl::coolJointsOf(BodyId body) {
    for (const Joint& joint : joints) {
        if (holds(joint, body)) {
            joint.constraint->ResetWarmStart();
        }
    }
}

void World::Impl::wakeJoint(const Joint& joint) {
    JPH::BodyInterface& bodies = system.GetBodyInterfaceNoLock();
    for (const JPH::Body* body : {joint.constraint->GetBody1(), joint.constraint->GetBody2()}) {
        if (body->IsDynamic()) {
            bodies.ActivateBody(body->GetID());
            bodies.ResetSleepTimer(body->GetID());
        }
    }
}

void World::Impl::wakeDriven() {
    for (const Joint& joint : joints) {
        if (driven(joint)) {
            wakeJoint(joint);
        }
    }
}

void World::Impl::writeJoints(BinaryWriter& out) const {
    out.u32(static_cast<std::uint32_t>(joints.size()));
    for (const Joint& joint : joints) {
        out.u32(joint.id.value);
    }
}

bool World::Impl::readJoints(BinaryReader& in) const {
    return in.u32() == joints.size() && std::ranges::all_of(joints, [&in](const Joint& joint) {
               return in.u32() == joint.id.value;
           });
}

void World::setJoint(JointId id, const JointDesc& desc) {
    KAGAMI_ASSERT(id.isValid(), "invalid joint id");
    KAGAMI_ASSERT((desc.kind == JointKind::Hinge || desc.kind == JointKind::Slider) ||
                      desc.motor == JointMotor::Off,
                  "only hinge and slider joints take a motor");
    Impl& w = *impl_;
    const auto joint = w.findJoint(id);
    if (joint == w.joints.end()) {
        w.createJoint(desc, id);
        return;
    }
    if (joint->desc == desc) {
        return;
    }
    if (sameButMotor(joint->desc, desc)) {
        joint->desc = desc;
        setMotor(*joint);
        w.wakeJoint(*joint);
        return;
    }
    w.eraseJoint(joint);
    w.createJoint(desc, id);
}

void World::removeJoint(JointId id) {
    Impl& w = *impl_;
    const auto joint = w.findJoint(id);
    if (joint != w.joints.end()) {
        w.eraseJoint(joint);
    }
}

} // namespace kagami::physics
