// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/jobs.hpp>
#include <kagami/physics/world.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace physics = kagami::physics;
using kagami::Vec3d;

namespace {

constexpr float kDt = 1.0F / 60.0F;

physics::World makeWorld(kagami::JobSystem* jobs = nullptr) {
    auto world = physics::World::create({}, jobs);
    REQUIRE(world.has_value());
    return std::move(*world);
}

std::unique_ptr<kagami::JobSystem> makeJobs() {
    auto jobs = kagami::JobSystem::create({.workerCount = 4});
    REQUIRE(jobs.has_value());
    return std::move(*jobs);
}

physics::BodyDesc ground(const Vec3d& origin) {
    return {.shape = {.type = physics::ShapeType::Box, .halfExtents = {50.0F, 0.5F, 50.0F}},
            .motion = physics::Motion::Static,
            .pose = {.position = {origin.x, origin.y - 0.5, origin.z}}};
}

/// A ground plane, a tumbling pile of boxes and spheres, a kinematic paddle and a character.
struct Scene {
    std::vector<physics::BodyDesc> bodies;
    physics::CharacterDesc character;
};

Scene pile(const Vec3d& origin) {
    Scene scene;
    scene.bodies.push_back(ground(origin));
    for (int i = 0; i < 24; ++i) {
        const bool sphere = i % 3 == 0;
        const physics::BodyDesc body{
            .shape = {.type = sphere ? physics::ShapeType::Sphere : physics::ShapeType::Box,
                      .halfExtents = {0.4F, 0.3F, 0.5F},
                      .radius = 0.35F},
            .pose = {.position = {origin.x + (0.3 * (i % 4)), origin.y + 1.0 + (0.9 * i),
                                  origin.z + (0.2 * (i % 3))},
                     .rotation = {0.0F, 0.3826834F, 0.0F, 0.9238795F}},
            .angularVelocity = {0.1F * static_cast<float>(i % 5), 0.0F, 0.0F},
            .surface = {.restitution = 0.2F}};
        scene.bodies.push_back(body);
    }
    scene.bodies.push_back({.shape = {.halfExtents = {2.0F, 0.1F, 0.3F}},
                            .motion = physics::Motion::Kinematic,
                            .pose = {.position = {origin.x, origin.y + 0.5, origin.z + 3.0}}});
    scene.character.pose.position = {origin.x + 4.0, origin.y, origin.z};
    return scene;
}

void build(physics::World& world, const Scene& scene) {
    for (const physics::BodyDesc& body : scene.bodies) {
        REQUIRE(world.addBody(body).has_value());
    }
    REQUIRE(world.addCharacter(scene.character).has_value());
}

/// Steps with a deterministic input pattern: the paddle sweeps, the character walks and jumps.
void run(physics::World& world, const Scene& scene, int firstTick, int ticks) {
    const physics::BodyId paddle{static_cast<std::uint32_t>(scene.bodies.size() - 1)};
    for (int tick = firstTick; tick < firstTick + ticks; ++tick) {
        physics::Pose target = scene.bodies.back().pose;
        target.position.x += 3.0 * std::sin(static_cast<double>(tick) * 0.05);
        world.moveKinematic(paddle, target, kDt);
        const std::array moves{
            physics::CharacterMove{.id = physics::CharacterId{0},
                                   .velocity = {tick % 240 < 120 ? 2.0F : -2.0F, 0.0F, 0.5F},
                                   .jumpSpeed = tick % 90 == 0 ? 5.0F : 0.0F}};
        world.step(kDt, moves);
    }
}

std::vector<std::byte> state(const physics::World& world) {
    kagami::BinaryWriter out;
    world.saveState(out);
    return out.take();
}

} // namespace

TEST_CASE("bodies settle on the ground and characters stand on it") {
    physics::World world = makeWorld();
    const Scene scene = pile({});
    build(world, scene);
    run(world, scene, 0, 600);
    for (std::uint32_t id = 1; id + 1 < scene.bodies.size(); ++id) {
        CHECK(world.bodyState(physics::BodyId{id}).pose.position.y > 0.0);
    }
    const physics::Pose feet = world.characterPose(physics::CharacterId{0});
    CHECK(std::abs(feet.position.y) < 0.05);
}

TEST_CASE("stepping is identical with and without the core job system") {
    const Scene scene = pile({});
    physics::World single = makeWorld();
    build(single, scene);
    run(single, scene, 0, 300);

    const auto jobs = makeJobs();
    physics::World threaded = makeWorld(jobs.get());
    build(threaded, scene);
    run(threaded, scene, 0, 300);
    CHECK(state(single) == state(threaded));
}

TEST_CASE("restoring a saved state into a rebuilt world reproduces the run") {
    const Scene scene = pile({});
    physics::World world = makeWorld();
    build(world, scene);
    run(world, scene, 0, 120);
    const std::vector<std::byte> saved = state(world);
    run(world, scene, 120, 120);
    const std::vector<std::byte> expected = state(world);

    // In place: restore and replay the same inputs.
    REQUIRE(world.restoreState(saved).has_value());
    run(world, scene, 120, 120);
    CHECK(state(world) == expected);

    // Structural rollback: a world rebuilt from configuration with the same ids.
    world.clear();
    CHECK(world.bodyCount() == 0);
    CHECK(world.characterCount() == 0);
    build(world, scene);
    REQUIRE(world.restoreState(saved).has_value());
    run(world, scene, 120, 120);
    CHECK(state(world) == expected);

    // A state from a different world shape is rejected before Jolt reads it: fewer bodies,
    // more bodies, or a different character set.
    physics::World other = makeWorld();
    REQUIRE(other.addBody(ground({})).has_value());
    CHECK_FALSE(other.restoreState(saved).has_value());
    CHECK_FALSE(other.restoreState({}).has_value());
    physics::World fewer = makeWorld();
    build(fewer, scene);
    fewer.removeBody(physics::BodyId{1});
    CHECK_FALSE(fewer.restoreState(saved).has_value());
    physics::World more = makeWorld();
    build(more, scene);
    REQUIRE(more.addBody(ground({0.0, -10.0, 0.0})).has_value());
    CHECK_FALSE(more.restoreState(saved).has_value());
}

TEST_CASE("character moves match by id in any order; the first per character wins") {
    const auto stepped = [](bool shuffled) {
        physics::World world = makeWorld();
        REQUIRE(world.addBody(ground({})).has_value());
        for (const std::uint32_t id : {0U, 1U, 3U, 4U}) { // Id 2 is a hole.
            physics::CharacterDesc desc;
            desc.pose.position = {4.0 * id, 0.0, 0.0};
            REQUIRE(world.addCharacter(desc, physics::CharacterId{id}).has_value());
        }
        const auto move = [](std::uint32_t id, float vx) {
            return physics::CharacterMove{.id = physics::CharacterId{id}, .velocity = {vx, 0, 0}};
        };
        // Character 4 has no input; the trailing move of 1 is a duplicate and must not apply.
        const std::array ordered{move(0, 1.0F), move(1, -1.0F), move(3, 2.0F)};
        const std::array reordered{move(3, 2.0F), move(1, -1.0F), move(0, 1.0F), move(1, 5.0F)};
        for (int tick = 0; tick < 30; ++tick) {
            if (shuffled) {
                world.step(kDt, reordered);
            } else {
                world.step(kDt, ordered);
            }
        }
        CHECK(world.characterPose(physics::CharacterId{4}).position.x == doctest::Approx(16.0));
        return state(world);
    };
    CHECK(stepped(false) == stepped(true));
}

TEST_CASE("ids are the lowest free slot and explicit ids are honored") {
    physics::World world = makeWorld();
    const physics::BodyDesc box{.pose = {.position = {0.0, 5.0, 0.0}}};
    const auto first = world.addBody(box);
    const auto second = world.addBody(box);
    REQUIRE((first && second));
    CHECK(first->value == 0);
    CHECK(second->value == 1);
    world.removeBody(*first);
    const auto reused = world.addBody(box);
    REQUIRE(reused.has_value());
    CHECK(reused->value == 0);
    CHECK(reused->generation == 1); // A stale copy of `first` does not name it.
    CHECK(*reused != *first);
    CHECK(world.addBody(box, physics::BodyId{7})->value == 7);
    CHECK(world.addBody(box)->value == 2);
    CHECK(world.bodyCount() == 4);

    const auto character = world.addCharacter({});
    REQUIRE(character.has_value());
    CHECK(character->value == 0);
    CHECK(world.addCharacter({}, physics::CharacterId{3})->value == 3);
    world.removeCharacter(*character);
    CHECK(world.addCharacter({})->value == 0);
    CHECK(world.characterCount() == 2);
}

TEST_CASE("rays and overlaps report bodies in id order, also 100 km from the origin") {
    for (const Vec3d origin : {Vec3d{}, Vec3d{100000.0, 0.0, -100000.0}}) {
        CAPTURE(origin.x);
        physics::World world = makeWorld();
        const auto floor = world.addBody(ground(origin));
        const physics::BodyDesc crate{
            .shape = {.halfExtents = {0.5F, 0.5F, 0.5F}},
            .motion = physics::Motion::Static,
            .pose = {.position = {origin.x + 2.0, origin.y + 0.5, origin.z}}};
        const auto first = world.addBody(crate);
        physics::BodyDesc second = crate;
        second.pose.position.x += 0.8; // overlaps the first crate by 0.2 m
        const auto other = world.addBody(second);
        REQUIRE((floor && first && other));

        const auto down =
            world.castRay({origin.x, origin.y + 5.0, origin.z}, {0.0F, -1.0F, 0.0F}, 10.0)
                .value_or(std::nullopt);
        REQUIRE(down.has_value());
        CHECK(down->body == *floor);
        CHECK(down->distance == doctest::Approx(5.0).epsilon(1e-4));
        CHECK(down->position.y == doctest::Approx(origin.y).epsilon(1e-4));
        CHECK(down->normal.y == doctest::Approx(1.0F));

        const auto onCrate =
            world.castRay({origin.x + 2.0, origin.y + 5.0, origin.z}, {0.0F, -1.0F, 0.0F}, 10.0)
                .value_or(std::nullopt);
        REQUIRE(onCrate.has_value());
        CHECK(onCrate->body == *first);
        CHECK(onCrate->position.y == doctest::Approx(origin.y + 1.0).epsilon(1e-4));
        const auto up =
            world.castRay({origin.x, origin.y + 5.0, origin.z}, {0.0F, 1.0F, 0.0F}, 10.0);
        REQUIRE(up.has_value());
        CHECK_FALSE(up->has_value());

        // A probe resting on the floor touches it without penetrating beyond the tolerance.
        const physics::ShapeDesc probe{.halfExtents = {0.5F, 0.5F, 0.5F}};
        const auto touching =
            world.overlaps(probe, {.position = {origin.x + 2.4, origin.y + 0.5, origin.z}}, 0.01F);
        REQUIRE(touching.has_value());
        CHECK(*touching == std::vector{*first, *other});
        const auto ignoring =
            world.overlaps(probe, {.position = {origin.x + 2.4, origin.y + 0.5, origin.z}}, 0.01F,
                           std::array{*first});
        CHECK(ignoring.value_or(std::vector<physics::BodyId>{}) == std::vector{*other});
        const auto clear =
            world.overlaps(probe, {.position = {origin.x - 5.0, origin.y + 0.5, origin.z}}, 0.01F);
        CHECK(clear.value_or(std::vector{*floor}).empty());
        const auto sunk =
            world.overlaps(probe, {.position = {origin.x - 5.0, origin.y + 0.2, origin.z}}, 0.01F);
        CHECK(sunk.value_or(std::vector<physics::BodyId>{}) == std::vector{*floor});
    }
    CHECK_FALSE(makeWorld().overlaps({.halfExtents = {-1.0F, 1.0F, 1.0F}}, {}, 0.0F));
}

TEST_CASE("rays need a finite origin, a unit direction and a finite non-negative range") {
    physics::World world = makeWorld();
    REQUIRE(world.addBody(ground({})).has_value());
    constexpr kagami::Vec3 kDown{0.0F, -1.0F, 0.0F};
    constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
    constexpr double kInf = std::numeric_limits<double>::infinity();
    CHECK(world.castRay({0.0, 5.0, 0.0}, kDown, 10.0).has_value());
    CHECK(world.castRay({0.0, 5.0, 0.0}, kDown, 0.0).has_value());
    CHECK_FALSE(world.castRay({0.0, 5.0, 0.0}, {0.0F, -2.0F, 0.0F}, 10.0));
    CHECK_FALSE(world.castRay({0.0, 5.0, 0.0}, {}, 10.0));
    CHECK_FALSE(world.castRay({0.0, 5.0, 0.0}, {0.0F, static_cast<float>(kNaN), 0.0F}, 10.0));
    CHECK_FALSE(world.castRay({0.0, 5.0, 0.0}, kDown, -1.0));
    CHECK_FALSE(world.castRay({0.0, 5.0, 0.0}, kDown, kNaN));
    CHECK_FALSE(world.castRay({0.0, 5.0, 0.0}, kDown, kInf));
    CHECK_FALSE(world.castRay({kNaN, 5.0, 0.0}, kDown, 10.0));
}

namespace {

/// A world with a static floor (body 0) and a character standing on it after settling.
struct Standing {
    physics::World world = makeWorld();
    physics::BodyId floor;
    physics::CharacterId character;
};

Standing standing() {
    Standing scene;
    const auto floor = scene.world.addBody(ground({}));
    const auto character = scene.world.addCharacter({});
    REQUIRE((floor && character));
    scene.floor = *floor;
    scene.character = *character;
    for (int tick = 0; tick < 30; ++tick) {
        scene.world.step(kDt, {});
    }
    REQUIRE(std::abs(scene.world.characterPose(scene.character).position.y) < 0.01);
    return scene;
}

/// One step in which the character asks to jump; returns its feet afterwards.
Vec3d jump(Standing& scene) {
    scene.world.step(kDt,
                     std::array{physics::CharacterMove{.id = scene.character, .jumpSpeed = 5.0F}});
    return scene.world.characterPose(scene.character).position;
}

/// A dynamic box asleep on a static floor (bodies 0 and 1).
physics::World sleepingBox() {
    physics::World world = makeWorld();
    REQUIRE(world.addBody(ground({})).has_value());
    REQUIRE(world.addBody({.pose = {.position = {0.0, 0.5, 0.0}}}).has_value());
    for (int tick = 0; tick < 120; ++tick) { // Jolt sleeps bodies resting for 0.5 s.
        world.step(kDt, {});
    }
    return world;
}

constexpr physics::BodyDesc kWall{.shape = {.halfExtents = {0.5F, 2.0F, 2.0F}},
                                  .motion = physics::Motion::Static,
                                  .pose = {.position = {0.7, 2.0, 0.0}}};

} // namespace

TEST_CASE("a character cannot jump off a removed or teleported floor") {
    SUBCASE("removed") {
        Standing scene = standing();
        scene.world.removeBody(scene.floor);
        CHECK(jump(scene).y < 0.0);
    }
    SUBCASE("teleported away") {
        Standing scene = standing();
        scene.world.teleport(scene.floor, {.position = {0.0, -100.0, 0.0}});
        CHECK(jump(scene).y < 0.0);
    }
}

TEST_CASE("a body reusing the slot of a character's removed floor does not carry it") {
    Standing scene = standing();
    scene.world.removeBody(scene.floor);
    // Far away and spinning: a character still bound to this slot would take its ground
    // velocity, the angular velocity times a 1 km lever arm.
    const auto reused = scene.world.addBody({.motion = physics::Motion::Kinematic,
                                             .pose = {.position = {1000.0, 0.0, 0.0}},
                                             .angularVelocity = {0.0F, 1.0F, 0.0F}});
    REQUIRE(reused.has_value());
    CHECK(reused.value_or(physics::BodyId{}).value == scene.floor.value);
    scene.world.step(kDt, {});
    const Vec3d feet = scene.world.characterPose(scene.character).position;
    CHECK(std::abs(feet.x) < 1e-3);
    CHECK(std::abs(feet.z) < 1e-3);
}

TEST_CASE("a static body placed into a sleeping body wakes it") {
    const auto pushedOut = [](physics::World& world) {
        for (int tick = 0; tick < 60; ++tick) {
            world.step(kDt, {});
        }
        return world.bodyState(physics::BodyId{1}).pose.position.x < -0.05;
    };
    SUBCASE("added") {
        physics::World world = sleepingBox();
        REQUIRE(world.addBody(kWall).has_value());
        CHECK(pushedOut(world));
    }
    SUBCASE("teleported") {
        physics::World world = sleepingBox();
        physics::BodyDesc far = kWall;
        far.pose.position.x = 20.0;
        const auto wall = world.addBody(far);
        REQUIRE(wall.has_value());
        world.step(kDt, {});
        world.teleport(wall.value_or(physics::BodyId{}), kWall.pose);
        CHECK(pushedOut(world));
    }
}

TEST_CASE("slot generations survive a rebuild, so later ids match the original run") {
    // Slot 1 is reused twice and slot 2 freed: the generations of live and free slots matter.
    physics::World world = makeWorld();
    REQUIRE(world.addBody(ground({})).has_value());
    const physics::BodyDesc box{.pose = {.position = {0.0, 1.0, 0.0}}};
    for (int round = 0; round < 2; ++round) {
        const auto added = world.addBody(box);
        REQUIRE(added.has_value());
        world.removeBody(added.value_or(physics::BodyId{}));
    }
    const auto kept = world.addBody(box);
    const auto freed = world.addBody({.pose = {.position = {3.0, 1.0, 0.0}}});
    REQUIRE((kept && freed));
    world.removeBody(freed.value_or(physics::BodyId{}));
    world.step(kDt, {});
    const std::vector<std::byte> saved = state(world);

    // Rebuild under the same ids (as a rollback does) and restore.
    physics::World rebuilt = makeWorld();
    REQUIRE(rebuilt.addBody(ground({})).has_value());
    REQUIRE(rebuilt.addBody(box, kept.value_or(physics::BodyId{})).has_value());
    REQUIRE(rebuilt.restoreState(saved).has_value());
    CHECK(state(rebuilt) == saved);
    const auto again = world.addBody(box);
    const auto replayed = rebuilt.addBody(box);
    REQUIRE((again && replayed));
    CHECK(again->value == 2);
    CHECK(again->generation == 1);
    CHECK(*replayed == *again);

    // A live body under another generation is a different body: rejected before Jolt reads.
    physics::World stale = makeWorld();
    REQUIRE(stale.addBody(ground({})).has_value());
    REQUIRE(stale.addBody(box, physics::BodyId{.value = 1}).has_value());
    CHECK_FALSE(stale.restoreState(saved).has_value());
}

namespace {

/// `saved` (a saveState() stream) with its fresh-body ids replaced by `fresh`.
std::vector<std::byte> withFresh(std::span<const std::byte> saved,
                                 std::span<const std::uint32_t> fresh) {
    kagami::BinaryReader in(saved);
    kagami::BinaryWriter out;
    for (int list = 0; list < 2; ++list) { // Body and character ids, unchanged.
        const std::uint32_t count = in.u32();
        out.u32(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            out.u32(in.u32());
        }
    }
    const std::uint32_t count = in.u32();
    for (std::uint32_t i = 0; i < count; ++i) {
        static_cast<void>(in.u32());
    }
    out.u32(static_cast<std::uint32_t>(fresh.size()));
    for (const std::uint32_t id : fresh) {
        out.u32(id);
    }
    out.bytes(in.bytes(in.remaining()));
    REQUIRE(in.ok());
    return out.take();
}

} // namespace

TEST_CASE("a body added and removed before a step leaves no trace in the fresh set") {
    physics::World world = makeWorld();
    REQUIRE(world.addBody(ground({})).has_value());
    world.step(kDt, {});
    const auto transient = world.addBody({.pose = {.position = {0.0, 1.0, 0.0}}});
    REQUIRE(transient.has_value());
    world.removeBody(transient.value_or(physics::BodyId{}));
    const std::vector<std::byte> saved = state(world);
    CHECK(withFresh(saved, {}) == saved);

    // Restoring checks the fresh ids: live bodies only, below the body capacity.
    physics::World rebuilt = makeWorld();
    REQUIRE(rebuilt.addBody(ground({})).has_value());
    REQUIRE(rebuilt.restoreState(saved).has_value());
    CHECK_FALSE(rebuilt.restoreState(withFresh(saved, std::array{1U})).has_value());
    CHECK_FALSE(rebuilt.restoreState(withFresh(saved, std::array{0U, 1U << 22U})).has_value());
    CHECK(rebuilt.restoreState(withFresh(saved, std::array{0U})).has_value());
}
