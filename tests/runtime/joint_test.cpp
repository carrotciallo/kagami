// SPDX-License-Identifier: Apache-2.0
// Joint components through the runtime (docs/physics.md §6): commands, life cycle, scenes, replay.
#include <kagami/runtime/replay.hpp>
#include <kagami/runtime/scene_io.hpp>
#include <kagami/runtime/world.hpp>

#include <doctest/doctest.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace kagami::runtime {
namespace {

World makeWorld(Registry registry = {}) {
    auto world = World::create(std::move(registry));
    REQUIRE(world.has_value());
    world->setJournaling(true);
    return std::move(*world);
}

Entity spawn(World& world, const SpawnEntity& command) {
    const auto result = world.apply(command);
    REQUIRE(result.has_value());
    return result.value_or(CommandResult{}).entity;
}

void run(World& world, int ticks) {
    for (int i = 0; i < ticks; ++i) {
        world.tick();
    }
}

double height(const World& world, Entity entity) {
    const auto* transform = world.registry().get<Transform>(entity);
    REQUIRE(transform != nullptr);
    return transform->position.y;
}

Joint jointOf(const World& world, Entity entity) {
    const auto* joint = world.registry().get<Joint>(entity);
    REQUIRE(joint != nullptr);
    return *joint;
}

constexpr RigidBody kSmall{.halfExtents = {0.1F, 0.1F, 0.1F}};

/// A lamp 2 m below a static hook, on a cord.
struct Lamp {
    World world = makeWorld();
    Entity hook;
    Entity lamp;
    Entity cord;

    Lamp() {
        RigidBody fixed = kSmall;
        fixed.motion = MotionType::Static;
        hook =
            spawn(world,
                  {.name = "hook", .rigidBody = fixed, .transform = {.position = {0.0, 5.0, 0.0}}});
        lamp = spawn(
            world,
            {.name = "lamp", .rigidBody = kSmall, .transform = {.position = {0.0, 3.0, 0.0}}});
        cord = spawn(world, {.name = "cord",
                             .joint = Joint{.a = lamp,
                                            .b = hook,
                                            .kind = JointKind::Distance,
                                            .limitMin = 0.0F,
                                            .limitMax = 2.0F}});
    }
    [[nodiscard]] bool hangs() const { return height(world, lamp) > 2.98; }
};

} // namespace

TEST_CASE("a joint acts while its bodies can, and is inert otherwise") {
    Lamp scene;
    World& world = scene.world;
    run(world, 60);
    CHECK(scene.hangs());

    SUBCASE("a kinematic lamp on a static hook") {
        RigidBody still = kSmall;
        still.motion = MotionType::Kinematic;
        REQUIRE(world.apply(SetRigidBody{.entity = scene.lamp, .body = still}).has_value());
        run(world, 30);
        CHECK(scene.hangs());
        CHECK(jointOf(world, scene.cord).a == scene.lamp);
        REQUIRE(world.apply(SetRigidBody{.entity = scene.lamp, .body = kSmall}).has_value());
        run(world, 60);
        CHECK(scene.hangs()); // The cord is back.
    }
    SUBCASE("the hook is replaced under the lamp") {
        RigidBody larger = kSmall;
        larger.motion = MotionType::Static;
        larger.halfExtents = {0.3F, 0.3F, 0.3F};
        REQUIRE(world.apply(SetRigidBody{.entity = scene.hook, .body = larger}).has_value());
        run(world, 60);
        CHECK(scene.hangs());
    }
    SUBCASE("the hook is gone") {
        REQUIRE(world.apply(RemoveEntity{.entity = scene.hook}).has_value());
        run(world, 30);
        CHECK_FALSE(scene.hangs());
        CHECK_FALSE(jointOf(world, scene.cord).a.isValid());
        CHECK_FALSE(jointOf(world, scene.cord).b.isValid());
        // A saved scene does not tie the lamp to the world instead.
        auto loaded = parseSceneJson(writeSceneJson(world.registry()));
        REQUIRE(loaded.has_value());
        World again = makeWorld(std::move(*loaded));
        const double before = height(again, again.registry().entityAt(0));
        run(again, 30);
        CHECK(height(again, again.registry().entityAt(0)) < before - 0.5);
    }
    SUBCASE("the cord is gone") {
        REQUIRE(world.apply(RemoveEntity{.entity = scene.cord}).has_value());
        run(world, 30);
        CHECK_FALSE(scene.hangs());
    }
}

TEST_CASE("a transaction that removes joined entities rolls back exactly") {
    Lamp scene;
    Lamp untouched;
    World& world = scene.world;
    run(world, 20);
    run(untouched.world, 20);
    const std::uint64_t before = world.stateHash();
    for (const Entity removed : {scene.hook, scene.lamp, scene.cord}) {
        REQUIRE(world.begin().has_value());
        REQUIRE(world.apply(RemoveEntity{.entity = removed}).has_value());
        spawn(world,
              {.name = "post", .rigidBody = kSmall, .transform = {.position = {0.0, 2.5, 0.0}}});
        REQUIRE(world.rollback().has_value());
        CHECK(world.stateHash() == before);
    }
    run(world, 60);
    run(untouched.world, 60);
    CHECK(world.stateHash() == untouched.world.stateHash());
}

TEST_CASE("a session with a motorized door replays from a snapshot in its middle") {
    World world = makeWorld();
    const Entity door = spawn(world, {.name = "door",
                                      .rigidBody = RigidBody{.halfExtents = {0.5F, 1.0F, 0.05F}},
                                      .transform = {.position = {0.5, 1.0, 0.0}}});
    Joint hinge{.a = door,
                .anchorA = {-0.5, 0.0, 0.0},
                .anchorB = {0.0, 1.0, 0.0},
                .kind = JointKind::Hinge,
                .limitMin = -1.0F,
                .limitMax = 1.5F,
                .motor = JointMotor::Velocity,
                .motorTarget = 1.0F};
    const Entity joint = spawn(world, {.name = "hinge", .joint = hinge});
    run(world, 50);
    Session session{.start = world.snapshot(), .journal = {}, .hashes = {}};
    for (int tick = 0; tick < 200; ++tick) {
        if (tick == 60) {
            hinge.motorTarget = -1.0F;
            REQUIRE(world.apply(SetJoint{.entity = joint, .joint = hinge}).has_value());
        } else if (tick == 100) {
            hinge.limitMin = 0.0F;
            REQUIRE(world.apply(SetJoint{.entity = joint, .joint = hinge}).has_value());
        }
        world.tick();
        session.hashes.push_back(world.stateHash());
    }
    session.journal = world.journal();
    const auto read = readSession(writeSession(session));
    REQUIRE(read.has_value());
    const auto replayed = World::replay(read->start, read->journal, session.hashes.size());
    REQUIRE(replayed.has_value());
    CHECK(*replayed == session.hashes);
    // It turned back to its new limit.
    const auto* transform = world.registry().get<Transform>(door);
    REQUIRE(transform != nullptr);
    CHECK(std::abs(transform->rotation.y) < 0.01F);
}

TEST_CASE("scenes store joints with the ids of their entities, and move the ones to the world") {
    auto scene = parseSceneJson(R"({"schema_version": 15, "entities": [
        {"id": 7, "components": {"Transform": {}, "Joint": {"a": 9, "kind": "Hinge",
            "anchorB": [0, 3, 0], "axisA": [0, 0, 1], "axisB": [0, 0, 1]}}},
        {"id": 9, "components": {"Transform": {"position": [0, 3, 0]}, "RigidBody": {}}}]})");
    REQUIRE(scene.has_value());
    const Entity body = scene->entityAt(1);
    CHECK(scene->get<Joint>(scene->entityAt(0))->a == body);
    const auto again = parseSceneJson(writeSceneJson(*scene));
    REQUIRE(again.has_value());
    CHECK(again->stateHash() == scene->stateHash());

    translateScene(*scene, {100.0, 50.0, 0.0});
    World world = makeWorld(std::move(*scene));
    run(world, 60);
    CHECK(height(world, body) == doctest::Approx(53.0).epsilon(1e-4));

    for (const std::string_view bad : {R"({"a": 3})", R"({"kind": "Distance"})",
                                       R"({"motor": "Velocity"})", R"({"axisA": [0, 0, 0]})"}) {
        CAPTURE(bad);
        CHECK_FALSE(parseSceneJson(std::string(R"({"schema_version": 15, "entities": [{"id": 1,
                "components": {"Joint": )") +
                                   std::string(bad) + "}}]}")
                        .has_value());
    }
}

TEST_CASE("invalid joints are rejected and leave no trace") {
    Lamp scene;
    World& world = scene.world;
    const Joint good = jointOf(world, scene.cord);
    const std::uint64_t before = world.stateHash();
    constexpr float kNan = std::numeric_limits<float>::quiet_NaN();
    const auto rejected = [&](auto change) {
        Joint joint = good;
        change(joint);
        return !world.apply(SetJoint{.entity = scene.cord, .joint = joint}).has_value() &&
               !world.apply(SpawnEntity{.name = "bad", .joint = joint}).has_value();
    };
    CHECK(rejected([](Joint& j) { j.a = {}; }));
    CHECK(rejected([&](Joint& j) { j.a = scene.cord; }));           // Without a body.
    CHECK(rejected([&](Joint& j) { j.b = scene.cord; }));           //
    CHECK(rejected([&](Joint& j) { j.b = scene.lamp; }));           // To itself.
    CHECK(rejected([&](Joint& j) { j.a = scene.hook, j.b = {}; })); // Static to the world.
    CHECK(rejected([](Joint& j) { j.anchorA.x = 1e6; }));
    CHECK(rejected([](Joint& j) { j.b = {}, j.anchorB.x = 1e100; }));
    CHECK(rejected([](Joint& j) { j.limitMax = 1e30F; }));
    CHECK(rejected([](Joint& j) { j.motorTarget = 1e30F; }));
    CHECK(rejected([](Joint& j) { j.axisA = {}; }));
    CHECK(rejected([](Joint& j) { j.normalB = j.axisB; }));
    CHECK(rejected([](Joint& j) { j.limitMin = -1.0F; }));
    CHECK(rejected([](Joint& j) { j.limitMax = kNan; }));
    CHECK(rejected([](Joint& j) { j.frequency = -1.0F; }));
    CHECK(rejected([](Joint& j) { j.motorLimit = kNan; }));
    CHECK(rejected([](Joint& j) { j.motor = JointMotor::Velocity; })); // Not on a cord.
    CHECK(rejected([](Joint& j) { j.collideConnected = 2; }));
    const auto hinge = [](Joint& j) {
        j.kind = JointKind::Hinge;
        j.limitMin = -1.0F;
        j.limitMax = 1.0F;
    };
    CHECK(rejected([&](Joint& j) { hinge(j), j.limitMin = 0.5F; }));
    CHECK(rejected([&](Joint& j) { hinge(j), j.limitMax = 4.0F; }));
    CHECK(rejected([&](Joint& j) { hinge(j), j.limitMin = j.limitMax = 0.0F; }));
    CHECK(rejected([&](Joint& j) { hinge(j), j.motor = JointMotor::Position; })); // 0 Hz.
    CHECK_FALSE(world.apply(SetJoint{.entity = scene.lamp, .joint = good}).has_value());
    CHECK(world.stateHash() == before);
}

} // namespace kagami::runtime
