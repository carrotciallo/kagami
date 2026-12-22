// SPDX-License-Identifier: Apache-2.0
// Per-body options: collision groups, sensors, sweeps, locked axes, gravity, damping, shape offset
// (docs/physics.md §2).
#include <kagami/physics/world.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <optional>
#include <utility>

namespace physics = kagami::physics;
using kagami::Vec3;
using kagami::Vec3d;

namespace {

constexpr float kDt = 1.0F / 60.0F;

physics::World makeWorld(const Vec3& gravity = {0.0F, -9.81F, 0.0F}) {
    auto world = physics::World::create({.gravity = gravity}, nullptr);
    REQUIRE(world.has_value());
    return std::move(*world);
}

physics::BodyId add(physics::World& world, const physics::BodyDesc& desc) {
    const auto id = world.addBody(desc);
    REQUIRE(id.has_value());
    return *id;
}

void run(physics::World& world, int ticks) {
    for (int i = 0; i < ticks; ++i) {
        world.step(kDt, {});
    }
}

physics::BodyDesc floor() {
    return {.shape = {.halfExtents = {20.0F, 0.5F, 20.0F}},
            .motion = physics::Motion::Static,
            .pose = {.position = {0.0, -0.5, 0.0}}};
}

physics::BodyDesc ball(const Vec3d& position) {
    return {.shape = {.type = physics::ShapeType::Sphere, .radius = 0.25F},
            .pose = {.position = position}};
}

/// The height of a ray's hit; the test ends without one.
double hitHeight(const kagami::Result<std::optional<physics::RayHit>>& hit) {
    REQUIRE(hit.has_value());
    REQUIRE(hit->has_value());
    return hit->value_or(physics::RayHit{}).position.y;
}

double height(const physics::World& world, physics::BodyId id) {
    return world.bodyState(id).pose.position.y;
}

} // namespace

TEST_CASE("bodies collide only when both masks accept the other's groups") {
    physics::World world = makeWorld();
    physics::BodyDesc ground = floor();
    ground.collision = {.groups = 0b0010, .collidesWith = 0b0101};
    add(world, ground);
    physics::BodyDesc accepted = ball({0.0, 1.0, 0.0});
    accepted.collision = {.groups = 0b0100, .collidesWith = 0b0010};
    physics::BodyDesc unwanted = ball({2.0, 1.0, 0.0}); // The ground's mask lacks its group.
    unwanted.collision = {.groups = 0b1000, .collidesWith = 0b0010};
    physics::BodyDesc ignoring = ball({4.0, 1.0, 0.0}); // Its mask lacks the ground's group.
    ignoring.collision = {.groups = 0b0001, .collidesWith = 0b0001};
    const auto a = add(world, accepted);
    const auto b = add(world, unwanted);
    const auto c = add(world, ignoring);
    // The highest group and mask bits stay clear of the bit that marks moving bodies.
    physics::BodyDesc top = floor();
    top.pose.position.x = 60.0;
    top.collision = {.groups = 1U << 14U, .collidesWith = 1U << 14U};
    add(world, top);
    physics::BodyDesc last = ball({60.0, 1.0, 0.0});
    last.collision = top.collision;
    const auto d = add(world, last);

    const auto walker = world.addCharacter(
        {.collision = {.groups = 1, .collidesWith = 2}, .pose = {.position = {6.0, 1.0, 0.0}}});
    const auto ghost = world.addCharacter(
        {.collision = {.groups = 8, .collidesWith = 2}, .pose = {.position = {8.0, 1.0, 0.0}}});
    REQUIRE((walker.has_value() && ghost.has_value()));
    run(world, 90);
    CHECK(height(world, a) == doctest::Approx(0.25).epsilon(0.1));
    CHECK(height(world, b) < -2.0);
    CHECK(height(world, c) < -2.0);
    CHECK(height(world, d) == doctest::Approx(0.25).epsilon(0.1));
    CHECK(world.characterPose(*walker).position.y == doctest::Approx(0.0).epsilon(0.05));
    CHECK(world.characterPose(*ghost).position.y < -2.0);
}

TEST_CASE("sensors stop nothing and queries skip them") {
    physics::World world = makeWorld();
    add(world, floor());
    add(world, {.shape = {.halfExtents = {2.0F, 0.5F, 2.0F}},
                .motion = physics::Motion::Static,
                .pose = {.position = {0.0, 2.0, 0.0}},
                .role = physics::Role::Sensor,
                .user = 1});
    const auto body = add(world, ball({0.0, 4.0, 0.0}));
    const auto hit = world.castRay({1.0, 5.0, 0.0}, {0.0F, -1.0F, 0.0F}, 10.0);
    CHECK(hitHeight(hit) == doctest::Approx(0.0));
    const auto overlaps = world.overlaps({}, {.position = {1.0, 2.0, 0.0}}, 0.0F);
    REQUIRE(overlaps.has_value());
    CHECK(overlaps->empty());
    run(world, 120);
    CHECK(height(world, body) == doctest::Approx(0.25).epsilon(0.1));
}

TEST_CASE("a linear sweep stops a fast ball at a thin wall that a discrete one crosses") {
    const auto finalX = [](physics::Sweep sweep, double offset) {
        physics::World world = makeWorld({});
        add(world,
            {.shape = {.halfExtents = {0.025F, 2.0F, 2.0F}}, .motion = physics::Motion::Static});
        physics::BodyDesc shot = ball({-3.0 - offset, 0.0, 0.0});
        shot.shape.radius = 0.05F;
        shot.linearVelocity = {50.0F, 0.0F, 0.0F};
        shot.sweep = sweep;
        const auto id = add(world, shot);
        run(world, 30);
        return world.bodyState(id).pose.position.x;
    };
    int crossed = 0;
    for (int i = 0; i < 16; ++i) {
        const double offset = i * (50.0 / 60.0) / 16.0;
        CHECK(finalX(physics::Sweep::Linear, offset) < 0.0);
        crossed += finalX(physics::Sweep::Discrete, offset) > 0.0 ? 1 : 0;
    }
    CHECK(crossed > 0);
}

TEST_CASE("locked axes, gravity factor and damping shape the motion of a body") {
    physics::World world = makeWorld();
    const Vec3 push{1.0F, 0.0F, 2.0F};
    physics::BodyDesc plane = ball({0.0, 5.0, 0.0}); // Moves in the XY plane, turns about Z.
    plane.linearVelocity = push;
    plane.angularVelocity = push;
    plane.lockedAxes = 0b011100;
    physics::BodyDesc floating = ball({5.0, 5.0, 0.0});
    floating.gravityFactor = 0.0F;
    physics::BodyDesc rising = ball({10.0, 5.0, 0.0});
    rising.gravityFactor = -1.0F;
    physics::BodyDesc damped = floating;
    damped.pose.position.x = 15.0;
    damped.linearVelocity = push;
    damped.linearDamping = 5.0F;
    const auto a = add(world, plane);
    const auto b = add(world, floating);
    const auto c = add(world, rising);
    const auto d = add(world, damped);
    run(world, 60);
    const auto state = world.bodyState(a);
    CHECK(state.pose.position.x > 0.9);
    CHECK(state.pose.position.y < 1.0);
    CHECK(state.pose.position.z == 0.0);
    CHECK((state.angularVelocity.x == 0.0F && state.angularVelocity.y == 0.0F));
    CHECK(height(world, b) == 5.0);
    CHECK(height(world, c) > 9.0);
    CHECK(world.bodyState(d).linearVelocity.z < 0.05F);
}

TEST_CASE("an offset shape collides where it is while the pose stays the body origin") {
    physics::World world = makeWorld();
    add(world, floor());
    constexpr float kHalfTurn = 0.70710678F;
    // A capsule lying along X, 1 m above the origin of its body.
    const auto body = add(world, {.shape = {.type = physics::ShapeType::Capsule,
                                            .radius = 0.2F,
                                            .halfHeight = 0.5F,
                                            .offset = {0.0F, 1.0F, 0.0F},
                                            .rotation = {0.0F, 0.0F, kHalfTurn, kHalfTurn}},
                                  .motion = physics::Motion::Kinematic,
                                  .pose = {.position = {0.0, 2.0, 0.0}}});
    CHECK(height(world, body) == 2.0);
    const auto down = [&](double x) {
        const auto hit = world.castRay({x, 10.0, 0.0}, {0.0F, -1.0F, 0.0F}, 20.0);
        return hitHeight(hit);
    };
    CHECK(down(0.0) == doctest::Approx(3.2));
    CHECK(down(0.45) == doctest::Approx(3.2));
    CHECK(down(0.8) == doctest::Approx(0.0));
}
