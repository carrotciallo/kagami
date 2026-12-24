// SPDX-License-Identifier: Apache-2.0
// Joints between bodies (docs/physics.md §6, gate P-joint of §9).
#include <kagami/core/binary_io.hpp>
#include <kagami/core/jobs.hpp>
#include <kagami/physics/world.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace physics = kagami::physics;
using kagami::Quat;
using kagami::Vec3;
using kagami::Vec3d;
using physics::BodyId;
using physics::JointId;
using physics::JointKind;
using physics::JointMotor;

namespace {

constexpr float kDt = 1.0F / 60.0F;
constexpr Vec3 kUp{0.0F, 1.0F, 0.0F};
constexpr Vec3 kX{1.0F, 0.0F, 0.0F};
constexpr Vec3 kZ{0.0F, 0.0F, 1.0F};

physics::World makeWorld(kagami::JobSystem* jobs = nullptr) {
    auto world = physics::World::create({}, jobs);
    REQUIRE(world.has_value());
    return std::move(*world);
}

BodyId add(physics::World& world, const physics::BodyDesc& desc) {
    const auto added = world.addBody(desc);
    REQUIRE(added.has_value());
    return added.value_or(BodyId{});
}

physics::BodyDesc box(const Vec3d& position, const Vec3& halfExtents,
                      physics::Motion motion = physics::Motion::Dynamic) {
    return {
        .shape = {.halfExtents = halfExtents}, .motion = motion, .pose = {.position = position}};
}

void step(physics::World& world, int ticks, std::span<const physics::CharacterMove> moves = {}) {
    for (int tick = 0; tick < ticks; ++tick) {
        REQUIRE(world.step(kDt, moves).has_value());
    }
}

std::vector<std::byte> save(const physics::World& world) {
    kagami::BinaryWriter out;
    world.saveState(out);
    return std::move(out).take();
}

/// The turn about Y.
float yaw(const physics::World& world, BodyId body) {
    const Quat q = world.bodyState(body).pose.rotation;
    return 2.0F * std::atan2(q.y, q.w);
}

double distance(const Vec3d& a, const Vec3d& b) {
    return std::hypot(a.x - b.x, a.y - b.y, a.z - b.z);
}

/// A door on a post, a platform on rails that carries a character, two boxes welded together, and
/// a pendulum on a rod.
struct Rig {
    static constexpr int kJoints = 5;

    Vec3d origin;
    std::vector<BodyId> bodies;
    std::vector<physics::BodyDesc> descs;
    std::vector<physics::JointDesc> joints;
    physics::CharacterDesc rider;

    explicit Rig(const Vec3d& at) : origin(at) {
        descs = {
            box(at + Vec3d{0.0, -0.5, 0.0}, {20.0F, 0.5F, 20.0F}, physics::Motion::Static),
            box(at + Vec3d{-5.0, 1.0, 0.0}, {0.1F, 1.0F, 0.1F}, physics::Motion::Static),
            box(at + Vec3d{-4.4, 1.1, 0.0}, {0.5F, 1.0F, 0.04F}),
            box(at + Vec3d{0.0, 1.0, 0.0}, {1.0F, 0.1F, 1.0F}),
            box(at + Vec3d{5.0, 3.0, 0.0}, {0.2F, 0.2F, 0.2F}),
            box(at + Vec3d{5.5, 3.0, 0.0}, {0.2F, 0.2F, 0.2F}),
            box(at + Vec3d{0.0, 5.0, -6.0}, {0.2F, 0.2F, 0.2F}),
            box(at + Vec3d{1.0, 3.4, -6.0}, {0.2F, 0.2F, 0.2F}),
        };
        rider = {.pose = {.position = at + Vec3d{0.0, 1.1, 0.0}}};
        for (std::uint32_t slot = 0; slot < descs.size(); ++slot) {
            bodies.push_back({.value = slot});
        }
        joints = {
            {.kind = JointKind::Hinge,
             .a = bodies[2],
             .b = bodies[1],
             .frameA = {.anchor = {-0.5, 0.0, 0.0}},
             .frameB = {.anchor = {0.1, 0.1, 0.0}},
             .limitMin = 0.0F,
             .limitMax = 1.5F,
             .motor = JointMotor::Velocity,
             .motorTarget = 1.0F,
             .motorLimit = 200.0F},
            {.kind = JointKind::Slider,
             .a = bodies[3],
             .frameA = {.axis = kX, .normal = kUp},
             .frameB = {.anchor = at + Vec3d{0.0, 1.0, 0.0}, .axis = kX, .normal = kUp},
             .limitMin = 0.0F,
             .limitMax = 3.0F,
             .motor = JointMotor::Velocity,
             .motorTarget = 0.5F,
             .motorLimit = 20000.0F},
            {.a = bodies[5],
             .b = bodies[4],
             .frameA = {.anchor = {-0.25, 0.0, 0.0}},
             .frameB = {.anchor = {0.25, 0.0, 0.0}}},
            {.kind = JointKind::Distance,
             .a = bodies[6],
             .frameB = {.anchor = at + Vec3d{0.0, 7.0, -6.0}},
             .limitMin = 2.0F,
             .limitMax = 2.0F},
            {.kind = JointKind::Distance,
             .a = bodies[7],
             .b = bodies[6],
             .limitMin = 1.0F,
             .limitMax = 2.0F},
        };
    }

    /// The joint ids do not follow the order of the additions.
    static JointId idOf(int joint) { return {static_cast<std::uint32_t>((joint * 7) % 10)}; }

    void build(physics::World& world, int without = -1) const {
        for (std::size_t i = 0; i < descs.size(); ++i) {
            REQUIRE(world.addBody(descs[i], bodies[i]).has_value());
        }
        REQUIRE(world.addCharacter(rider).has_value());
        for (int joint = 0; joint < kJoints; ++joint) {
            if (joint != without) {
                world.setJoint(idOf(joint), joints[static_cast<std::size_t>(joint)]);
            }
        }
    }
};

} // namespace

TEST_CASE("a motor opens a door and a platform carries a character, near and far") {
    const Rig near({});
    const Rig far({100000.0, 0.0, -100000.0});
    physics::World here = makeWorld();
    physics::World there = makeWorld();
    near.build(here);
    far.build(there);
    double worst = 0.0;
    float widest = 0.0F;
    double farthest = 0.0;
    for (int tick = 0; tick < 600; ++tick) {
        REQUIRE(here.step(kDt, {}).has_value());
        REQUIRE(there.step(kDt, {}).has_value());
        for (const BodyId body : near.bodies) {
            worst = std::max(worst, distance(here.bodyState(body).pose.position,
                                             there.bodyState(body).pose.position - far.origin));
        }
        worst = std::max(worst, distance(here.characterPose({0}).position,
                                         there.characterPose({0}).position - far.origin));
        widest = std::max(widest, yaw(here, near.bodies[2]));
        farthest = std::max(farthest, here.bodyState(near.bodies[3]).pose.position.x);
        CHECK(std::abs(distance(here.bodyState(near.bodies[6]).pose.position, {0.0, 7.0, -6.0}) -
                       2.0) < 1e-2);
        const double rod = distance(here.bodyState(near.bodies[6]).pose.position,
                                    here.bodyState(near.bodies[7]).pose.position);
        // A slack rod passes its limit by up to one tick of its speed before it is caught.
        CHECK(rod < 2.02);
        CHECK(rod > 0.99);
    }
    MESSAGE("largest difference " << worst << " m; the door opened to " << widest
                                  << " rad and the platform moved to " << farthest << " m");
    CHECK(worst < 1e-3);
    CHECK(widest < 1.51F);
    CHECK(yaw(here, near.bodies[2]) > 1.49F);
    CHECK(farthest < 3.01);
    const Vec3d platform = here.bodyState(near.bodies[3]).pose.position;
    CHECK(platform.x > 2.99);
    CHECK(platform.y == doctest::Approx(1.0).epsilon(0.01));
    const Vec3d rider = here.characterPose({0}).position;
    CHECK(rider.x == doctest::Approx(3.0).epsilon(0.05));
    CHECK(rider.y == doctest::Approx(1.1).epsilon(0.03));
    // The welded boxes landed as one.
    const physics::BodyState left = here.bodyState(near.bodies[4]);
    const physics::BodyState right = here.bodyState(near.bodies[5]);
    CHECK(distance(left.pose.position, right.pose.position) == doctest::Approx(0.5).epsilon(0.002));
    CHECK(left.pose.position.y == doctest::Approx(0.2).epsilon(0.05));
}

TEST_CASE("joints do not depend on the workers, and a rollback resumes them") {
    const Rig rig({});
    physics::World world = makeWorld();
    rig.build(world);
    std::vector<std::vector<std::byte>> history;
    for (int tick = 0; tick < 240; ++tick) {
        history.push_back(save(world));
        REQUIRE(world.step(kDt, {}).has_value());
    }
    const std::vector<std::byte> last = save(world);
    SUBCASE("four workers") {
        auto jobs = kagami::JobSystem::create({.workerCount = 4});
        REQUIRE(jobs.has_value());
        physics::World threaded = makeWorld(jobs->get());
        rig.build(threaded);
        step(threaded, 240);
        CHECK(save(threaded) == last);
    }
    SUBCASE("rollback") {
        for (const std::size_t tick : {std::size_t{1}, std::size_t{60}, std::size_t{185}}) {
            CAPTURE(tick);
            world.clear();
            rig.build(world);
            REQUIRE(world.restoreState(history[tick]).has_value());
            CHECK(save(world) == history[tick]);
            step(world, 240 - static_cast<int>(tick));
            CHECK(save(world) == last);
        }
    }
    SUBCASE("a state with other joints is refused") {
        world.removeJoint(Rig::idOf(2));
        CHECK_FALSE(world.restoreState(last).has_value());
    }
}

TEST_CASE("removing a joint leaves the others as in a rebuild without it") {
    const Rig rig({});
    for (int removed = 0; removed < Rig::kJoints; ++removed) {
        CAPTURE(removed);
        physics::World world = makeWorld();
        rig.build(world);
        step(world, 100);
        world.removeJoint(Rig::idOf(removed));
        CHECK(world.jointCount() == Rig::kJoints - 1);
        const std::vector<std::byte> state = save(world);
        physics::World rebuilt = makeWorld();
        rig.build(rebuilt, removed);
        REQUIRE(rebuilt.restoreState(state).has_value());
        step(world, 200);
        step(rebuilt, 200);
        CHECK(save(world) == save(rebuilt));
    }
}

TEST_CASE("a position motor moves to its target, sleeps there and wakes for a new one") {
    physics::World world = makeWorld();
    const BodyId arm = add(world, box({0.5, 1.0, 0.0}, {0.5F, 0.1F, 0.1F}));
    physics::JointDesc desc{.kind = JointKind::Hinge,
                            .a = arm,
                            .frameA = {.anchor = {-0.5, 0.0, 0.0}},
                            .frameB = {.anchor = {0.0, 1.0, 0.0}},
                            .motor = JointMotor::Position,
                            .motorTarget = 1.0F,
                            .motorLimit = 1000.0F,
                            .frequency = 2.0F};
    world.setJoint({3}, desc);
    step(world, 180);
    CHECK(yaw(world, arm) == doctest::Approx(1.0F).epsilon(0.005));
    step(world, 120); // Asleep by now.
    const Quat rest = world.bodyState(arm).pose.rotation;
    step(world, 10);
    CHECK(world.bodyState(arm).pose.rotation == rest);
    desc.motorTarget = -0.5F;
    world.setJoint({3}, desc);
    step(world, 180);
    CHECK(yaw(world, arm) == doctest::Approx(-0.5F).epsilon(0.01));
    // Another kind of change builds the joint anew: the hinge is now about X.
    desc.frameA.axis = kX;
    desc.frameA.normal = kZ;
    desc.frameB.axis = kX;
    desc.frameB.normal = kZ;
    world.setJoint({3}, desc);
    CHECK(world.jointCount() == 1);
    step(world, 180);
    CHECK(std::abs(yaw(world, arm)) < 0.02F);
}

TEST_CASE("the frames of a joint count from the entity origin of an offset shape") {
    physics::World world = makeWorld();
    physics::BodyDesc desc = box({0.0, 2.0, 0.0}, {0.2F, 0.2F, 0.2F});
    desc.shape.offset = {1.0F, 0.0F, 0.0F};
    const BodyId body = add(world, desc);
    world.setJoint({0}, {.a = body, .frameB = {.anchor = {0.0, 2.0, 0.0}}});
    step(world, 60);
    CHECK(distance(world.bodyState(body).pose.position, {0.0, 2.0, 0.0}) < 1e-2);
}

TEST_CASE("joined bodies collide only on request") {
    physics::World world = makeWorld();
    const BodyId anchor = add(world, box({}, {0.5F, 0.5F, 0.5F}, physics::Motion::Static));
    const BodyId body = add(world, box({0.0, 0.5, 0.0}, {0.2F, 0.2F, 0.2F}));
    physics::JointDesc desc{.kind = JointKind::Distance, .a = body, .b = anchor, .limitMax = 10.0F};
    desc.limitMin = 0.0F;
    SUBCASE("apart") {
        // The box was resting on the anchor, asleep, before they were joined.
        step(world, 120);
        CHECK(world.bodyState(body).pose.position.y == doctest::Approx(0.7).epsilon(0.03));
        world.setJoint({0}, desc);
        step(world, 60);
        CHECK(world.bodyState(body).pose.position.y < -1.0);
    }
    SUBCASE("colliding") {
        desc.collideConnected = true;
        world.setJoint({0}, desc);
        step(world, 120);
        CHECK(world.bodyState(body).pose.position.y == doctest::Approx(0.7).epsilon(0.03));
    }
    SUBCASE("again after the last joint between them is gone") {
        world.setJoint({0}, desc);
        world.setJoint({1}, desc);
        world.removeJoint({0});
        step(world, 5);
        CHECK(world.bodyState(body).pose.position.y < 0.5);
        world.removeJoint({1});
        step(world, 120);
        CHECK(world.bodyState(body).pose.position.y == doctest::Approx(0.7).epsilon(0.03));
    }
}

TEST_CASE("removing a joined body removes the joint and wakes the other body") {
    physics::World world = makeWorld();
    const BodyId hook =
        add(world, box({0.0, 5.0, 0.0}, {0.1F, 0.1F, 0.1F}, physics::Motion::Static));
    const BodyId lamp = add(world, box({0.0, 3.0, 0.0}, {0.2F, 0.2F, 0.2F}));
    world.setJoint(
        {4},
        {.kind = JointKind::Distance, .a = lamp, .b = hook, .limitMin = 0.0F, .limitMax = 2.0F});
    step(world, 300); // It hangs still.
    CHECK(world.bodyState(lamp).pose.position.y == doctest::Approx(3.0).epsilon(0.01));
    world.removeBody(hook);
    CHECK(world.jointCount() == 0);
    world.removeJoint({4}); // Gone already.
    step(world, 30);
    CHECK(world.bodyState(lamp).pose.position.y < 2.5);
}
