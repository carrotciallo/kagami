// SPDX-License-Identifier: Apache-2.0
// World x Tier 1 physics: write-back, characters, structural rollback, sessions, large worlds.
#include <kagami/core/jobs.hpp>
#include <kagami/runtime/replay.hpp>
#include <kagami/runtime/scene_io.hpp>
#include <kagami/runtime/world.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <utility>
#include <vector>

namespace kagami::runtime {
namespace {

World make(Registry scene = {}) {
    auto world = World::create(std::move(scene));
    REQUIRE(world.has_value());
    world->setJournaling(true);
    return std::move(*world);
}

Entity spawn(World& world, const SpawnEntity& command) {
    const auto result = world.apply(command);
    REQUIRE(result.has_value());
    return result.value_or(CommandResult{}).entity;
}

SpawnEntity ground(const Vec3d& origin = {}) {
    return {.name = "ground",
            .rigidBody =
                RigidBody{.motion = MotionType::Static, .halfExtents = {40.0F, 0.5F, 40.0F}},
            .transform = {.position = {origin.x, origin.y - 0.5, origin.z}}};
}

SpawnEntity box(const Vec3d& position) {
    return {.name = "box", .rigidBody = RigidBody{}, .transform = {.position = position}};
}

SpawnEntity walker(const Vec3d& position) {
    return {.name = "walker", .character = Character{}, .transform = {.position = position}};
}

struct Pile {
    std::vector<Entity> boxes;
    Entity character;
};

/// Ground, a staggered pile of boxes and spheres and a character, around `origin`.
Pile buildPile(World& world, const Vec3d& origin = {}) {
    spawn(world, ground(origin));
    Pile pile;
    for (int i = 0; i < 12; ++i) {
        SpawnEntity body = box({origin.x + (0.3 * (i % 3)), origin.y + 0.6 + (1.1 * i), origin.z});
        if (i % 4 == 0) {
            body.rigidBody = RigidBody{.shape = ShapeKind::Sphere,
                                       .radius = 0.4F,
                                       .offset = {0.05F, 0.0F, 0.0F},
                                       .sweep = SweepMode::Linear,
                                       .lockedAxes = 0b001000};
        }
        pile.boxes.push_back(spawn(world, body));
    }
    pile.character = spawn(world, walker({origin.x + 3.0, origin.y, origin.z}));
    return pile;
}

struct Calm {
    std::vector<Entity> bodies; ///< Stack (3), slider, roller, bouncer, then the character.
    Entity character;
};

/// Ground, an aligned three-box stack, a box sliding and a ball rolling down 25-degree ramps, a
/// bouncing ball and a character walking clear of them, around `origin`.
Calm buildCalm(World& world, const Vec3d& origin) {
    spawn(world, ground(origin));
    const auto at = [&origin](double x, double y, double z) {
        return Vec3d{origin.x + x, origin.y + y, origin.z + z};
    };
    const Quat ramp{0.0F, 0.0F, -0.2164396F, 0.9762960F}; // 25 degrees about -Z: down toward +X.
    spawn(world, SpawnEntity{.name = "ramp",
                             .rigidBody = RigidBody{.motion = MotionType::Static,
                                                    .halfExtents = {2.0F, 0.1F, 2.0F}},
                             .transform = {.position = at(0.0, 1.0, -6.0), .rotation = ramp}});
    Calm calm;
    for (int i = 0; i < 3; ++i) {
        calm.bodies.push_back(spawn(world, box(at(-6.0, 0.51 + (1.01 * i), 0.0))));
    }
    SpawnEntity slider = box(at(-1.0, 1.9, -6.5));
    slider.transform.rotation = ramp;
    slider.rigidBody = RigidBody{.halfExtents = {0.3F, 0.3F, 0.3F}, .friction = 0.1F};
    calm.bodies.push_back(spawn(world, slider));
    calm.bodies.push_back(
        spawn(world, SpawnEntity{.name = "roller",
                                 .rigidBody = RigidBody{.shape = ShapeKind::Sphere, .radius = 0.3F},
                                 .transform = {.position = at(-1.0, 1.95, -5.5)}}));
    calm.bodies.push_back(spawn(
        world,
        SpawnEntity{.name = "bouncer",
                    .rigidBody =
                        RigidBody{.shape = ShapeKind::Sphere, .radius = 0.3F, .restitution = 0.5F},
                    .transform = {.position = at(6.0, 3.0, 0.0)}}));
    calm.character = spawn(world, walker(at(0.0, 0.0, 6.0)));
    calm.bodies.push_back(calm.character);
    return calm;
}

void steer(World& world, Entity character, std::uint64_t tick) {
    const CharacterInput input{.velocity = {tick % 120 < 60 ? 1.5F : -1.5F, 0.0F, 0.5F},
                               .jumpSpeed = tick % 100 == 0 ? 4.0F : 0.0F};
    REQUIRE(world.apply(SetCharacterInput{.entity = character, .input = input}));
}

Vec3d position(const World& world, Entity entity) {
    return world.registry().get<Transform>(entity)->position;
}

} // namespace

TEST_CASE("dynamic bodies settle on static ground and write their Transform back") {
    World world = make();
    spawn(world, ground());
    const Entity falling = spawn(world, box({0.0, 3.0, 0.0}));
    for (int i = 0; i < 180; ++i) {
        world.tick();
    }
    CHECK(position(world, falling).y == doctest::Approx(0.5).epsilon(0.05)); // Penetration slop.
    // PreviousTransform trails by one tick for interpolation; at rest both agree.
    const Transform& previous = world.registry().get<PreviousTransform>(falling)->value;
    CHECK(previous.position.y == doctest::Approx(0.5).epsilon(0.05));
}

TEST_CASE("kinematic bodies follow their Transform and push dynamic bodies") {
    World world = make();
    spawn(world, ground());
    spawn(world, SpawnEntity{.name = "sweeper",
                             .spin = Spin{.axis = {0.0F, 1.0F, 0.0F}, .radiansPerSecond = 2.0F},
                             .rigidBody = RigidBody{.motion = MotionType::Kinematic,
                                                    .halfExtents = {3.0F, 0.25F, 0.1F}},
                             .transform = {.position = {0.0, 0.25, 0.0}}});
    const Entity ball =
        spawn(world, SpawnEntity{.name = "ball",
                                 .rigidBody = RigidBody{.shape = ShapeKind::Sphere, .radius = 0.2F},
                                 .transform = {.position = {1.5, 0.2, 1.0}}});
    for (int i = 0; i < 120; ++i) {
        world.tick();
    }
    const Vec3d moved = position(world, ball);
    CHECK(std::hypot(moved.x - 1.5, moved.z - 1.0) > 0.5);
}

TEST_CASE("Spin is rejected where physics owns the pose") {
    World world = make();
    const Spin spin{.axis = {0.0F, 1.0F, 0.0F}, .radiansPerSecond = 1.5707964F};
    for (const MotionType motion : {MotionType::Static, MotionType::Dynamic}) {
        const auto spawned = world.apply(
            SpawnEntity{.name = "spun", .spin = spin, .rigidBody = RigidBody{.motion = motion}});
        REQUIRE_FALSE(spawned.has_value());
        CHECK(spawned.error().message.contains("Spin"));
    }
    CHECK_FALSE(world.apply(SpawnEntity{.name = "spun", .spin = spin, .character = Character{}})
                    .has_value());

    // A kinematic spinner may not turn static or dynamic while it keeps its Spin.
    const RigidBody kinematic{.motion = MotionType::Kinematic, .halfExtents = {3.0F, 0.25F, 0.1F}};
    const Entity sweeper =
        spawn(world, SpawnEntity{.name = "sweeper", .spin = spin, .rigidBody = kinematic});
    RigidBody frozen = kinematic;
    frozen.motion = MotionType::Static;
    const auto set = world.apply(SetRigidBody{.entity = sweeper, .body = frozen});
    REQUIRE_FALSE(set.has_value());
    CHECK(set.error().message.contains("Spin"));
    CHECK(world.registry().get<RigidBody>(sweeper)->motion == MotionType::Kinematic);

    Registry scene;
    const Entity e = scene.create(componentMask<Transform, Spin, RigidBody>());
    scene.set(e, spin);
    scene.get<RigidBody>(e)->motion = MotionType::Static;
    CHECK_FALSE(World::create(scene).has_value());
    const auto parsed = parseSceneJson(R"({"schema_version": 8, "entities": [{"id": 1,
        "components": {"Transform": {}, "Spin": {"axis": [0, 1, 0], "radiansPerSecond": 1},
                       "RigidBody": {"motion": "Static"}}}]})");
    REQUIRE_FALSE(parsed.has_value());
    CHECK(parsed.error().message.contains("Spin"));
}

TEST_CASE("characters walk with CharacterInput and a jump request is consumed once") {
    World world = make();
    spawn(world, ground());
    const Entity character = spawn(world, walker({0.0, 0.0, 0.0}));
    REQUIRE(world.apply(
        SetCharacterInput{.entity = character, .input = {.velocity = {2.0F, 0.0F, 0.0F}}}));
    for (std::uint32_t i = 0; i < World::kTicksPerSecond; ++i) {
        world.tick();
    }
    CHECK(position(world, character).x == doctest::Approx(2.0).epsilon(0.05));
    CHECK(std::abs(position(world, character).y) < 0.05);

    REQUIRE(world.apply(
        SetCharacterInput{.entity = character, .input = {.velocity = {}, .jumpSpeed = 4.0F}}));
    for (int i = 0; i < 10; ++i) {
        world.tick();
    }
    CHECK(position(world, character).y > 0.3);
    CHECK(world.registry().get<CharacterInput>(character)->jumpSpeed == 0.0F);
}

TEST_CASE("invalid physics input is rejected without side effects") {
    World world = make();
    const Entity floor = spawn(world, ground());
    const std::uint64_t before = world.stateHash();
    const std::size_t journal = world.journal().size();

    SpawnEntity badBody = box({0.0, 1.0, 0.0});
    badBody.rigidBody = RigidBody{.shape = ShapeKind::Sphere, .radius = -1.0F};
    CHECK_FALSE(world.apply(badBody).has_value());
    SpawnEntity badCharacter = walker({});
    badCharacter.character = Character{.maxSlope = 2.0F};
    CHECK_FALSE(world.apply(badCharacter).has_value());
    SpawnEntity both = walker({});
    both.rigidBody = RigidBody{};
    CHECK_FALSE(world.apply(both).has_value());
    // Sizes and densities whose mass would underflow or overflow.
    CHECK_FALSE(
        world.apply(SetRigidBody{.entity = floor, .body = {.halfExtents = {1e-20F, 1.0F, 1.0F}}}));
    CHECK_FALSE(world.apply(SetRigidBody{.entity = floor, .body = {.density = 1e30F}}));
    CHECK_FALSE(world.apply(SetRigidBody{.entity = floor, .body = {.restitution = 2.0F}}));
    // Bad groups, offsets and motion settings, and settings the motion type cannot use.
    for (const RigidBody& body :
         {RigidBody{.groups = 1U << 15U}, RigidBody{.collidesWith = 0xFFFFFFFFU},
          RigidBody{.offsetRotation = {0.0F, 0.0F, 0.0F, 2.0F}}, RigidBody{.linearDamping = -1.0F},
          RigidBody{.gravityFactor = std::numeric_limits<float>::infinity()},
          RigidBody{.gravityFactor = -1e38F}, RigidBody{.angularDamping = 1e38F},
          RigidBody{.offset = {0.0F, 1e16F, 0.0F}}, RigidBody{.friction = 1e38F},
          RigidBody{.lockedAxes = 0x3F}, RigidBody{.lockedAxes = 0x40},
          RigidBody{.role = BodyRole::Sensor},
          RigidBody{.motion = MotionType::Static, .sweep = SweepMode::Linear},
          RigidBody{.motion = MotionType::Kinematic, .lockedAxes = 1}}) {
        CHECK_FALSE(world.apply(SetRigidBody{.entity = floor, .body = body}));
    }
    // Beyond what the broad phase can hold.
    CHECK_FALSE(world.apply(box({1e16, 0.0, 0.0})).has_value());
    CHECK_FALSE(world.apply(walker({0.0, 0.0, -1e16})).has_value());
    CHECK_FALSE(
        world.apply(SetTransform{.entity = floor, .transform = {.position = {0.0, 1e16, 0.0}}}));
    SpawnEntity badGroups = walker({});
    badGroups.character = Character{.groups = 1U << 15U};
    CHECK_FALSE(world.apply(badGroups).has_value());
    CHECK_FALSE(world.apply(SetCharacterInput{.entity = floor, .input = {}}));
    CHECK(world.stateHash() == before);
    CHECK(world.journal().size() == journal);

    Registry scene;
    const Entity invalid = scene.create(componentMask<Transform, RigidBody>());
    scene.get<RigidBody>(invalid)->density = std::numeric_limits<float>::quiet_NaN();
    CHECK_FALSE(World::create(std::move(scene)).has_value());

    // Scene placements and character input are checked too; rotations are normalized.
    Registry placed;
    const Entity tilted = placed.create(componentMask<Transform, RigidBody>());
    placed.get<Transform>(tilted)->rotation = {0.0F, 0.0F, 0.0F, 1.005F};
    const auto loaded = World::create(placed);
    REQUIRE(loaded.has_value());
    CHECK(loaded->registry().get<Transform>(tilted)->rotation.w == 1.0F);
    placed.get<Transform>(tilted)->position.x = std::numeric_limits<double>::infinity();
    CHECK_FALSE(World::create(placed).has_value());
    Registry steered;
    const Entity runner = steered.create(componentMask<Transform, Character, CharacterInput>());
    steered.get<CharacterInput>(runner)->velocity.x = std::numeric_limits<float>::quiet_NaN();
    CHECK_FALSE(World::create(std::move(steered)).has_value());
}

TEST_CASE("a reshaped body gets fresh contacts and removing its support wakes it") {
    World world = make();
    const Entity floor = spawn(world, ground());
    const Entity block = spawn(world, box({0.0, 0.5, 0.0}));
    for (int i = 0; i < 10; ++i) {
        world.tick();
    }
    CHECK(std::abs(position(world, block).y - 0.5) < 0.02);

    // Same id, same pose, a taller shape while the pair is awake (sleeping pairs are not
    // cached): contacts cached for the old box would hide the new penetration of the ground.
    REQUIRE(
        world.apply(SetRigidBody{.entity = block, .body = {.halfExtents = {0.5F, 0.8F, 0.5F}}}));
    for (int i = 0; i < 120; ++i) {
        world.tick();
    }
    CHECK(std::abs(position(world, block).y - 0.8) < 0.05); // Jolt keeps a small penetration slop.

    // The box is asleep by now; it falls once the floor is gone.
    REQUIRE(world.apply(RemoveEntity{.entity = floor}));
    for (int i = 0; i < 30; ++i) {
        world.tick();
    }
    CHECK(position(world, block).y < 0.0); // It rested at 0.8.
}

TEST_CASE("a teleported character leaves its old ground behind") {
    World world = make();
    spawn(world, ground());
    const Entity runner = spawn(world, walker({}));
    for (int i = 0; i < 30; ++i) {
        world.tick();
    }
    REQUIRE(
        world.apply(SetTransform{.entity = runner, .transform = {.position = {0.0, 5.0, 0.0}}}));
    REQUIRE(world.apply(SetCharacterInput{.entity = runner, .input = {.jumpSpeed = 5.0F}}));
    world.tick();
    CHECK(position(world, runner).y < 5.0); // Falling, not jumping off the ground it left.
}

TEST_CASE("structural rollback is byte-identical and the run continues as if untouched") {
    World touched = make();
    World untouched = make();
    const Pile pile = buildPile(touched);
    buildPile(untouched);
    for (std::uint64_t tick = 0; tick < 90; ++tick) {
        steer(touched, pile.character, tick);
        steer(untouched, pile.character, tick);
        touched.tick();
        untouched.tick();
    }
    const std::uint64_t before = touched.stateHash();
    REQUIRE(before == untouched.stateHash());

    REQUIRE(touched.begin());
    spawn(touched, box({5.0, 2.0, 5.0}));
    REQUIRE(touched.apply(RemoveEntity{.entity = pile.boxes[3]}));
    REQUIRE(touched.apply(SetRigidBody{
        .entity = pile.boxes[5],
        .body = {.shape = ShapeKind::Capsule, .friction = 0.05F, .restitution = 0.6F}}));
    REQUIRE(
        touched.apply(SetTransform{.entity = pile.boxes[7], .transform = {.position = {0, 9, 0}}}));
    REQUIRE(touched.apply(RemoveEntity{.entity = pile.character}));
    spawn(touched, walker({-3.0, 0.0, 0.0})); // Reuses the removed character's entity index.
    CHECK(touched.stateHash() != before);
    REQUIRE(touched.rollback());
    CHECK(touched.stateHash() == before);

    for (std::uint64_t tick = 90; tick < 300; ++tick) {
        steer(touched, pile.character, tick);
        steer(untouched, pile.character, tick);
        touched.tick();
        untouched.tick();
        REQUIRE(touched.stateHash() == untouched.stateHash());
    }
}

TEST_CASE("a session file replays to its recorded hashes and rejects damage") {
    World world = make();
    Session session{.start = world.snapshot()};
    Pile pile;
    for (std::uint64_t tick = 0; tick < 240; ++tick) {
        if (tick == 0) {
            pile = buildPile(world);
        }
        if (tick == 60) {
            REQUIRE(world.apply(SetRigidBody{.entity = pile.boxes[2], .body = {.friction = 0.9F}}));
            // Not a light: rejected and not journaled.
            CHECK_FALSE(
                world.apply(SetLight{.entity = pile.boxes[2], .light = Light{.intensity = 1.0F}}));
        }
        if (tick == 120) {
            REQUIRE(world.begin());
            REQUIRE(world.apply(RemoveEntity{.entity = pile.boxes[0]}));
            REQUIRE(world.rollback());
            REQUIRE(world.apply(RemoveEntity{.entity = pile.boxes[1]}));
        }
        steer(world, pile.character, tick);
        world.tick();
        session.hashes.push_back(world.stateHash());
    }
    session.journal = world.journal();

    const std::vector<std::byte> bytes = writeSession(session);
    auto read = readSession(bytes);
    REQUIRE(read.has_value());
    CHECK(writeSession(*read) == bytes);
    auto jobs = JobSystem::create({.workerCount = 4});
    REQUIRE(jobs.has_value());
    const auto replayed =
        World::replay(read->start, read->journal, read->hashes.size(), jobs->get());
    REQUIRE(replayed.has_value());
    CHECK(*replayed == session.hashes);

    CHECK_FALSE(readSession(std::span(bytes).first(bytes.size() - 3)).has_value());
    std::vector<std::byte> wrongMagic = bytes;
    wrongMagic[0] = std::byte{0};
    CHECK_FALSE(readSession(wrongMagic).has_value());
    Session reordered = session;
    REQUIRE(reordered.journal.front().tick < reordered.journal.back().tick);
    std::swap(reordered.journal.front(), reordered.journal.back());
    CHECK_FALSE(readSession(writeSession(reordered)).has_value());
}

TEST_CASE("a world spanning 100 km behaves the same at both ends") {
    // Double-precision positions (Charter §6.3) keep far bodies as precise as near ones, so
    // physics needs no origin rebasing. The scene is well-conditioned (settling, sliding,
    // rolling, bouncing, walking): unlike a toppling tower, small differences stay small.
    const Vec3d far{100'000.0, 0.0, -100'000.0};
    World world = make();
    const Calm near = buildCalm(world, {});
    const Calm distant = buildCalm(world, far);
    for (std::uint64_t tick = 0; tick < 240; ++tick) {
        steer(world, near.character, tick);
        steer(world, distant.character, tick);
        world.tick();
    }
    for (std::size_t i = 0; i < near.bodies.size(); ++i) {
        const Vec3d p = position(world, near.bodies[i]);
        const Vec3d q = position(world, distant.bodies[i]);
        INFO("body " << i);
        CHECK(std::abs(p.x - (q.x - far.x)) < 1e-3);
        CHECK(std::abs(p.y - (q.y - far.y)) < 1e-3);
        CHECK(std::abs(p.z - (q.z - far.z)) < 1e-3);
    }
    // Sanity: things moved (the slider and roller left their ramps, the walker walked).
    CHECK(position(world, near.bodies[3]).x > 2.0);
    CHECK(position(world, near.bodies[4]).x > 2.0);
}

TEST_CASE("spatial queries report entities, including edits of an open transaction") {
    World world = make();
    const Entity floor = spawn(world, ground());
    const Entity crate = spawn(world, {.name = "crate",
                                       .rigidBody = RigidBody{.motion = MotionType::Static},
                                       .transform = {.position = {3.0, 0.5, 0.0}}});
    const auto hit = world.physicsWorld().castRay({3.0, 4.0, 0.0}, {0.0F, -1.0F, 0.0F}, 10.0);
    REQUIRE((hit.has_value() && hit->has_value()));
    const kagami::physics::QueryHit top = hit->value_or(kagami::physics::QueryHit{});
    CHECK(top.user == crate.packed());
    CHECK(top.position.y == doctest::Approx(1.0).epsilon(1e-4));
    CHECK(world.overlaps(crate, 0.01F).empty());

    REQUIRE(world.begin().has_value());
    REQUIRE(world.apply(SetTransform{.entity = crate, .transform = {.position = {3.0, 0.3, 0.0}}})
                .has_value());
    CHECK(world.overlaps(crate, 0.01F) == std::vector{floor});
    const auto box =
        world.overlapShape({.halfExtents = {0.4F, 0.4F, 0.4F}}, {.position = {3.0, 0.3, 0.0}},
                           0.01F, {.ignore = std::array{crate.packed()}});
    CHECK(box.value_or(std::vector{crate}) == std::vector{floor});
    REQUIRE(world.rollback().has_value());
    CHECK(world.overlaps(crate, 0.01F).empty());
    CHECK_FALSE(world.overlapShape({.halfExtents = {-1.0F, 1.0F, 1.0F}}, {}, 0.0F));
}

TEST_CASE("physics ids do not depend on entity indices") {
    // More non-physics entities than the physics world holds bodies.
    World world = make();
    for (int i = 0; i < 16400; ++i) {
        spawn(world, {.name = "marker"});
    }
    const Entity floor = spawn(world, ground());
    const Entity crate = spawn(world, box({0.0, 2.0, 0.0}));
    for (int tick = 0; tick < 60; ++tick) {
        world.tick();
    }
    CHECK(world.registry().get<Transform>(crate)->position.y < 1.0);
    const auto hit = world.physicsWorld().castRay({0.0, 5.0, 0.0}, {0.0F, -1.0F, 0.0F}, 10.0);
    REQUIRE((hit.has_value() && hit->has_value()));
    CHECK(hit->value_or(kagami::physics::QueryHit{}).user == crate.packed());
    CHECK(world.overlaps(crate, 0.0F) == std::vector{floor});
}

TEST_CASE("physics ids survive rollback and replay where they differ from index order") {
    // `late` reuses the index of a removed marker below `early`, but takes the next physics id,
    // so physics id order is not entity index order.
    World world = make();
    const Entity marker = spawn(world, {.name = "marker"});
    const Entity floor = spawn(world, ground());
    const Entity early = spawn(world, box({0.0, 1.0, 0.0}));
    REQUIRE(world.apply(RemoveEntity{.entity = marker}).has_value());
    const Entity late = spawn(world, box({0.2, 3.0, 0.0}));
    REQUIRE(late.index() < early.index());
    const Entity character = spawn(world, walker({3.0, 0.0, 0.0}));
    for (int tick = 0; tick < 30; ++tick) {
        world.tick();
    }
    const Snapshot start = world.snapshot();

    // A rolled-back transaction leaves the run as if untouched.
    REQUIRE(world.begin().has_value());
    REQUIRE(world.apply(RemoveEntity{.entity = early}).has_value());
    spawn(world, box({5.0, 1.0, 0.0}));
    REQUIRE(world.rollback().has_value());
    const auto resumed = World::create(start);
    REQUIRE(resumed.has_value());
    CHECK(world.stateHash() == resumed->stateHash());

    std::vector<std::uint64_t> hashes;
    for (int tick = 0; tick < 120; ++tick) {
        if (tick == 10) {
            REQUIRE(world
                        .apply(SetCharacterInput{.entity = character,
                                                 .input = {.velocity = {1.0F, 0.0F, 0.0F}}})
                        .has_value());
        }
        world.tick();
        hashes.push_back(world.stateHash());
    }
    const auto replayed = World::replay(start, world.journal(), hashes.size());
    REQUIRE(replayed.has_value());
    CHECK(replayed.value_or(std::vector<std::uint64_t>{}) == hashes);
    CHECK(
        world.overlapShape({.halfExtents = {2.0F, 2.0F, 2.0F}}, {.position = {0.1, 1.5, 0.0}}, 0.0F)
            .value_or(std::vector<Entity>{}) == std::vector{floor, early, late});
}

} // namespace kagami::runtime
